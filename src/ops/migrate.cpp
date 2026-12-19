#include "ops/migrate.h"

#include <sqlite3.h>

#include <ctime>
#include <stdexcept>

#include "core/store.h"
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
    s.set_format(kStoreVersion);
  });
  out["migrated"] = true;
  out["branches"] = branches;
  out["history_steps_dropped"] = dropped;
  bool uncommitted = false;
  for (auto& b : branches) uncommitted = uncommitted || b.value("uncommitted", false);
  std::string note = "The lifecycle history and rollback points were not carried over. The old working-state copies "
                     "they referred to are unreferenced now: hs cleanup lists them and removes them.";
  if (uncommitted)
    note += " There are uncommitted changes: they are kept, with no writer on record, so a commit takes them only "
            "when it names them (hs commit -m \"...\" <name or file>).";
  out["note"] = note;
  return out;
}

}  // namespace hs
