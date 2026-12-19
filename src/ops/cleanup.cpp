#include "ops/workrows.h"
#include "ops/cleanup.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "core/model.h"
#include "ops/import_render.h"

namespace hs {

using json = nlohmann::json;

json CleanupRequest::scope() const {
  return {{"paths", paths}, {"import_ignore", import_ignore}, {"unreachable", unreachable}};
}

namespace {

constexpr size_t kBatch = 64;               // objects deleted per transaction
constexpr long long kInflightSeconds = 3600;  // older "inflight/" markers are taken as left over from a crash

bool looks_like_hash(const std::string& v) {
  if (v.size() != 52) return false;
  for (char c : v)
    if (!((c >= 'a' && c <= 'z') || (c >= '2' && c <= '7'))) return false;
  return true;
}

struct Plan {
  std::map<Hash, std::string> purge;    // hash -> kind: old versions of matching files
  std::map<Hash, std::string> garbage;  // hash -> kind: nothing retained refers to it
  std::map<Hash, std::string> path_of;  // a path each purged object was stored under
  std::set<std::string> paths;          // paths with old versions going
  std::set<std::string> still_present;  // matching paths in a current state: their current version stays
  std::vector<std::string> patterns;
  int history_steps = 0;                // lifecycle steps whose state loses a file
  long long objects = 0;                // objects in the store
  std::string token;
};

std::vector<std::string> patterns_of(const Repo& repo, const CleanupRequest& req) {
  std::vector<std::string> out;
  if (req.import_ignore) out = repo.config().ignore;
  for (auto& p : req.paths)
    if (!trim(p).empty()) out.push_back(trim(p));
  return out;
}

// Where retained starts: every ref, and every lifecycle step still kept.
struct Roots {
  std::vector<Hash> commits, namespaces;
  std::unordered_set<Hash> current;  // states in use now: nothing is purged from them
  std::vector<Hash> step_ns;         // the states of kept lifecycle steps
  // States that are not stored objects: each branch's working rows, and per
  // lifecycle step what it replaced (the versions a rollback would need).
  std::map<Hash, Namespace> rows;
};

Roots find_roots(Store& s) {
  Roots r;
  // The state with nothing in it is the head state of a branch without
  // commits (ops/repo.cpp): it is read by its hash, whatever names it.
  r.namespaces.push_back(hash_namespace(Namespace{}));
  r.current.insert(r.namespaces.back());
  for (auto& [name, value] : s.refs_with_prefix("")) {
    if (!looks_like_hash(value)) continue;
    std::string kind = s.kind_of(value);
    if (kind == "commit") {
      r.commits.push_back(value);
      r.current.insert(load_commit(s, value).ns);
    } else if (kind == "namespace") {
      r.namespaces.push_back(value);
      r.current.insert(value);
    }
  }
  // The working state of each branch is rows (ops/workrows.h).
  std::vector<std::string> branches;
  {
    Stmt st(s.db(), "SELECT branch FROM wstate");
    while (st.step()) branches.push_back(st.text(0));
  }
  for (auto& b : branches) {
    Hash id = hash_bytes("cleanup-rows", b);
    r.rows[id] = work_rows_load(s, b);
    r.namespaces.push_back(id);
    r.current.insert(id);
  }
  // A lifecycle step keeps what it replaced: the files and notes as they were
  // before it. Those are the old versions a purge can take from the history.
  {
    Stmt st(s.db(), "SELECT step, kind, key, before FROM wchange WHERE kind IN ('file', 'notes') AND before <> ''");
    while (st.step()) {
      Hash id = hash_bytes("cleanup-step", std::to_string(st.integer(0)));
      auto [it, fresh] = r.rows.emplace(id, Namespace{});
      if (fresh) {
        r.namespaces.push_back(id);
        r.step_ns.push_back(id);
      }
      std::string kind = st.text(1), key = st.text(2), v = st.text(3).substr(1);
      if (kind == "file") it->second.files[key] = FileEntry{v.substr(0, v.find(' ')), v.substr(v.find(' ') + 1)};
      else it->second.attach[key] = v;
    }
  }
  Stmt st(s.db(), "SELECT commit_hash FROM wstep");
  while (st.step()) {
    Hash c = st.text(0);
    if (looks_like_hash(c)) r.commits.push_back(c);
  }
  return r;
}

// Commits and all their history into reach; their states join the namespaces.
void walk_commits(Store& s, Roots& r, std::unordered_set<Hash>& reach) {
  std::deque<Hash> q(r.commits.begin(), r.commits.end());
  while (!q.empty()) {
    Hash c = q.front();
    q.pop_front();
    if (reach.count(c) || s.kind_of(c) != "commit") continue;  // seen, or deleted / never here
    reach.insert(c);
    Commit cc = load_commit(s, c);
    r.namespaces.push_back(cc.ns);
    for (auto& p : cc.parents) q.push_back(p);
  }
}

// Each state: what it keeps, and which old versions of matching paths could go.
// An old version goes only if nothing retained still needs it (the same bytes
// under a path that doesn't match, or in a current state).
std::unordered_set<Hash> scan_states(Store& s, const Roots& r, bool purging, Plan& plan,
                                     std::unordered_set<Hash>& reach) {
  std::unordered_set<Hash> keep;
  std::unordered_map<Hash, std::string> matched;           // hash -> a path it was stored under
  std::unordered_map<Hash, std::vector<Hash>> matched_in;  // namespace -> its matching entries
  for (auto& ns : r.namespaces) {
    auto rows = r.rows.find(ns);
    if (reach.count(ns) || (rows == r.rows.end() && s.kind_of(ns) != "namespace")) continue;
    if (rows == r.rows.end()) reach.insert(ns);
    Namespace n = rows == r.rows.end() ? load_namespace(s, ns) : rows->second;
    bool now = r.current.count(ns) > 0;
    for (auto& [id, h] : n.attach) keep.insert(h);
    for (auto& [path, e] : n.files) {
      bool m = purging && !deciding_pattern(plan.patterns, path).empty();
      if (m && now) plan.still_present.insert(path);
      if (!m || now) {
        keep.insert(e.hash);
        continue;
      }
      matched.emplace(e.hash, path);
      matched_in[ns].push_back(e.hash);
    }
  }
  for (auto& [h, path] : matched) {
    if (keep.count(h)) continue;
    std::string kind = s.kind_of(h);
    if (kind.empty()) continue;  // already deleted
    plan.purge[h] = kind;
    plan.path_of[h] = path;
    plan.paths.insert(path);
  }
  for (auto& ns : r.step_ns) {
    auto it = matched_in.find(ns);
    if (it == matched_in.end()) continue;
    for (auto& h : it->second)
      if (plan.purge.count(h)) {
        ++plan.history_steps;
        break;
      }
  }
  return keep;
}

// Everything the kept entries lead to, into reach.
void close_over(Store& s, const std::unordered_set<Hash>& keep, std::unordered_set<Hash>& reach) {
  std::deque<Hash> w(keep.begin(), keep.end());
  while (!w.empty()) {
    Hash h = w.front();
    w.pop_front();
    if (!reach.insert(h).second) continue;
    std::string kind = s.kind_of(h);
    if (kind == "file" || kind == "def" || kind == "namespace" || kind == "commit")
      for (auto& r : object_refs(s.must_get(h))) w.push_back(r);
  }
}

Plan make_plan(Repo& repo, const CleanupRequest& req) {
  Store& s = repo.store();
  Plan plan;
  if (req.import_ignore && repo.config().ignore.empty())
    throw std::runtime_error("import_ignore: [import] ignore in .hs/config.toml has no patterns");
  plan.patterns = patterns_of(repo, req);
  bool purging = false;
  for (auto& p : plan.patterns)
    if (!starts_with(p, "!")) purging = true;
  if (!purging && !req.unreachable)
    throw std::runtime_error("nothing to clean up: give path patterns to purge, or include unreachable objects");

  Roots roots = find_roots(s);
  std::unordered_set<Hash> reach;
  walk_commits(s, roots, reach);
  close_over(s, scan_states(s, roots, purging, plan, reach), reach);

  auto all = s.object_kinds();
  plan.objects = (long long)all.size();
  if (req.unreachable)
    for (auto& [h, k] : all)
      if (!reach.count(h) && !plan.purge.count(h)) plan.garbage[h] = k;

  json names = {{"scope", req.scope()}, {"purge", json::array()}, {"garbage", json::array()}};
  for (auto& [h, k] : plan.purge) names["purge"].push_back(h);
  for (auto& [h, k] : plan.garbage) names["garbage"].push_back(h);
  plan.token = short_hash(hash_bytes("cleanup-plan", names.dump()), 12);
  return plan;
}

json count_kinds(const std::map<Hash, std::string>& m) {
  std::map<std::string, long long> by;
  for (auto& [h, k] : m) ++by[k];
  json out = json::object();
  for (auto& [k, n] : by) out[k] = n;
  return out;
}

json sample(const std::set<std::string>& s, size_t n) {
  json out = json::array();
  for (auto& x : s) {
    if (out.size() >= n) break;
    out.push_back(x);
  }
  return out;
}

long long measured_bytes(Store& s, const std::map<Hash, std::string>& m) {
  long long total = 0;
  Stmt st(s.db(), "SELECT length(body) FROM object WHERE hash = ?");
  for (auto& [h, k] : m) {
    st.bind(1, h);
    if (st.step()) total += st.integer(0);
    st.reset();
  }
  return total;
}

// What the retained set starts from: if this changes, someone stored or moved something.
std::string fingerprint(Store& s) {
  std::string fp;
  for (auto& [name, value] : s.refs_with_prefix("")) fp += name + "=" + value + "\n";
  Stmt st(s.db(), "SELECT count(*), coalesce(max(id), 0) FROM wstep");
  if (st.step()) fp += std::to_string(st.integer(0)) + "/" + std::to_string(st.integer(1));
  Stmt rows(s.db(), "SELECT branch, gen FROM wstate ORDER BY branch");
  while (rows.step()) fp += "\n" + rows.text(0) + "@" + std::to_string(rows.integer(1));
  return fp;
}

// A pull or clone stores objects before the refs that lead to them, so while
// one runs, what it has fetched so far looks unreferenced. Cleanup waits for it.
void refuse_while_fetching(Store& s) {
  long long now = now_seconds();
  for (auto& [name, value] : s.refs_with_prefix("inflight/")) {
    long long started = 0;
    try {
      started = std::stoll(value);
    } catch (...) {
    }
    if (now - started < kInflightSeconds)
      throw std::runtime_error("a pull or clone is storing objects in this store (started " + format_time(started) +
                               ", " + name + "): run cleanup when it has finished");
  }
}

json parse_or(const std::string& text, json fallback) {
  try {
    return json::parse(text);
  } catch (...) {
    return fallback;
  }
}

json plan_json(Store& s, const Plan& plan, const CleanupRequest& req) {
  json purge = {{"patterns", plan.patterns},
                {"objects", plan.purge.size()},
                {"by_kind", count_kinds(plan.purge)},
                {"paths", plan.paths.size()},
                {"sample_paths", sample(plan.paths, 30)},
                {"history_steps", plan.history_steps}};
  if (!plan.still_present.empty()) {
    purge["still_present"] = {{"count", plan.still_present.size()}, {"paths", sample(plan.still_present, 30)}};
    purge["still_present_note"] =
        "These matching files are in a current state (a branch head, the working state or a remote head), so their "
        "current versions stay. To delete them too, remove them the ordinary way (hs rm --file <path>), commit, push, "
        "then plan again.";
  }
  json out = {{"store", {{"file_bytes", s.file_bytes()}, {"free_bytes", s.free_bytes()}, {"objects", plan.objects}}},
              {"purge", purge},
              {"unreachable", {{"objects", plan.garbage.size()}, {"by_kind", count_kinds(plan.garbage)}}},
              {"confirm", plan.token}};
  if (!req.unreachable) out["unreachable"]["note"] = "not included (unreachable = false)";
  if (req.sizes)
    out["bytes"] = {{"purge", measured_bytes(s, plan.purge)}, {"unreachable", measured_bytes(s, plan.garbage)}};
  bool nothing = plan.purge.empty() && plan.garbage.empty();
  out["next"] = nothing ? "nothing to delete"
                        : "to delete exactly this, run cleanup apply with the same options, confirm = \"" + plan.token +
                              "\" and a reason; the deletion is recorded with who ran it (hs deletions)";
  if (plan.history_steps)
    out["purge"]["history_note"] = std::to_string(plan.history_steps) +
                                   " lifecycle step(s) in hs history hold versions that go: rolling back to one "
                                   "brings the state back without those files' content.";
  return out;
}

}  // namespace

std::unordered_set<Hash> retained_objects(Store& s) {
  Roots roots = find_roots(s);
  std::unordered_set<Hash> reach;
  walk_commits(s, roots, reach);
  Plan none;
  close_over(s, scan_states(s, roots, false, none, reach), reach);
  return reach;
}

json cleanup_plan(Repo& repo, const CleanupRequest& req) {
  Plan plan = make_plan(repo, req);
  return plan_json(repo.store(), plan, req);
}

namespace {

// One cleanup run's deletion record and what it has deleted so far.
struct Run {
  long long id = 0;
  std::string action;
  long long done = 0, kept_back = 0;
  std::map<std::string, long long> by_kind;
};

// The record comes first: if anything stops half way, it says so.
void open_record(Store& s, const Plan& plan, const CleanupRequest& req, const Actor& who, Run& run) {
  run.action = plan.purge.empty() ? "gc" : plan.garbage.empty() ? "purge" : "purge+gc";
  json scope = req.scope();
  scope["compact"] = req.compact;
  scope["confirm"] = plan.token;
  if (!plan.patterns.empty()) scope["patterns"] = plan.patterns;
  s.transaction([&] {
    Stmt st(s.db(), "INSERT INTO deletion_log(time, action, actor, reason, scope, objects, bytes, status, details) "
                    "VALUES (?, ?, ?, ?, ?, 0, -1, 'running', '{}')");
    st.bind(1, now_seconds()).bind(2, run.action).bind(3, who.to_json().dump()).bind(4, trim(req.reason))
        .bind(5, scope.dump()).run();
    Stmt last(s.db(), "SELECT last_insert_rowid()");
    last.step();
    run.id = last.integer(0);
  });
}

// Closes the record, and names it in the lifecycle history. (The history step
// comes last: recording it can push an old step out, and that must not look
// like someone else changing the store while objects are being deleted.)
void close_record(Repo& repo, const Run& run, const std::string& status, long long bytes, const json& details,
                  const Actor& who, const std::string& reason) {
  Store& s = repo.store();
  s.transaction([&] {
    Stmt up(s.db(), "UPDATE deletion_log SET objects = ?, bytes = ?, status = ?, details = ? WHERE id = ?");
    up.bind(1, run.done).bind(2, bytes).bind(3, status).bind(4, details.dump()).bind(5, run.id).run();
    repo.record("cleanup", "", "",
                "cleanup #" + std::to_string(run.id) + " (" + run.action + (status == "done" ? "" : ", " + status) +
                    ") by " + who.describe() + ": " + trim(reason));
  });
}

// Deletes in batches, one transaction each. If refs or history moved since the
// plan (fp), it plans again and keeps whatever is retained again.
void delete_batches(Repo& repo, const CleanupRequest& req, const Plan& plan, std::string fp, Run& run) {
  Store& s = repo.store();
  std::vector<std::pair<Hash, std::string>> todo(plan.purge.begin(), plan.purge.end());
  todo.insert(todo.end(), plan.garbage.begin(), plan.garbage.end());
  for (size_t i = 0; i < todo.size(); i += kBatch) {
    refuse_while_fetching(s);
    s.transaction([&] {
      std::string now = fingerprint(s);
      if (now != fp) {
        Plan again = make_plan(repo, req);
        for (size_t j = i; j < todo.size(); ++j)
          if (!todo[j].second.empty() && !again.purge.count(todo[j].first) && !again.garbage.count(todo[j].first)) {
            todo[j].second.clear();
            ++run.kept_back;
          }
        fp = now;
      }
      Stmt tomb(s.db(), "INSERT OR REPLACE INTO purged(hash, kind, deletion) VALUES (?, ?, ?)");
      Stmt info(s.db(), "DELETE FROM def_info WHERE hash = ?"), refs(s.db(), "DELETE FROM def_ref WHERE hash = ?"),
          imports(s.db(), "DELETE FROM def_import WHERE hash = ?"), seen(s.db(), "DELETE FROM analyzed WHERE hash = ?");
      for (size_t j = i; j < std::min(todo.size(), i + kBatch); ++j) {
        auto& [h, kind] = todo[j];
        if (kind.empty()) continue;
        tomb.bind(1, h).bind(2, kind).bind(3, run.id).run();
        tomb.reset();
        s.erase(h);
        if (kind == "def" || kind == "file")
          for (Stmt* st : {&info, &refs, &imports, &seen}) {
            st->bind(1, h).run();
            st->reset();
          }
        ++run.done;
        ++run.by_kind[kind];
      }
    });
  }
}

// VACUUM: gives the free space back to the file system. "" if it worked.
std::string compact(Store& s) {
  try {
    s.exec("VACUUM");
    s.exec("PRAGMA wal_checkpoint(TRUNCATE)");
    return "";
  } catch (std::exception& e) {
    return e.what();
  }
}

// Who may, why, and which plan: refused before anything is read or deleted.
void check_request(Repo& repo, const Actor& who, const CleanupRequest& req, const std::string& confirm) {
  if (std::string no = repo.authority().refusal(repo, who, "cleanup"); !no.empty()) throw std::runtime_error(no);
  if (trim(req.reason).empty())
    throw std::runtime_error("a cleanup needs a reason: it is kept with the deletion record");
  if (trim(confirm).empty())
    throw std::runtime_error("cleanup apply needs the confirm token from a cleanup plan made with the same options");
  refuse_while_fetching(repo.store());
}

}  // namespace

json cleanup_apply(Repo& repo, const CleanupRequest& req, const std::string& confirm) {
  Store& s = repo.store();
  Actor who = repo.actor();
  check_request(repo, who, req, confirm);
  std::string fp = fingerprint(s);  // before planning: any change after it is noticed
  Plan plan = make_plan(repo, req);
  if (plan.token != trim(confirm))
    throw std::runtime_error("the plan is now " + plan.token + ", not " + trim(confirm) +
                             ": the store changed since it was made, or the options differ. Review the plan again.");

  long long file0 = s.file_bytes(), free0 = s.free_bytes();
  if (plan.purge.empty() && plan.garbage.empty()) {
    json out = {{"deleted", 0}, {"note", "nothing to delete"}};
    if (req.compact) {
      std::string err = compact(s);
      out["compacted"] = err.empty();
      if (!err.empty()) out["compact_error"] = err;
      out["freed_bytes"] = file0 - s.file_bytes();
    }
    return out;
  }

  Run run;
  open_record(s, plan, req, who, run);
  try {
    delete_batches(repo, req, plan, fp, run);
  } catch (std::exception& e) {
    close_record(repo, run, "failed", s.free_bytes() - free0, {{"error", e.what()}, {"by_kind", run.by_kind}}, who,
                 req.reason);
    throw;
  }

  long long free1 = s.free_bytes();
  std::string compact_error = req.compact ? compact(s) : "";
  bool compacted = req.compact && compact_error.empty();
  long long file2 = s.file_bytes(), free2 = s.free_bytes();
  long long freed = compacted ? file0 - file2 : free1 - free0;
  json details = {{"by_kind", run.by_kind},
                  {"purged_objects", plan.purge.size()},
                  {"unreachable_objects", plan.garbage.size()},
                  {"kept_back", run.kept_back},
                  {"paths", plan.paths.size()},
                  {"sample_paths", sample(plan.paths, 50)},
                  {"still_present", plan.still_present.size()},
                  {"history_steps", plan.history_steps},
                  {"file_bytes_before", file0},
                  {"file_bytes_after", file2},
                  {"compacted", compacted}};
  if (!compact_error.empty()) details["compact_error"] = compact_error;
  close_record(repo, run, "done", freed, details, who, req.reason);

  json out = {{"deletion", run.id},   {"action", run.action},   {"actor", who.to_json()},
              {"deleted", run.done},  {"by_kind", run.by_kind}, {"kept_back", run.kept_back},
              {"freed_bytes", freed}, {"file_bytes", file2},    {"free_bytes", free2},
              {"compacted", compacted}};
  if (!compact_error.empty()) out["compact_error"] = compact_error;
  if (!compacted)
    out["note"] = "the space is free inside the store file and is reused by new objects; run again with compact to "
                  "shrink the file (it holds the store while it runs)";
  return out;
}

json deletion_records(const Store& s, long long after, int limit) {
  json out = json::array();
  Stmt st(s.db(), "SELECT id, time, action, actor, reason, scope, objects, bytes, status, details FROM deletion_log "
                  "WHERE id > ? ORDER BY id DESC LIMIT ?");
  st.bind(1, after).bind(2, (long long)std::clamp(limit, 1, 1000));
  while (st.step())
    out.push_back({{"id", st.integer(0)},
                   {"time", format_time(st.integer(1))},
                   {"unix_time", st.integer(1)},
                   {"action", st.text(2)},
                   {"actor", parse_or(st.text(3), json::object())},
                   {"reason", st.text(4)},
                   {"scope", parse_or(st.text(5), json::object())},
                   {"objects", st.integer(6)},
                   {"bytes", st.integer(7)},
                   {"status", st.text(8)},
                   {"details", parse_or(st.text(9), json::object())}});
  return out;
}

json tombstone_json(const Tombstone& t) {
  return {{"h", t.hash},
          {"k", t.kind},
          {"deletion",
           {{"id", t.deletion}, {"time", t.time}, {"action", t.action}, {"reason", t.reason},
            {"actor", parse_or(t.actor, json::object())}}}};
}

int record_hub_tombstones(Repo& repo, const std::string& remote, const json& purged) {
  Store& s = repo.store();
  std::map<long long, std::vector<const json*>> by;
  for (auto& p : purged) {
    if (!p.is_object() || !p.contains("h")) continue;
    Hash h = p["h"];
    if (s.has(h) || s.tombstone(h)) continue;
    by[p.value("/deletion/id"_json_pointer, 0LL)].push_back(&p);
  }
  int n = 0;
  if (by.empty()) return 0;
  s.transaction([&] {
    for (auto& [hub_id, items] : by) {
      const json& d = (*items.front())["deletion"];
      json scope = {{"origin", remote}, {"hub_deletion", hub_id}};
      long long local = 0;
      {
        Stmt find(s.db(), "SELECT id FROM deletion_log WHERE action = 'hub' AND scope = ?");
        find.bind(1, scope.dump());
        if (find.step()) local = find.integer(0);
      }
      if (!local) {
        Stmt st(s.db(), "INSERT INTO deletion_log(time, action, actor, reason, scope, objects, bytes, status, details) "
                        "VALUES (?, 'hub', ?, ?, ?, ?, 0, 'done', ?)");
        json details = {{"recorded", now_seconds()}, {"recorded_by", repo.agent()},
                        {"note", "deleted on the hub " + remote + "; this store learned of it on a pull"},
                        {"hub_action", d.value("action", "")}};
        st.bind(1, d.value("time", now_seconds())).bind(2, d.value("actor", json::object()).dump())
            .bind(3, d.value("reason", "")).bind(4, scope.dump()).bind(5, (long long)items.size())
            .bind(6, details.dump()).run();
        Stmt last(s.db(), "SELECT last_insert_rowid()");
        last.step();
        local = last.integer(0);
      } else {
        Stmt up(s.db(), "UPDATE deletion_log SET objects = objects + ? WHERE id = ?");
        up.bind(1, (long long)items.size()).bind(2, local).run();
      }
      Stmt tomb(s.db(), "INSERT OR IGNORE INTO purged(hash, kind, deletion) VALUES (?, ?, ?)");
      for (auto* p : items) {
        tomb.bind(1, (*p)["h"].get<std::string>()).bind(2, p->value("k", "")).bind(3, local).run();
        tomb.reset();
        ++n;
      }
    }
  });
  return n;
}

}  // namespace hs
