#include "ops/migrate.h"

#include <sqlite3.h>

#include <algorithm>
#include <ctime>
#include <deque>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_set>

#include "core/model.h"
#include "core/store.h"
#include "ops/cleanup.h"
#include "ops/repo.h"
#include "ops/workrows.h"

namespace hs {

using json = nlohmann::json;

int stored_format(const fs::path& db) {
  if (!fs::exists(db)) return 0;
  sqlite3* h = nullptr;
  if (sqlite3_open_v2(to_generic(db).c_str(), &h, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    sqlite3_close(h);
    throw std::runtime_error("cannot open " + to_generic(db));
  }
  int version = 0;
  sqlite3_stmt* st = nullptr;
  if (sqlite3_prepare_v2(h, "SELECT value FROM meta WHERE key = 'schema_version'", -1, &st, nullptr) == SQLITE_OK &&
      sqlite3_step(st) == SQLITE_ROW)
    version = std::atoi((const char*)sqlite3_column_text(st, 0));
  sqlite3_finalize(st);
  sqlite3_close(h);
  return version;
}

namespace {

std::string today() {
  std::time_t t = (std::time_t)now_seconds();
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[16];
  std::strftime(buf, sizeof buf, "%Y%m%d", &tm);
  return buf;
}

// A consistent copy of the database, whatever is in its write-ahead log.
fs::path backup_copy(const fs::path& db, int from) {
  fs::path to = db.parent_path() / ("store.format" + std::to_string(from) + "-backup-" + today() + ".db");
  if (db.filename() != "store.db")
    to = db.parent_path() / (to_generic(db.stem()) + ".format" + std::to_string(from) + "-backup-" + today() + ".db");
  for (int n = 2; fs::exists(to); ++n) {
    std::string name = to_generic(to.stem());
    size_t cut = name.find("-n");
    if (cut != std::string::npos) name.resize(cut);
    to = to.parent_path() / (name + "-n" + std::to_string(n) + ".db");
  }
  sqlite3* h = nullptr;
  if (sqlite3_open_v2(to_generic(db).c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
    sqlite3_close(h);
    throw std::runtime_error("cannot open " + to_generic(db) + " to copy it");
  }
  sqlite3_busy_timeout(h, 10000);
  std::string target = to_generic(to), sql = "VACUUM INTO '";
  for (char c : target) sql += c == '\'' ? std::string("''") : std::string(1, c);
  sql += "'";
  char* err = nullptr;
  int rc = sqlite3_exec(h, sql.c_str(), nullptr, nullptr, &err);
  std::string msg = err ? err : "";
  sqlite3_free(err);
  sqlite3_close(h);
  if (rc != SQLITE_OK) {
    std::error_code ec;
    fs::remove(to, ec);
    throw std::runtime_error("could not copy the store before converting it (" + msg + "). Nothing was changed. "
                             "Free some disk space, or pass --no-backup after copying it yourself.");
  }
  return to;
}

long long count(Store& s, const char* sql, const std::string& branch) {
  Stmt st(s.db(), sql);
  st.bind(1, branch);
  return st.step() ? st.integer(0) : 0;
}

bool table_exists(Store& s, const std::string& name) {
  Stmt st(s.db(), "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?");
  st.bind(1, name);
  return st.step();
}

// --- First commits -------------------------------------------------------
//
// The commits of before are not carried over. Each commit a ref still names
// (a branch head, the hub's head as this clone last saw it, the head last
// published) becomes one commit with the same state and no history: the first
// commit of the row store.
//
// It is made from the old commit alone (its state, its time, its id), so a hub
// and every clone of it make the same first commit from the same old one, each
// on its own machine, and are in step afterwards without exchanging anything.
// A clone whose branch holds commits it never pushed keeps them as one commit
// on top of the hub's first commit, so its push goes through as before.

std::unordered_set<Hash> history_of(Store& s, const Hash& head) {
  std::unordered_set<Hash> out;
  std::deque<Hash> q{head};
  while (!q.empty()) {
    Hash h = q.front();
    q.pop_front();
    if (out.count(h) || s.kind_of(h) != "commit") continue;
    out.insert(h);
    for (auto& p : load_commit(s, h).parents) q.push_back(p);
  }
  return out;
}

std::string first_line(const std::string& text) {
  return text.substr(0, text.find('\n'));
}

Hash first_commit(Store& s, const Hash& was) {
  Commit old = load_commit(s, was), c;
  c.ns = old.ns;
  c.author = "hashstash";
  c.time = old.time;
  c.message = "First commit of the row store: the project as it stood at #" + short_hash(was) +
              ". Earlier history was not carried over.";
  return put_commit(s, c);
}

// The commits of was that are not in the history of bases, as one commit on
// the first commits of bases.
Hash commit_on(Store& s, const Hash& was, const std::vector<Hash>& bases, const std::map<Hash, Hash>& now) {
  std::unordered_set<Hash> under;
  for (auto& b : bases)
    for (auto& h : history_of(s, b)) under.insert(h);
  std::vector<std::pair<long long, Hash>> own;
  for (auto& h : history_of(s, was))
    if (!under.count(h)) own.push_back({load_commit(s, h).time, h});
  std::sort(own.begin(), own.end());
  Commit old = load_commit(s, was), c;
  c.ns = old.ns;
  c.author = old.author;
  c.time = old.time;
  for (auto& b : bases) c.parents.push_back(now.at(b));
  if (own.size() <= 1) {
    c.message = old.message;
    c.changes = old.changes;
  } else {
    c.message = std::to_string(own.size()) + " commits from before the row store, as one:";
    std::set<std::string> listed;
    for (auto& [time, h] : own) {
      Commit one = load_commit(s, h);
      c.message += "\n- " + first_line(one.message) + " (" + one.author + ")";
      for (auto& line : one.changes)
        if (listed.insert(line).second) c.changes.push_back(line);
    }
  }
  return put_commit(s, c);
}

bool is_remote_head(const std::string& ref) {  // remote/<name>/<branch>, not remote/<name> (its address)
  return ref.rfind("remote/", 0) == 0 && ref.find('/', 7) != std::string::npos;
}

struct Restart {
  long long commits_before = 0, commits = 0, objects_removed = 0, objects_missing = 0;
  json removed_by_kind = json::object();
};

Restart restart_history(Store& s) {
  Restart out;
  {
    Stmt n(s.db(), "SELECT count(*) FROM object WHERE kind = 'commit'");
    if (n.step()) out.commits_before = n.integer(0);
  }
  std::map<std::string, Hash> named;  // ref -> the commit it names
  for (auto& [name, value] : s.refs_with_prefix(""))
    if (value.size() >= 32 && s.kind_of(value) == "commit") named[name] = value;
  // A remote head this clone fetched and never moved its branch to (a pull
  // that stopped on uncommitted changes): the branch is what it has of the
  // hub, so that is what it last saw.
  for (auto& [name, value] : named) {
    if (!is_remote_head(name)) continue;
    auto mine = named.find("branch/" + name.substr(name.rfind('/') + 1));
    if (mine != named.end() && mine->second != value && history_of(s, value).count(mine->second)) value = mine->second;
  }
  std::set<Hash> shared;                 // what the hub has, as far as this store knows
  std::unordered_set<Hash> shared_history;
  for (auto& [name, value] : named)
    if (is_remote_head(name) && shared.insert(value).second)
      for (auto& h : history_of(s, value)) shared_history.insert(h);
  std::map<Hash, Hash> now;
  for (auto& h : shared) now[h] = first_commit(s, h);
  for (auto& [name, value] : named) {
    if (now.count(value)) continue;
    std::vector<Hash> bases;
    if (!shared_history.count(value)) {
      auto mine = history_of(s, value);
      for (auto& b : shared)
        if (mine.count(b)) bases.push_back(b);
      // Only the nearest: a base inside another base's history adds nothing.
      std::vector<Hash> nearest;
      for (auto& b : bases) {
        bool inside = false;
        for (auto& other : bases)
          if (other != b && history_of(s, other).count(b)) inside = true;
        if (!inside) nearest.push_back(b);
      }
      bases = nearest;
    }
    now[value] = bases.empty() ? first_commit(s, value) : commit_on(s, value, bases, now);
  }
  for (auto& [name, value] : named) s.set_ref(name, now.at(value));
  {
    std::set<Hash> kept;
    for (auto& [was, is] : now) kept.insert(is);
    out.commits = (long long)kept.size();
  }

  // What was recorded about the commits of before goes with them: reviews of
  // them, the list of pushes that brought them. A request keeps the commit it
  // was resolved at when that commit is one that was kept.
  s.exec("DELETE FROM review");
  s.exec("DELETE FROM commit_review");
  s.exec("DELETE FROM push_log");
  for (auto& [name, value] : s.refs_with_prefix(""))
    if (name == "hub/review_seq" || (name.rfind("remote/", 0) == 0 && name.size() > 11 &&
                                     name.compare(name.size() - 11, 11, "/review_seq") == 0))
      s.set_ref(name, "0");  // reviews are numbered from the start again
  {
    Stmt req(s.db(), "UPDATE request SET commit_hash = ? WHERE commit_hash = ?");
    Stmt step(s.db(), "UPDATE wstep SET commit_hash = ? WHERE commit_hash = ?");
    for (auto& [was, is] : now) {
      req.bind(1, is).bind(2, was).run();
      req.reset();
      step.bind(1, is).bind(2, was).run();
      step.reset();
    }
    // A step that names a commit that is not kept names none.
    std::set<Hash> kept;
    for (auto& [was, is] : now) kept.insert(is);
    std::vector<std::string> other;
    Stmt all(s.db(), "SELECT DISTINCT commit_hash FROM wstep WHERE commit_hash <> ''");
    while (all.step())
      if (!kept.count(all.text(0))) other.push_back(all.text(0));
    Stmt clear(s.db(), "UPDATE wstep SET commit_hash = '' WHERE commit_hash = ?");
    for (auto& h : other) {
      clear.bind(1, h).run();
      clear.reset();
    }
  }

  // Only what the kept commits and the working rows lead to stays.
  empty_namespace(s);  // the head state of a branch without commits: always stored
  auto keep = retained_objects(s);
  s.exec("CREATE TEMP TABLE IF NOT EXISTS keep_object (hash TEXT PRIMARY KEY) WITHOUT ROWID");
  s.exec("DELETE FROM keep_object");
  {
    Stmt in(s.db(), "INSERT OR IGNORE INTO keep_object(hash) VALUES (?)");
    for (auto& h : keep) {
      in.bind(1, h).run();
      in.reset();
    }
  }
  {
    Stmt gone(s.db(), "SELECT kind, count(*) FROM object WHERE hash NOT IN (SELECT hash FROM keep_object) GROUP BY kind");
    while (gone.step()) {
      out.removed_by_kind[gone.text(0)] = gone.integer(1);
      out.objects_removed += gone.integer(1);
    }
    Stmt here(s.db(), "SELECT count(*) FROM keep_object WHERE hash IN (SELECT hash FROM object)");
    if (here.step()) out.objects_missing = (long long)keep.size() - here.integer(0);
  }
  s.exec("DELETE FROM object WHERE hash NOT IN (SELECT hash FROM keep_object)");
  for (const char* t : {"def_info", "def_ref", "def_import", "analyzed"})
    s.exec((std::string("DELETE FROM ") + t + " WHERE hash NOT IN (SELECT hash FROM keep_object)").c_str());
  // Verification results are kept for the states that are still there.
  {
    Stmt in(s.db(), "INSERT OR IGNORE INTO keep_object(hash) VALUES (?)");
    for (auto& [was, is] : now) {
      in.bind(1, load_commit(s, is).ns).run();
      in.reset();
    }
    std::vector<std::string> branches;
    Stmt b(s.db(), "SELECT branch FROM wstate");
    while (b.step()) branches.push_back(b.text(0));
    for (auto& name : branches) {
      in.bind(1, hash_namespace(work_rows_load(s, name))).run();
      in.reset();
    }
  }
  s.exec("DELETE FROM verification WHERE ns NOT IN (SELECT hash FROM keep_object)");
  s.exec("DROP TABLE keep_object");
  if (out.objects_removed > 0) {
    Stmt log(s.db(), "INSERT INTO deletion_log(time, action, actor, reason, scope, objects, bytes, status, details) "
                     "VALUES (?, 'migrate', ?, ?, '{}', ?, -1, 'done', ?)");
    json actor = {{"name", "hs migrate"}, {"method", "declared"}, {"verified", false}};
    json details = {{"kinds", out.removed_by_kind}, {"commits_before", out.commits_before}, {"commits", out.commits}};
    log.bind(1, now_seconds())
        .bind(2, actor.dump())
        .bind(3, std::string("store converted to format ") + std::to_string(kStoreVersion) +
                     ": the history of before was not carried over")
        .bind(4, out.objects_removed)
        .bind(5, details.dump())
        .run();
  }
  return out;
}

// Gives the space of what was removed back to the file system. "" if it worked.
std::string shrink(const fs::path& db) {
  sqlite3* h = nullptr;
  if (sqlite3_open_v2(to_generic(db).c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
    sqlite3_close(h);
    return "could not open the store to shrink it";
  }
  sqlite3_busy_timeout(h, 10000);
  auto pages = [&](const char* sql) {
    long long n = 0;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(h, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return n;
  };
  // Rewriting the file costs its whole size in time and disk: only when a
  // tenth of it or more is free. Free pages are used again either way.
  long long all = pages("PRAGMA page_count"), unused = pages("PRAGMA freelist_count");
  char* err = nullptr;
  std::string msg;
  if (unused * 10 >= all && sqlite3_exec(h, "VACUUM", nullptr, nullptr, &err) != SQLITE_OK) msg = err ? err : "VACUUM failed";
  sqlite3_free(err);
  sqlite3_exec(h, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
  sqlite3_close(h);
  return msg;
}

}  // namespace

json migrate_plain_store(const fs::path& db, const MigrateOptions& opt) {
  int from = stored_format(db);
  json out = {{"store", to_generic(db)}, {"from", from}, {"to", kStoreVersion}, {"migrated", false}};
  if (!fs::exists(db) || from == kStoreVersion) return out;
  if (from > kStoreVersion)
    throw std::runtime_error(to_generic(db) + " uses format " + std::to_string(from) + ", written by a newer hashstash");
  if (opt.backup) out["backup"] = to_generic(backup_copy(db, from));
  Store s(to_generic(db), false, true);
  s.transaction([&] {
    if (!s.refs_with_prefix("work/").empty())
      throw std::runtime_error(to_generic(db) + " holds a project: convert it with hs migrate in its folder");
    if (table_exists(s, "history")) s.exec("DROP TABLE history");
    s.set_format(kStoreVersion);
  });
  out["migrated"] = true;
  return out;
}

json migrate_project(const fs::path& root, const MigrateOptions& opt) {
  fs::path db = root / ".hs" / "store.db";
  if (!fs::exists(db)) throw std::runtime_error("no hashstash project at " + to_generic(root));
  int from = stored_format(db);
  json out = {{"project", to_generic(root)}, {"from", from}, {"to", kStoreVersion}, {"migrated", false}};
  if (from == kStoreVersion) {
    out["note"] = "already in the current format";
    return out;
  }
  if (from > kStoreVersion)
    throw std::runtime_error(to_generic(db) + " uses format " + std::to_string(from) + ", written by a newer hashstash; "
                             "this one works on format " + std::to_string(kStoreVersion));
  if (opt.backup) out["backup"] = to_generic(backup_copy(db, from));

  auto repo = Repo::open_migrating(root);
  Store& s = repo->store();
  json branches = json::array();
  long long dropped = 0;
  Restart restart;
  s.transaction([&] {
    const std::string head = s.ref("HEAD").value_or("main");
    auto works = s.refs_with_prefix("work/");
    for (auto& [name, value] : works) {
      std::string branch = name.substr(5);
      json b = {{"branch", branch}};
      if (value.empty() || !s.has(value)) {
        b["note"] = "its working state is not in the store: it starts from the branch head";
        branches.push_back(b);
        continue;
      }
      Namespace work = load_namespace(s, value);
      s.set_ref("HEAD", branch);  // the rows are written for the repo's branch
      repo->adopt_work(nullptr);
      WorkSaveOptions how{"migrate", "working state converted from store format " + std::to_string(from), true};
      WorkSaved saved = work_rows_save(*repo, nullptr, work, how);
      // The rows must amount to the state that was there, to the bit.
      Hash rebuilt = hash_namespace(work_rows_load(s, branch));
      if (rebuilt != value)
        throw std::runtime_error("branch " + branch + ": the converted working state (#" + short_hash(rebuilt) +
                                 ") is not the stored one (#" + short_hash(value) + "). Nothing was changed.");
      auto wrong = work_rows_check(*repo);
      if (!wrong.empty())
        throw std::runtime_error("branch " + branch + ": the converted rows do not rebuild their files (" + wrong[0] +
                                 "). Nothing was changed.");
      // Not history: the one step this made keeps no list of every file, and
      // nobody is on record as the writer of what was already there.
      {
        Stmt c(s.db(), "DELETE FROM wchange WHERE step = ?");
        c.bind(1, saved.step).run();
        Stmt o(s.db(), "DELETE FROM wowner WHERE branch = ?");
        o.bind(1, branch).run();
      }
      Hash head_ns;
      if (auto h = s.ref("branch/" + branch); h && !h->empty() && s.has(*h)) head_ns = load_commit(s, *h).ns;
      b["files"] = count(s, "SELECT count(*) FROM wfile WHERE branch = ?", branch);
      b["blocks"] = count(s, "SELECT count(*) FROM wblock WHERE branch = ? AND type <> 't'", branch);
      b["texts"] = count(s, "SELECT count(*) FROM wblock WHERE branch = ? AND type = 't'", branch);
      b["namespace"] = short_hash(value);
      b["uncommitted"] = head_ns.empty() ? !work.files.empty() : head_ns != value;
      branches.push_back(b);
      s.delete_ref(name);
    }
    s.set_ref("HEAD", head);
    repo->adopt_work(nullptr);
    if (table_exists(s, "history")) {
      {
        Stmt n(s.db(), "SELECT count(*) FROM history");
        if (n.step()) dropped = n.integer(0);
      }  // the statement is closed before its table goes
      s.exec("DROP TABLE history");
    }
    // The commits of before go, and everything only they led to. What is
    // left must still be whole: each branch's rows rebuild their files, to
    // the same state as before.
    std::map<std::string, Hash> states;
    for (auto& b : branches)
      if (b.contains("namespace")) states[b["branch"]] = hash_namespace(work_rows_load(s, b["branch"]));
    restart = restart_history(s);
    for (auto& [branch, state] : states) {
      s.set_ref("HEAD", branch);
      repo->adopt_work(nullptr);
      auto wrong = work_rows_check(*repo);
      if (hash_namespace(work_rows_load(s, branch)) != state || !wrong.empty())
        throw std::runtime_error("branch " + branch + ": the working state is not whole without the history of before (" +
                                 (wrong.empty() ? std::string("its state changed") : wrong[0]) + "). Nothing was changed.");
    }
    s.set_ref("HEAD", head);
    repo->adopt_work(nullptr);
    s.set_format(kStoreVersion);
  });
  repo.reset();
  out["migrated"] = true;
  out["branches"] = branches;
  out["history_steps_dropped"] = dropped;
  out["commits_before"] = restart.commits_before;
  out["commits"] = restart.commits;
  out["objects_removed"] = restart.objects_removed;
  if (restart.objects_missing > 0) out["objects_missing"] = restart.objects_missing;
  if (opt.compact && restart.objects_removed > 0) {
    std::string failed = shrink(db);
    if (!failed.empty()) out["shrink"] = "the file was not made smaller (" + failed + "): hs cleanup --compact does it";
  }
  bool uncommitted = false;
  for (auto& b : branches) uncommitted = uncommitted || b.value("uncommitted", false);
  std::string note = "The project starts again from its current state: each branch has one first commit, and the "
                     "commits, reviews, push list, lifecycle history and rollback points of before were not carried "
                     "over. The backup copy is the store as it was.";
  if (uncommitted)
    note += " There are uncommitted changes: they are kept, with no writer on record, so a commit takes them only "
            "when it names them (hs commit -m \"...\" <name or file>).";
  out["note"] = note;
  return out;
}

}  // namespace hs
