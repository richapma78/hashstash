#include "core/store.h"
#include "core/read_budget.h"

#include <sqlite3.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <stdexcept>

#include "core/diagnostics.h"
#include "core/util.h"
namespace hs {

std::string Tombstone::describe() const {
  std::string who = "someone";
  try {
    auto j = nlohmann::json::parse(actor);
    if (j.is_object() && !j.value("name", "").empty()) who = j.value("name", "");
  } catch (...) {
  }
  return "deleted by " + who + " on " + format_time(time) + " (deletion #" + std::to_string(deletion) +
         (reason.empty() ? "" : ": " + reason) + ")";
}

PurgedObject::PurgedObject(const Tombstone& t)
    : std::runtime_error("object #" + short_hash(t.hash) + " (" + t.kind + ") was " + t.describe()), tomb(t) {}

// ---------------------------------------------------------------- Stmt

Stmt::Stmt(sqlite3* db, const char* sql) : db_(db) {
  if (sqlite3_prepare_v2(db, sql, -1, &st_, nullptr) != SQLITE_OK)
    throw std::runtime_error(std::string("sqlite prepare: ") + sqlite3_errmsg(db) +
                             " in: " + sql);
}
Stmt::~Stmt() { sqlite3_finalize(st_); }
Stmt& Stmt::bind(int i, const std::string& v) {
  sqlite3_bind_text(st_, i, v.data(), (int)v.size(), SQLITE_TRANSIENT);
  return *this;
}
Stmt& Stmt::bind_blob(int i, const std::string& v) {
  sqlite3_bind_blob(st_, i, v.data(), (int)v.size(), SQLITE_TRANSIENT);
  return *this;
}
Stmt& Stmt::bind(int i, long long v) {
  sqlite3_bind_int64(st_, i, v);
  return *this;
}
Stmt& Stmt::bind_null(int i) {
  sqlite3_bind_null(st_, i);
  return *this;
}
bool Stmt::step() {
  ReadBudget::check();
  int rc = sqlite3_step(st_);
  if (rc == SQLITE_ROW) return true;
  if (rc == SQLITE_DONE) return false;
  throw std::runtime_error(std::string("sqlite step: ") + sqlite3_errmsg(db_));
}
void Stmt::run() {
  while (step()) {
  }
}
void Stmt::reset() {
  sqlite3_reset(st_);
  sqlite3_clear_bindings(st_);
}
std::string Stmt::text(int col) const {
  auto p = (const char*)sqlite3_column_text(st_, col);
  return p ? std::string(p, sqlite3_column_bytes(st_, col)) : std::string();
}
std::string Stmt::blob(int col) const {
  auto p = (const char*)sqlite3_column_blob(st_, col);
  return p ? std::string(p, sqlite3_column_bytes(st_, col)) : std::string();
}
long long Stmt::integer(int col) const { return sqlite3_column_int64(st_, col); }
bool Stmt::is_null(int col) const { return sqlite3_column_type(st_, col) == SQLITE_NULL; }

// ---------------------------------------------------------------- Store

static const char* kSchema = R"SQL(
CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS object (
  hash TEXT PRIMARY KEY NOT NULL,
  kind TEXT NOT NULL,
  body BLOB NOT NULL
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS ref (name TEXT PRIMARY KEY, value TEXT NOT NULL) WITHOUT ROWID;

-- Locks are leases on a definition's lineage id (or a fragment id).
CREATE TABLE IF NOT EXISTS lock (
  target TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  holder TEXT NOT NULL,
  acquired INTEGER NOT NULL,
  expires INTEGER NOT NULL
) WITHOUT ROWID;

-- Per-definition analysis, keyed by content hash: computed once, kept forever.
CREATE TABLE IF NOT EXISTS def_info (
  hash TEXT PRIMARY KEY,
  lang TEXT NOT NULL,
  kind TEXT NOT NULL,
  name TEXT NOT NULL,
  lines INTEGER NOT NULL,
  signature TEXT NOT NULL,
  doc TEXT NOT NULL
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS def_ref (
  hash TEXT NOT NULL,     -- the calling definition (or file module code)
  name TEXT NOT NULL,     -- what it calls, as written: "foo", "self.bar", "os.path.join"
  kind TEXT NOT NULL,     -- "call" for now
  line INTEGER NOT NULL   -- 1-based line within the definition's own text
);
CREATE INDEX IF NOT EXISTS def_ref_hash ON def_ref(hash);
CREATE TABLE IF NOT EXISTS def_import (
  hash TEXT NOT NULL,
  module TEXT NOT NULL,
  name TEXT NOT NULL,
  alias TEXT NOT NULL,
  level INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS def_import_hash ON def_import(hash);

-- Resolved call graph for the working namespace; rebuilt with the name index.
-- A file's module-level code is the node "<file>:<module>".
CREATE TABLE IF NOT EXISTS edge (
  caller TEXT NOT NULL,
  callee TEXT NOT NULL,      -- qualified name, or "" when unresolved
  name TEXT NOT NULL,        -- as written in the caller
  line INTEGER NOT NULL,
  confidence TEXT NOT NULL   -- exact | likely | ambiguous | external
);
CREATE INDEX IF NOT EXISTS edge_caller ON edge(caller);
CREATE INDEX IF NOT EXISTS edge_callee ON edge(callee);
CREATE TABLE IF NOT EXISTS analyzed (hash TEXT PRIMARY KEY) WITHOUT ROWID;

-- The name index for the working namespace; rebuilt whenever it changes.
CREATE TABLE IF NOT EXISTS name_index (
  qname TEXT PRIMARY KEY,
  short TEXT NOT NULL,
  file TEXT NOT NULL,
  hash TEXT NOT NULL,
  lineage TEXT NOT NULL,
  kind TEXT NOT NULL,
  lang TEXT NOT NULL,
  parent TEXT NOT NULL,
  seq INTEGER NOT NULL
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS name_index_short ON name_index(short);
CREATE INDEX IF NOT EXISTS name_index_file ON name_index(file);
CREATE INDEX IF NOT EXISTS name_index_hash ON name_index(hash);
CREATE VIRTUAL TABLE IF NOT EXISTS name_fts USING fts5(qname, short, signature, doc, tokenize='unicode61 tokenchars ''_''');

-- The working state (uncommitted), as rows: see docs/WORKING-STATE.md and
-- ops/workrows.h. Content and layout are separate rows, so agents changing
-- different definitions write different rows.
-- A file: kind, language, the text after its last block (all of its text when
-- it has no definitions) and, for a blob, its hash. For a split file, hash is
-- the file object built from the rows when it was last saved.
CREATE TABLE IF NOT EXISTS wfile (
  branch TEXT NOT NULL,
  path TEXT NOT NULL,
  kind TEXT NOT NULL,           -- file | blob
  lang TEXT NOT NULL,
  hash TEXT NOT NULL,
  PRIMARY KEY (branch, path)
) WITHOUT ROWID;
-- A block's content. A definition (d: whatever the file's language splits it
-- into), keyed by lineage id; a fragment of one (f); a text between blocks (t).
CREATE TABLE IF NOT EXISTS wblock (
  branch TEXT NOT NULL,
  id TEXT NOT NULL,
  type TEXT NOT NULL,           -- d | f | t
  lang TEXT NOT NULL,
  kind TEXT NOT NULL,
  name TEXT NOT NULL,
  text BLOB NOT NULL,           -- t: the text. d: its text when nothing is placed in it
  frag TEXT NOT NULL,           -- f: the fragment object
  norm TEXT NOT NULL,           -- d: norm and lines of its own text, valid for the text hashing to own
  lines INTEGER NOT NULL,
  own TEXT NOT NULL,
  tree TEXT NOT NULL,           -- d: the def object built from the rows when its file was last saved
  qname TEXT NOT NULL,          -- d: its qualified name then
  PRIMARY KEY (branch, id)
) WITHOUT ROWID;
-- A block's place: its container (f:<path>, or the id of the definition it is
-- in) and its order there (okey, then block). The layout: moving a block writes
-- this row and no content row.
CREATE TABLE IF NOT EXISTS wplace (
  branch TEXT NOT NULL,
  block TEXT NOT NULL,
  file TEXT NOT NULL,
  container TEXT NOT NULL,
  okey TEXT NOT NULL,
  PRIMARY KEY (branch, block)
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS wplace_file ON wplace(branch, file);
CREATE INDEX IF NOT EXISTS wplace_order ON wplace(branch, container, okey, block);
CREATE TABLE IF NOT EXISTS wtest (
  branch TEXT NOT NULL, def TEXT NOT NULL, test TEXT NOT NULL,
  PRIMARY KEY (branch, def, test)
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS wtest_test ON wtest(branch, test);
CREATE TABLE IF NOT EXISTS wattach (
  branch TEXT NOT NULL, def TEXT NOT NULL, hash TEXT NOT NULL,
  PRIMARY KEY (branch, def)
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS wignore (
  branch TEXT NOT NULL, pattern TEXT NOT NULL, why TEXT NOT NULL,
  PRIMARY KEY (branch, pattern)
) WITHOUT ROWID;
-- Who last wrote each uncommitted target (ops/scope.h), noted when it is written.
CREATE TABLE IF NOT EXISTS wowner (
  branch TEXT NOT NULL, target TEXT NOT NULL, agent TEXT NOT NULL, step INTEGER NOT NULL,
  PRIMARY KEY (branch, target)
) WITHOUT ROWID;
-- One row per branch: how many times its working state changed. A reader that
-- has the rows of one count need not read them again while it is unchanged.
CREATE TABLE IF NOT EXISTS wstate (
  branch TEXT PRIMARY KEY, gen INTEGER NOT NULL
) WITHOUT ROWID;
-- Lifecycle history: every step on a branch (import, update, commit, verify,
-- rollback...) and, in wchange, what it changed: before and after per file,
-- name, test link, note and ignore rule. A recorded state is rebuilt by undoing
-- the steps after it. Rolling back adds a step, so nothing is lost.
CREATE TABLE IF NOT EXISTS wstep (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  branch TEXT NOT NULL,
  gen INTEGER NOT NULL,         -- the working state's count after this step
  time INTEGER NOT NULL,
  step TEXT NOT NULL,
  commit_hash TEXT NOT NULL,
  agent TEXT NOT NULL,
  message TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS wstep_branch ON wstep(branch, id);
CREATE TABLE IF NOT EXISTS wchange (
  step INTEGER NOT NULL,
  seq INTEGER NOT NULL,
  kind TEXT NOT NULL,           -- file | name | test | notes | ignore
  key TEXT NOT NULL,
  before TEXT NOT NULL,         -- "" = absent
  after TEXT NOT NULL,
  PRIMARY KEY (step, seq)
) WITHOUT ROWID;

-- Verification results, keyed by the namespace they were run against.
CREATE TABLE IF NOT EXISTS verification (
  ns TEXT PRIMARY KEY,
  status TEXT NOT NULL,      -- passed | failed
  time INTEGER NOT NULL,
  agent TEXT NOT NULL,
  report TEXT NOT NULL       -- JSON
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS test_result (
  suite TEXT NOT NULL,       -- suite hash of the definition under test
  test TEXT NOT NULL,        -- test qualified name
  test_hash TEXT NOT NULL,
  status TEXT NOT NULL,      -- passed | failed | error
  time INTEGER NOT NULL,
  output TEXT NOT NULL,
  PRIMARY KEY (suite, test)
) WITHOUT ROWID;

-- Files written by the last render into each output folder.
CREATE TABLE IF NOT EXISTS render_manifest (
  out_dir TEXT NOT NULL,
  path TEXT NOT NULL,
  hash TEXT NOT NULL,
  size INTEGER NOT NULL DEFAULT -1,  -- of the file as written (-1: unknown, compare the bytes)
  mtime INTEGER NOT NULL DEFAULT 0,  -- its modification time after writing (or after checking it)
  PRIMARY KEY (out_dir, path)
) WITHOUT ROWID;

-- Reviews of commits by people and AI agents. Append-only; synced with the
-- hub by id (rowid orders them on the hub for incremental pulls).
CREATE TABLE IF NOT EXISTS review (
  id TEXT PRIMARY KEY,
  commit_hash TEXT NOT NULL,
  reviewer TEXT NOT NULL,
  kind TEXT NOT NULL,        -- human | ai
  verdict TEXT NOT NULL,     -- approved | changes_requested | comment
  summary TEXT NOT NULL,
  comments TEXT NOT NULL,    -- JSON [{name, line, text}]
  time INTEGER NOT NULL,
  synced INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS review_commit ON review(commit_hash);

-- The review flag per commit, kept current as reviews arrive:
-- level = unreviewed | ai (only AI reviewed) | human (a person reviewed too).
CREATE TABLE IF NOT EXISTS commit_review (
  commit_hash TEXT PRIMARY KEY,
  level TEXT NOT NULL,
  ai_reviewed INTEGER NOT NULL,
  human_reviewed INTEGER NOT NULL,
  human_approved INTEGER NOT NULL,
  ai_verdict TEXT NOT NULL,     -- latest AI verdict, or ''
  human_verdict TEXT NOT NULL,  -- latest human verdict, or ''
  updated INTEGER NOT NULL
) WITHOUT ROWID;

-- Pushes accepted (on a hub) or made (on a client).
CREATE TABLE IF NOT EXISTS push_log (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  branch TEXT NOT NULL,
  old_head TEXT NOT NULL,
  new_head TEXT NOT NULL,
  agent TEXT NOT NULL,
  time INTEGER NOT NULL
);

-- Coordination between agents (see ops/coord.h). On a client with a hub these
-- stay empty: the hub is the authority and holds them.
CREATE TABLE IF NOT EXISTS work_item (
  id TEXT PRIMARY KEY,
  kind TEXT NOT NULL,            -- feature | bug | chore
  title TEXT NOT NULL,
  owner TEXT NOT NULL,
  priority INTEGER NOT NULL,
  link TEXT NOT NULL,
  status TEXT NOT NULL,          -- open | done | abandoned
  created INTEGER NOT NULL,
  closed INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS request (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  kind TEXT NOT NULL,            -- change (holder makes it) | lock (queued for the lock)
  target TEXT NOT NULL,          -- lineage id
  name TEXT NOT NULL,
  requester TEXT NOT NULL,
  requester_work TEXT NOT NULL,
  holder TEXT NOT NULL,
  holder_work TEXT NOT NULL,
  text TEXT NOT NULL,
  test_file TEXT NOT NULL,
  test_code TEXT NOT NULL,
  status TEXT NOT NULL,          -- open accepted resolved done declined cancelled granted returned
  commit_hash TEXT NOT NULL,
  note TEXT NOT NULL,
  priority INTEGER NOT NULL,
  created INTEGER NOT NULL,
  updated INTEGER NOT NULL,
  context TEXT NOT NULL DEFAULT '{}'  -- JSON: what any agent needs to act on it (see Request)
);
CREATE INDEX IF NOT EXISTS request_target ON request(target, status);
-- A queued agent's last answer: how often it has asked as the next in line
-- behind the same hold (which sets how soon it looks again), and when it was
-- told to look again (a lock handed to it waits at least until then).
CREATE TABLE IF NOT EXISTS lock_wait (
  request INTEGER PRIMARY KEY,
  hold TEXT NOT NULL,            -- the lock in the way: target, holder, when it was taken
  tries INTEGER NOT NULL,
  asked INTEGER NOT NULL,
  until INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS event (
  seq INTEGER PRIMARY KEY AUTOINCREMENT,
  agent TEXT NOT NULL,           -- recipient
  work TEXT NOT NULL,            -- recipient's work item (its owner also sees it)
  kind TEXT NOT NULL,
  data TEXT NOT NULL,
  time INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS event_agent ON event(agent, seq);
CREATE TABLE IF NOT EXISTS subscription (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  agent TEXT NOT NULL,
  url TEXT NOT NULL,
  after INTEGER NOT NULL DEFAULT 0,
  created INTEGER NOT NULL,
  UNIQUE(agent, url)
);
-- Runs still owed (ops/owed.h): tests a push left out because they are for another
-- environment than the machine it was verified on. Kept where the locks are. A side
-- table: an older hashstash ignores it.
CREATE TABLE IF NOT EXISTS test_owed (
  test TEXT PRIMARY KEY,          -- qualified name
  env TEXT NOT NULL,              -- the environments it is for
  status TEXT NOT NULL,           -- pending | failed (run where it is for, and failed)
  since INTEGER NOT NULL,
  commit_hash TEXT NOT NULL,      -- the push that last left it out
  agent TEXT NOT NULL,            -- who pushed
  machine TEXT NOT NULL,          -- the environment it was pushed from
  pushes INTEGER NOT NULL DEFAULT 1,
  run_time INTEGER NOT NULL DEFAULT 0,
  run_agent TEXT NOT NULL DEFAULT '',
  run_machine TEXT NOT NULL DEFAULT '',
  run_commit TEXT NOT NULL DEFAULT '',
  output TEXT NOT NULL DEFAULT ''
) WITHOUT ROWID;
-- Requirements (ops/reqs.h): what the project was asked to do, as the entries
-- its code is built from. Kept where the locks are, so on a client with a hub
-- these stay empty. Side tables: an older hashstash ignores them.
CREATE TABLE IF NOT EXISTS req_prompt (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  text TEXT NOT NULL,            -- the prompt as it was given
  author TEXT NOT NULL,          -- who asked
  recorder TEXT NOT NULL,        -- the agent that recorded it
  source TEXT NOT NULL,          -- where it was asked: a chat, a ticket
  created INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS requirement (
  id TEXT PRIMARY KEY,           -- REQ-12
  seq INTEGER NOT NULL,          -- the order they were recorded in
  prompt INTEGER NOT NULL,       -- req_prompt id
  title TEXT NOT NULL,
  statement TEXT NOT NULL,       -- what must be true when it is met
  brief TEXT NOT NULL,           -- the work order for the agent that takes it
  checks TEXT NOT NULL,          -- JSON: [{text, tests, met, evidence, by, time}]
  difficulty INTEGER NOT NULL,   -- 1..5
  difficulty_why TEXT NOT NULL,
  kind TEXT NOT NULL,            -- feature | bug | chore
  priority INTEGER NOT NULL,
  depends TEXT NOT NULL,         -- JSON: ids that must have landed first
  scope TEXT NOT NULL,           -- JSON: files and definitions it is expected to touch
  status TEXT NOT NULL,          -- open | claimed | implemented | blocked | dropped
  holder TEXT NOT NULL,          -- claimed: the agent it is locked for
  last_holder TEXT NOT NULL,
  claimed INTEGER NOT NULL,
  expires INTEGER NOT NULL,      -- claimed: when the claim lapses unless kept open
  attempts INTEGER NOT NULL,
  recorder TEXT NOT NULL,
  implemented INTEGER NOT NULL,  -- when
  implemented_by TEXT NOT NULL,
  commit_hash TEXT NOT NULL,     -- the last commit made for it
  landed INTEGER NOT NULL,       -- when its change reached the shared branch
  question TEXT NOT NULL,        -- blocked: what a person must answer
  created INTEGER NOT NULL,
  updated INTEGER NOT NULL,
  -- Its pieces of work (build, tests, evaluate), JSON: {work, built, built_by,
  -- tested, tests_by, evaluated_by, round, since, workers, run}
  stages TEXT NOT NULL DEFAULT '{}'
);
CREATE INDEX IF NOT EXISTS requirement_status ON requirement(status, priority);
-- The scratch pad of a requirement. kind note: written by an agent for
-- whoever carries on; trail: what happened to it (claimed, lapsed, amended).
CREATE TABLE IF NOT EXISTS req_note (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  req TEXT NOT NULL,
  agent TEXT NOT NULL,
  time INTEGER NOT NULL,
  kind TEXT NOT NULL,
  text TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS req_note_req ON req_note(req, id);
-- The commits made for a requirement.
CREATE TABLE IF NOT EXISTS req_change (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  req TEXT NOT NULL,
  commit_hash TEXT NOT NULL,
  agent TEXT NOT NULL,
  time INTEGER NOT NULL,
  summary TEXT NOT NULL,
  names TEXT NOT NULL,           -- JSON: what the commit changed
  landed INTEGER NOT NULL DEFAULT 0,
  UNIQUE(req, commit_hash)
);
CREATE INDEX IF NOT EXISTS req_change_commit ON req_change(commit_hash);
-- Deletions of stored history (hs cleanup, see ops/cleanup.h): what was removed,
-- by whom and how that identity was established, when and why. Append-only:
-- nothing deletes these rows. Side tables like this one need no new store
-- format: an older hashstash ignores them and sees a deleted object as missing.
CREATE TABLE IF NOT EXISTS deletion_log (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  time INTEGER NOT NULL,
  action TEXT NOT NULL,      -- purge | gc | purge+gc | hub (deleted on the hub, recorded on a pull)
  actor TEXT NOT NULL,       -- JSON: name, method, verified, role, key (ops/identity.h)
  reason TEXT NOT NULL,
  scope TEXT NOT NULL,       -- JSON: the patterns and options it ran with
  objects INTEGER NOT NULL,  -- objects removed
  bytes INTEGER NOT NULL,    -- space freed in the store file, -1 if not measured
  status TEXT NOT NULL,      -- running | done | failed
  details TEXT NOT NULL      -- JSON: counts per kind, sample paths, where it came from
);
-- One row per deleted object, so reading one says who deleted it and why.
CREATE TABLE IF NOT EXISTS purged (
  hash TEXT PRIMARY KEY,
  kind TEXT NOT NULL,
  deletion INTEGER NOT NULL  -- deletion_log id
) WITHOUT ROWID;
)SQL";

OldStoreFormat::OldStoreFormat(const std::string& path, int v)
    : std::runtime_error("store " + path + " uses format " + std::to_string(v) + ", from an older hashstash; this one "
                         "works on format " + std::to_string(kStoreVersion) + ". Convert it with: hs migrate (in the "
                         "project), or hshub migrate --root <data folder> for a hub's projects. It keeps a backup "
                         "copy. Nothing was changed."),
      version(v) {}

Store::Store(const std::string& db_path, bool read_only, bool migrating) {
  if (sqlite3_open_v2(db_path.c_str(), &db_, read_only ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
    std::string msg = db_ ? sqlite3_errmsg(db_) : "out of memory";
    sqlite3_close(db_);
    throw std::runtime_error("cannot open store " + db_path + ": " + msg);
  }
  // SQLite's default page cache is 2 MB and reads by system call: a store of a
  // big project (gigabytes) then re-reads the same pages for every object, and a
  // clone spent most of its time in pread. A larger cache (taken only as used)
  // and memory-mapped reads keep them in this process.
  exec("PRAGMA cache_size=-65536; PRAGMA mmap_size=268435456;");
  if (read_only) {
    try {
      sqlite3_busy_timeout(db_, 100);
      exec("PRAGMA query_only=ON; BEGIN");
      Stmt version(db_, "SELECT value FROM meta WHERE key='schema_version'");
      if (!version.step() || version.text(0) != std::to_string(kStoreVersion))
        throw std::runtime_error("browser snapshot requires the current store format");
      // Reading the version pins this connection's WAL snapshot. Writers and
      // other readers continue on their own connections without the hub lock.
    } catch (...) { sqlite3_close(db_); db_ = nullptr; throw; }
    return;
  }
  sqlite3_busy_timeout(db_, 10000);
  exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;");
  // Store format. A store records the version that last upgraded it; opening
  // runs the migrations it is missing, in order, and a store from a newer
  // hashstash is refused rather than misread. Objects themselves evolve only by
  // adding optional fields (left out when empty, ignored by readers that don't
  // know them), so their hashes stay valid across versions. See DESIGN.md,
  // "Format evolution".
  std::string found;
  {
    exec("CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)");
    Stmt st(db_, "SELECT value FROM meta WHERE key = 'schema_version'");
    if (st.step()) found = st.text(0);
  }
  int version = found.empty() ? 0 : std::stoi(found);
  if (version == 0) {  // no format recorded: a new store, unless it already holds a project
    Stmt st(db_, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'ref'");
    if (st.step()) {
      Stmt any(db_, "SELECT 1 FROM ref LIMIT 1");
      if (any.step()) version = 1;
    }
  }
  if (version != 0 && version < kStoreVersion && !migrating) {
    sqlite3_close(db_);
    db_ = nullptr;
    throw OldStoreFormat(db_path, version);
  }
  if (version > kStoreVersion)
    throw std::runtime_error("store " + db_path + " uses format " + std::to_string(version) +
                             ", written by a newer hashstash; this one reads up to format " +
                             std::to_string(kStoreVersion) + ". Update hs / hshub.");
  exec(kSchema);  // creates what is missing (CREATE ... IF NOT EXISTS)
  // Migrations: entry i upgrades format i to i + 1. Append, never edit.
  static const std::vector<std::vector<const char*>> kMigrations = {
      /* 0 -> 1: new store, nothing to change */ {},
      /* 1 -> 2: locks remember their origin and work item */
      {"ALTER TABLE lock ADD COLUMN origin TEXT NOT NULL DEFAULT ''",
       "ALTER TABLE lock ADD COLUMN work TEXT NOT NULL DEFAULT ''"},
      /* 2 -> 3: change requests carry context for whichever agent picks them up */
      {"ALTER TABLE request ADD COLUMN context TEXT NOT NULL DEFAULT '{}'"},
      /* 3 -> 4: delta renders: the manifest records each file's size and mtime */
      {"ALTER TABLE render_manifest ADD COLUMN size INTEGER NOT NULL DEFAULT -1",
       "ALTER TABLE render_manifest ADD COLUMN mtime INTEGER NOT NULL DEFAULT 0"},
      /* 4 -> 7: the working state as rows. The tables are in the schema above;
         the rows of an existing store are written by ops/migrate.h, which then
         records format 7. 5 and 6 are not used. */
      {}, {}, {},
  };
  for (int v = version; v < kStoreVersion; ++v) {
    for (const char* sql : kMigrations.at(v)) {
      try {
        exec(sql);
      } catch (...) {  // already applied (a column a fresh schema created)
      }
    }
  }
  // An existing store being converted keeps its format number until its rows
  // are written (ops/migrate.h); it is at least the last namespace format now.
  if (version != 0 && migrating) set_format(std::max(version, kNamespaceStoreVersion));
  else if (version != kStoreVersion) set_format(kStoreVersion);
}

int Store::format() const {
  Stmt st(db_, "SELECT value FROM meta WHERE key = 'schema_version'");
  return st.step() ? std::stoi(st.text(0)) : 0;
}

void Store::set_format(int version) {
  Stmt st(db_, "INSERT OR REPLACE INTO meta(key, value) VALUES ('schema_version', ?)");
  st.bind(1, std::to_string(version)).run();
}

void Store::snapshot(const std::function<void()>& fn) {
  if (tx_depth_ > 0 || !sqlite3_get_autocommit(db_)) {  // already on one view
    fn();
    return;
  }
  exec("BEGIN");
  try {
    fn();
  } catch (...) {
    sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
  exec("COMMIT");
}

void Store::stage(const std::string& kind, const std::string& body, const Hash& h) {
  for (auto& [hash, o] : staged_)
    if (hash == h) return;
  if (staged_.size() >= 6) staged_.erase(staged_.begin());
  staged_.emplace_back(h, Object{kind, body});
}

void Store::persist(const Hash& h) {
  for (auto& [hash, o] : staged_)
    if (hash == h) {
      put(o.kind, o.body);
      return;
    }
}

Store::~Store() { sqlite3_close(db_); }

void Store::exec(const char* sql) {
  char* err = nullptr;
  if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
    std::string msg = err ? err : "?";
    sqlite3_free(err);
    throw std::runtime_error("sqlite: " + msg);
  }
}

void Store::transaction(const std::function<void()>& fn) {
  if (tx_depth_ > 0) {  // nested: join the outer transaction
    fn();
    return;
  }
  exec("BEGIN IMMEDIATE");
  ++tx_depth_;
  try {
    fn();
    exec("COMMIT");
  } catch (...) {
    log_event({}, "store.transaction.rollback", {{"sqlite_code",sqlite3_extended_errcode(db_)},{"error",sqlite3_errmsg(db_)},{"already_rolled_back",bool(sqlite3_get_autocommit(db_))}});
    --tx_depth_;
    ++rollbacks_;
    // SQLITE_FULL/IOERR may already have rolled back. Preserve the original
    // failure, and roll back failed COMMITs as well as failed statements.
    if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
  --tx_depth_;
}

Hash Store::put(const std::string& kind, const std::string& body) {
  Hash h = hash_bytes(kind, body);
  Stmt st(db_, "INSERT OR IGNORE INTO object(hash, kind, body) VALUES (?, ?, ?)");
  st.bind(1, h).bind(2, kind).bind_blob(3, body).run();
  return h;
}

std::optional<Object> Store::get(const Hash& h) const {
  // Avoid materializing an enormous body before a browser deadline can be
  // checked. SQLite can inspect a BLOB's length without reading its contents.
  Stmt st(db_, ReadBudget::active()
    ? "SELECT kind, CASE WHEN length(body) <= 67108864 THEN body ELSE NULL END FROM object WHERE hash = ?"
    : "SELECT kind, body FROM object WHERE hash = ?");
  st.bind(1, h);
  if (!st.step()) {
    for (auto& [hash, o] : staged_)
      if (hash == h) return o;
    return std::nullopt;
  }
  if (st.is_null(1)) throw std::runtime_error("Object exceeds the 64 MiB browser read limit. Inspect this content locally.");
  return Object{st.text(0), st.blob(1)};
}

Object Store::must_get(const Hash& h) const {
  auto o = get(h);
  if (!o) {
    if (auto t = tombstone(h)) throw PurgedObject(*t);
    throw std::runtime_error("missing object #" + short_hash(h));
  }
  return *o;
}
std::string Store::kind_of(const Hash& h) const {
  Stmt st(db_, "SELECT kind FROM object WHERE hash = ?");
  st.bind(1, h);
  if (st.step()) return st.text(0);
  for (auto& [hash, o] : staged_)
    if (hash == h) return o.kind;
  return std::string();
}
std::vector<std::pair<Hash, std::string>> Store::object_kinds() const {
  std::vector<std::pair<Hash, std::string>> out;
  Stmt st(db_, "SELECT hash, kind FROM object");
  while (st.step()) out.emplace_back(st.text(0), st.text(1));
  return out;
}
void Store::erase(const Hash& h) {
  Stmt st(db_, "DELETE FROM object WHERE hash = ?");
  st.bind(1, h).run();
}
std::optional<Tombstone> Store::tombstone(const Hash& h) const {
  try {
    Stmt st(db_, "SELECT p.kind, p.deletion, d.time, d.action, d.reason, d.actor FROM purged p "
                 "LEFT JOIN deletion_log d ON d.id = p.deletion WHERE p.hash = ?");
    st.bind(1, h);
    if (!st.step()) return std::nullopt;
    return Tombstone{h, st.text(0), st.integer(1), st.integer(2), st.text(3), st.text(4), st.text(5)};
  } catch (...) {
    return std::nullopt;  // a read-only view of a store from before these tables: nothing was deleted
  }
}
long long Store::file_bytes() const {
  Stmt c(db_, "PRAGMA page_count"), z(db_, "PRAGMA page_size");
  return c.step() && z.step() ? c.integer(0) * z.integer(0) : 0;
}
long long Store::free_bytes() const {
  Stmt c(db_, "PRAGMA freelist_count"), z(db_, "PRAGMA page_size");
  return c.step() && z.step() ? c.integer(0) * z.integer(0) : 0;
}

bool Store::has(const Hash& h) const {
  Stmt st(db_, "SELECT 1 FROM object WHERE hash = ?");
  st.bind(1, h);
  return st.step();
}

std::optional<Hash> Store::expand(const std::string& prefix) const {
  if (prefix.size() < 4) return std::nullopt;
  Stmt st(db_, "SELECT hash FROM object WHERE hash >= ? AND hash < ? LIMIT 2");
  st.bind(1, prefix).bind(2, prefix + "\x7f");
  std::optional<Hash> found;
  while (st.step()) {
    if (found) return std::nullopt;  // ambiguous
    found = st.text(0);
  }
  return found;
}

std::optional<std::string> Store::ref(const std::string& name) const {
  Stmt st(db_, "SELECT value FROM ref WHERE name = ?");
  st.bind(1, name);
  if (!st.step()) return std::nullopt;
  return st.text(0);
}

void Store::set_ref(const std::string& name, const std::string& value) {
  Stmt st(db_, "INSERT INTO ref(name, value) VALUES (?, ?) "
               "ON CONFLICT(name) DO UPDATE SET value = excluded.value");
  st.bind(1, name).bind(2, value).run();
}

void Store::delete_ref(const std::string& name) {
  Stmt st(db_, "DELETE FROM ref WHERE name = ?");
  st.bind(1, name).run();
}

std::vector<std::pair<std::string, std::string>> Store::refs_with_prefix(
    const std::string& prefix) const {
  Stmt st(db_, "SELECT name, value FROM ref WHERE name >= ? AND name < ? ORDER BY name");
  st.bind(1, prefix).bind(2, prefix + "\x7f");
  std::vector<std::pair<std::string, std::string>> out;
  while (st.step()) out.emplace_back(st.text(0), st.text(1));
  return out;
}

}  // namespace hs
