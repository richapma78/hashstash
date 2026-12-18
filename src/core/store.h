#pragma once
// The project store: one SQLite database (.hs/store.db) holding immutable
// objects keyed by hash, mutable refs (branches, HEAD, working namespace),
// locks, and the derived index tables.
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/hash.h"

struct sqlite3;
struct sqlite3_stmt;

namespace hs {

struct Object {
  std::string kind;
  std::string body;
};

// An object that was deliberately deleted (hs cleanup) and the deletion that
// removed it. A missing object with a tombstone was removed on purpose, by
// someone on record; one without is lost.
struct Tombstone {
  Hash hash;
  std::string kind;
  long long deletion = 0;  // deletion_log id
  long long time = 0;
  std::string action, reason;
  std::string actor;       // JSON (ops/identity.h Actor)
  std::string describe() const;  // "deleted by X on <time> (deletion #n: reason)"
};

// Reading an object that was deleted on purpose.
struct PurgedObject : std::runtime_error {
  Tombstone tomb;
  explicit PurgedObject(const Tombstone& t);
};

// Small RAII wrapper around a prepared statement.
class Stmt {
 public:
  Stmt(sqlite3* db, const char* sql);
  ~Stmt();
  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;
  Stmt& bind(int i, const std::string& v);
  Stmt& bind_blob(int i, const std::string& v);
  Stmt& bind(int i, long long v);
  Stmt& bind_null(int i);
  bool step();  // true while rows remain
  void run();   // step to completion
  void reset();
  std::string text(int col) const;
  std::string blob(int col) const;
  long long integer(int col) const;
  bool is_null(int col) const;

 private:
  sqlite3* db_;
  sqlite3_stmt* st_ = nullptr;
};

// The store format this build reads and writes (see Store::Store). Format 7
// keeps the working state as rows (docs/WORKING-STATE.md); a store in an older
// format is converted by hs migrate, never by being opened. 5 and 6 are not
// used: an unpublished build once marked stores with them.
constexpr int kStoreVersion = 7;
// The last format whose working state was one namespace per branch.
constexpr int kNamespaceStoreVersion = 4;

// A store in an older format, opened by a build that does not convert it.
struct OldStoreFormat : std::runtime_error {
  int version;
  OldStoreFormat(const std::string& path, int v);
};

class Store {
 public:
  // Opens the database file, creating it if needed. A store in an older
  // format throws OldStoreFormat unless migrating is set: then it is opened as
  // it is, with the tables of this format added, for ops/migrate.h to convert.
  explicit Store(const std::string& db_path, bool read_only = false, bool migrating = false);
  // The format recorded in the store (0: none yet).
  int format() const;
  void set_format(int version);
  ~Store();
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  Hash put(const std::string& kind, const std::string& body);
  std::optional<Object> get(const Hash& h) const;
  // Throws PurgedObject for an object deleted on purpose, else "missing object".
  Object must_get(const Hash& h) const;
  bool has(const Hash& h) const;
  // The object's kind without reading its body ("" if absent): cheap even for
  // a large file.
  std::string kind_of(const Hash& h) const;
  // Every stored object: hash -> kind. Reads no bodies.
  std::vector<std::pair<Hash, std::string>> object_kinds() const;
  // Removes an object. Only cleanup (ops/cleanup.h) calls this, after recording
  // the deletion and the tombstone.
  void erase(const Hash& h);
  // Deleted on purpose? (nullopt: never deleted, or present again since)
  std::optional<Tombstone> tombstone(const Hash& h) const;
  // The database file: its size and the part of it that is free pages.
  long long file_bytes() const;
  long long free_bytes() const;
  // Expands a unique prefix of at least 4 characters to a full hash.
  std::optional<Hash> expand(const std::string& prefix) const;

  std::optional<std::string> ref(const std::string& name) const;
  void set_ref(const std::string& name, const std::string& value);
  void delete_ref(const std::string& name);
  std::vector<std::pair<std::string, std::string>> refs_with_prefix(
      const std::string& prefix) const;

  void exec(const char* sql);
  sqlite3* db() const { return db_; }

  // Runs fn inside a transaction; rolls back if fn throws.
  void transaction(const std::function<void()>& fn);
  // Runs fn on one consistent view of the store (a read transaction), so
  // several reads see the same state while other processes write. Inside a
  // transaction it just runs fn.
  void snapshot(const std::function<void()>& fn);
  bool in_transaction() const { return tx_depth_ > 0; }
  // How many transactions of this connection were rolled back: what was read
  // inside one of them is not in the store.
  long long rollbacks() const { return rollbacks_; }

  // An object kept in memory for this process only: get, must_get and kind_of
  // find it, has does not (has means stored). The working namespace is staged
  // this way, so code that loads a namespace by hash works on it without a
  // copy of the whole project being written for every read. persist writes a
  // staged object to the store (a commit does, for the namespace it records).
  void stage(const std::string& kind, const std::string& body, const Hash& h);
  void persist(const Hash& h);

 private:
  sqlite3* db_ = nullptr;
  int tx_depth_ = 0;
  long long rollbacks_ = 0;
  std::vector<std::pair<Hash, Object>> staged_;  // newest last, a few at most
};

}  // namespace hs
