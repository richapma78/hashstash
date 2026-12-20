#pragma once
// Storage interface for the hub. The hub's HTTP and MCP layers talk only to
// these interfaces, so the storage can be swapped without touching them.
//
// Each concern has the consistency it actually needs (the way large code hosts
// split storage):
//   objects       immutable, content-addressed: any key-value or blob store
//                 (local SQLite today; S3/Azure Blob sharded by hash prefix later)
//   refs          branch heads, updated only by compare-and-swap: needs a
//                 strongly consistent database (SQLite today; Postgres later)
//   coordination  locks (leases with expiry), work items, requests and the
//                 event feed (same database; see ops/coord.h)
//   verification  results keyed by namespace hash
//   jobs          queued background work (render, publish), so pushes return
//                 fast and many stateless hub servers can share the load
//   reviews       append-only records keyed by id, plus the push log
//   sessions      MCP and sign-in session state, so any hub server can serve any session
//   access        people who sign in, access keys (hashes only) and per-project
//                 settings (see hub/access.h)
//
// The full ops library (verify, render, publish, MCP tools, review pages) runs
// on a Workspace (hub/workspace.h) built from these interfaces, so no feature
// depends on which backend is used.
#include <nlohmann/json.hpp>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/store.h"
#include "ops/coord.h"

namespace hs {

class Repo;

struct HubJob {
  long long id = 0;
  std::string project, kind, arg;  // e.g. kind "publish", arg "main"
};

// What long reads need (a clone or pull fetching objects, the checks on a
// push): immutable objects, the branch heads naming them, and the records
// keyed by them. Nothing here changes anything.
class ObjectSource {
 public:
  virtual ~ObjectSource() = default;
  virtual bool has(const Hash& h) = 0;
  virtual std::optional<Object> get(const Hash& h) = 0;
  // The object's kind without its body ("" if absent). A backend that cannot
  // read one alone reads the object.
  virtual std::string kind_of(const Hash& h) {
    auto o = get(h);
    return o ? o->kind : std::string();
  }
  virtual std::map<std::string, Hash> branches() = 0;
  virtual std::string verification(const Hash& ns) = 0;
  virtual std::string verification_report(const Hash& ns) = 0;  // JSON, or "" if none
  virtual nlohmann::json reviews_after(long long seq) = 0;       // {reviews, last}
  // An object deleted on purpose (ops/cleanup.h): what it was and the deletion
  // that removed it, as ops/cleanup.h tombstone_json writes it; null if it was
  // never deleted. A backend without cleanup has none.
  virtual nlohmann::json tombstone(const Hash& h) { (void)h; return nullptr; }
  // The project's deletion records, newest first (ops/cleanup.h deletion_records).
  virtual nlohmann::json deletions(long long after, int limit) { (void)after; (void)limit; return nlohmann::json::array(); }
};

// Where an upload's objects go: a connection of its own, so storing a large
// batch holds up no other request of the project. Objects are immutable and
// named by their hash, so nothing else needs to agree with it.
class ObjectSink {
 public:
  virtual ~ObjectSink() = default;
  // Stores them all, or none. The caller has verified each hash.
  virtual void put_all(const std::vector<std::pair<Hash, Object>>& objects) = 0;
};

class ProjectStore : public ObjectSource {
 public:
  virtual std::string name() const = 0;

  // A read-only view on its own connection, pinned to one consistent snapshot,
  // for one request's long reads. It neither waits for the project's writers
  // nor holds them up, so a clone of a large project runs while agents keep
  // locking, committing and pushing. Use it from one thread; drop it when the
  // request is done. nullptr: this backend has none, and reads go through the
  // store itself under the project's lock.
  virtual std::unique_ptr<ObjectSource> reader() { return nullptr; }

  // Objects (has/get: see ObjectSource)
  virtual void put(const Hash& h, const Object& o) = 0;  // caller has verified h
  // A connection of its own for storing uploaded objects, used from one
  // thread and dropped when the request is done. nullptr: this backend has
  // none, and uploads go through put under the project's lock.
  virtual std::unique_ptr<ObjectSink> sink() { return nullptr; }

  // Refs (branches: see ObjectSource)
  // Sets branch to new_head only if it is currently old_head ("" = absent).
  virtual bool cas_branch(const std::string& branch, const Hash& old_head, const Hash& new_head) = 0;

  // Other refs (e.g. "work/<branch>": the hub workspace's uncommitted state),
  // also changed only by compare-and-swap ("" = absent).
  virtual std::string ref(const std::string& name) = 0;
  virtual bool cas_ref(const std::string& name, const std::string& old_value, const std::string& new_value) = 0;

  // Locks, work items, requests, events.
  virtual Coordination& coord() = 0;

  // The project's config.toml text (publish settings and so on).
  virtual std::string config_text() = 0;

  // Verification (reading it: see ObjectSource)
  virtual void set_verification(const Hash& ns, const std::string& status, const std::string& report) = 0;

  // Reviews (append-only, keyed by id; reading them: see ObjectSource) and the
  // log of accepted pushes
  virtual void put_review(const nlohmann::json& review) = 0;
  virtual void log_push(const std::string& branch, const Hash& old_head, const Hash& new_head,
                        const std::string& agent) = 0;
  virtual nlohmann::json pushes_after(long long id) = 0;  // {pushes: [{id, branch, old, new, agent, time}], last}

  // Optional fast path: a backend whose storage already is a hashstash project
  // returns it, and the hub's workspace uses it directly instead of a cache.
  // Returning nullptr is always correct.
  virtual Repo* native_repo() { return nullptr; }

  // Batch work: everything between begin/commit is atomic.
  virtual void begin() = 0;
  virtual void commit() = 0;
  virtual void rollback() = 0;
};

class HubBackend {
 public:
  virtual ~HubBackend() = default;
  virtual std::vector<std::string> projects() = 0;
  // nullptr if it doesn't exist and create is false.
  virtual std::shared_ptr<ProjectStore> project(const std::string& name, bool create) = 0;
  // Background jobs, shared by all hub servers using this backend.
  virtual void enqueue(const HubJob& j) = 0;
  virtual std::optional<HubJob> next_job() = 0;  // claims one
  virtual void finish_job(long long id, const std::string& result) = 0;
  // MCP sessions (null if unknown or expired).
  virtual void save_session(const std::string& id, const nlohmann::json& data, long long expires) = 0;
  virtual nlohmann::json load_session(const std::string& id) = 0;
  virtual void drop_session(const std::string& id) = 0;

  // Access records, as JSON documents keyed by name / key id (null if none).
  virtual void put_user(const nlohmann::json& user) = 0;  // {name, password, created}
  virtual nlohmann::json user(const std::string& name) = 0;
  virtual int user_count() = 0;
  virtual void put_key(const nlohmann::json& key) = 0;    // {id, project, ...}; see AccessKey
  virtual nlohmann::json key(const std::string& id) = 0;
  virtual nlohmann::json keys(const std::string& project) = 0;  // array
  virtual void set_setting(const std::string& name, const std::string& value) = 0;
  virtual std::string setting(const std::string& name) = 0;    // "" if unset
};

// SQLite backend: one hashstash project store per hosted project under root.
std::unique_ptr<HubBackend> make_sqlite_backend(const std::string& root);

}  // namespace hs
