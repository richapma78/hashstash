#include "ops/history.h"

#include <set>
#include <stdexcept>

#include "ops/locks.h"
#include "ops/workrows.h"

namespace hs {

CommitResult commit(Repo& repo, const std::string& message, bool keep_locks, const std::vector<std::string>& names) {
  if (trim(message).empty())
    throw std::runtime_error("a commit needs a description of what changed (-m \"...\")");
  Store& s = repo.store();
  CommitResult res;
  CommitScope scope = commit_scope(repo, names);
  if (scope.work == scope.base) throw std::runtime_error("nothing to commit");
  if (scope.ns == scope.base) throw std::runtime_error(nothing_taken_message(repo, scope));
  Hash work = scope.work;  // stays as it is: what the commit left out is still uncommitted there
  res.diff = diff_namespaces(s, load_namespace(s, scope.base), load_namespace(s, scope.ns));
  res.left = scope.left;

  Commit c;
  c.ns = scope.ns;
  if (auto h = repo.head_commit()) c.parents.push_back(*h);
  c.author = repo.agent();
  c.time = now_seconds();
  c.message = trim(message);
  for (auto& d : res.diff.defs)
    c.changes.push_back(d.kind + " " + (d.new_name.empty() ? d.old_name : d.new_name));
  for (auto& f : res.diff.files_added) c.changes.push_back("new file " + f);
  for (auto& f : res.diff.files_removed) c.changes.push_back("deleted file " + f);
  for (auto& f : res.diff.files_glue_changed) c.changes.push_back("module code " + f);
  if (res.diff.tests_changed) c.changes.push_back("test links changed");
  if (res.diff.git_ignore_changed) c.changes.push_back("git-ignore rules changed");

  s.transaction([&] {
    s.persist(c.ns);  // the working namespace is rows: the commit that records it stores the object
    res.commit = put_commit(s, c);
    s.set_ref("branch/" + repo.branch(), res.commit);
    repo.record("commit", work, res.commit, c.message);
  });
  // After the transaction: with a hub, releasing is a call to it, and no
  // other agent's write to this store waits for that.
  if (!keep_locks) {
    try {
      res.locks_released += release_after_commit(repo, &res.locks_kept_for_push);
    } catch (std::exception&) {
      // The commit is made. Locks that could not be released run out on their own.
    }
  }
  return res;
}

static std::vector<Hash> first_parents(Repo& repo, int limit) {
  std::vector<Hash> out;
  auto h = repo.head_commit();
  while (h && (limit <= 0 || (int)out.size() < limit)) {
    out.push_back(*h);
    Commit c = load_commit(repo.store(), *h);
    if (c.parents.empty()) break;
    h = c.parents[0];
  }
  return out;
}

nlohmann::json log(Repo& repo, int limit, const std::string& name) {
  Store& s = repo.store();
  nlohmann::json out = nlohmann::json::array();
  std::string lineage;
  if (!name.empty()) {
    Namespace w = repo.work_ns();
    for (auto& [q, id] : w.lineage)
      if (q == name) lineage = id;
    if (lineage.empty()) throw std::runtime_error("no definition " + name);
  }
  for (auto& h : first_parents(repo, name.empty() ? limit : 0)) {
    Commit c = load_commit(s, h);
    nlohmann::json j = {{"commit", short_hash(h)}, {"author", c.author}, {"time", format_time(c.time)},
                        {"message", c.message}};
    if (!lineage.empty()) {
      // Did this commit change the definition? Compare with its parent.
      Namespace now = load_namespace(s, c.ns);
      Namespace before = c.parents.empty() ? Namespace{} : load_namespace(s, load_commit(s, c.parents[0]).ns);
      auto d = diff_namespaces(s, before, now);
      bool hit = false;
      for (auto& dc : d.defs)
        if (dc.lineage == lineage) {
          j["change"] = dc.kind;
          j["name"] = dc.new_name.empty() ? dc.old_name : dc.new_name;
          hit = true;
        }
      if (!hit) continue;
    } else {
      j["changes"] = c.changes;
    }
    out.push_back(j);
    if (limit > 0 && (int)out.size() >= limit) break;
  }
  return out;
}

static HistoryEntry read_entry(Stmt& st) {
  return HistoryEntry{st.integer(0), st.integer(1), st.text(2), st.text(4), st.text(5), st.text(6), st.integer(3)};
}

std::vector<HistoryEntry> history(Repo& repo, int limit) {
  Stmt st(repo.store().db(),
          "SELECT id, time, step, gen, commit_hash, agent, message FROM wstep WHERE branch = ? "
          "ORDER BY id DESC LIMIT ?");
  st.bind(1, repo.branch()).bind(2, (long long)(limit > 0 ? limit : 1000000));
  std::vector<HistoryEntry> out;
  while (st.step()) out.push_back(read_entry(st));
  return out;
}

std::optional<HistoryEntry> history_entry(Repo& repo, long long id) {
  Stmt st(repo.store().db(),
          "SELECT id, time, step, gen, commit_hash, agent, message FROM wstep WHERE id = ?");
  st.bind(1, id);
  if (!st.step()) return std::nullopt;
  return read_entry(st);
}

HistoryEntry rollback(Repo& repo, long long id) {
  auto e = history_entry(repo, id);
  if (!e) throw std::runtime_error("no history entry @" + std::to_string(id));
  // The state after that step, rebuilt by undoing the steps since. It replaces
  // the working state, as a new step.
  Namespace then = work_rows_at(repo, id);
  repo.set_work_ns(then, "rollback", "back to @" + std::to_string(id) + " (" + e->step + ")");
  // Locks kept until a push for work that is now undone have nothing left to wait for.
  try {
    release_landed_locks(repo);
  } catch (std::exception&) {
    // the hub can't be told now: they run out on their own
  }
  return *e;
}

Hash resolve_ns(Repo& repo, const std::string& ref) {
  Store& s = repo.store();
  if (ref.empty() || ref == "work") return repo.work_ns_hash();
  if (ref == "head") return repo.head_ns_hash();
  if (ref[0] == '@') {
    auto e = history_entry(repo, std::stoll(ref.substr(1)));
    if (!e) throw std::runtime_error("no history entry " + ref);
    return stage_namespace(s, work_rows_at(repo, e->id));
  }
  if (starts_with(ref, "head~")) {
    int n = std::stoi(ref.substr(5));
    auto chain = first_parents(repo, n + 1);
    if ((int)chain.size() <= n) throw std::runtime_error("history is shorter than " + ref);
    return load_commit(s, chain[n]).ns;
  }
  const std::string bare = ref[0] == '#' ? ref.substr(1) : ref;
  // The working state's own hash names the working state for as long as it is
  // that state (it is rows, not a stored object): what a reader was just given
  // as "namespace" can be asked for again.
  if (bare.size() >= 20 && bare == repo.work_ns_hash()) return bare;
  auto h = s.expand(bare);
  if (!h) throw std::runtime_error("unknown reference '" + ref + "'");
  auto o = s.must_get(*h);
  if (o.kind == "commit") return load_commit(s, *h).ns;
  if (o.kind == "namespace") return *h;
  throw std::runtime_error(ref + " is not a commit");
}

}  // namespace hs
