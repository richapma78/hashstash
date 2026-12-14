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

// The store format this build reads and writes (see Store::Store).
constexpr int kStoreVersion = 4;

class Store {
 public:
  // Opens (and creates/migrates if needed) the database file.
  explicit Store(const std::string& db_path, bool read_only = false);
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

 private:
  sqlite3* db_ = nullptr;
  int tx_depth_ = 0;
};

}  // namespace hs
