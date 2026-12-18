#pragma once
// The hub's sync protocol, independent of transport and storage. The HTTP
// server (hshub) and in-process tests both call handle().
//
// Operations (request/response are JSON):
//   refs         -> {branches: {name: commit}, locks: [...]}
//   missing      {hashes}            -> {missing: [...]}           which objects the hub lacks
//   put_objects  {objects: [{h,k,b}]} -> {stored: n}              b = base64 body; hashes checked
//   get_objects  {hashes}            -> {objects: [{h,k,b}]}
//   reachable    {from, have}        -> {hashes: [...]}           closure of from, minus commits in have
//   push         {branch, old, new, agent, verification, locks} -> {head}
//   lock         {target, name, agent, work, minutes} / unlock {target, agent, force} / locks
//   whoami                           -> the presented access key: {role, work, scope, ...}
//   issue_key    {work, title, kind, priority, scope, hours, label} -> {key, text}   (orchestrator)
//   keys / revoke_key {id}                                                           (orchestrator)
//   coord        {method, ...}       -> coordination call (ops/coord.h): locks, work
//                                       items, requests, events (wait = long poll,
//                                       answered by the HTTP server), subscriptions
//   put_reviews  {reviews: [...]}    -> {stored: n}               reviews made on a client
//   reviews      {after: seq}        -> {reviews: [...], last}    reviews the client hasn't seen
//   verification {ns}                -> {status, report}          test results of a namespace
//                {ns: [...]}         -> {reports: [{ns, status, report}]}
#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "hub/access.h"
#include "hub/backend.h"
#include "hub/workspace.h"

namespace hs {

class Workspace;

struct HubOptions {
  bool verify_on_push = false;  // re-run verification on the hub before accepting
  // Where cached workspaces live, for backends that aren't hashstash projects
  // themselves ("" = <system temp>/hshub-cache). force_cache uses a cached
  // workspace even when the backend offers its own project (tests, and
  // checking that a hub works the way a scaled one would).
  std::string cache_dir;
  bool force_cache = false;
  // Runs a publish job somewhere other than this process and returns its
  // report (hshub serve starts a low-priority process for it, so a large
  // publish costs the hub no memory and the machine little attention).
  // Unset: publish jobs run in this process.
  std::function<std::string(const std::string& project, const std::string& branch)> publish_runner;
};

class HubService {
 public:
  HubService(HubBackend& backend, HubOptions opt = {});
  ~HubService();
  // key: the access key the caller presented ("" = none). On a project that
  // requires keys, operations that change anything need one; a worker key
  // acts as its work item, inside its scope (see hub/access.h).
  nlohmann::json handle(const std::string& project, const std::string& op, const nlohmann::json& req,
                        const std::string& key = "");
  // Runs queued background jobs (publish) until none are left. Returns how many ran.
  int run_jobs();
  // Scheduled publishing: queues a publish for every project whose [publish]
  // nightly time has come since its last scheduled run. now and started (when
  // this hub came up) are seconds since the epoch. A run that is late (the
  // hub was off at its time) waits until the hub has been up for ten minutes,
  // so it does not land on the machine while it is starting. Returns how many
  // were queued.
  int schedule_publishes(long long now, long long started);
  // Posts new events to webhook subscribers. Returns how many posts were made.
  int deliver_webhooks();
  HubBackend& backend() { return backend_; }
  Access& access() { return access_; }  // safe from any thread: each call is one backend query

  // Each project has its own locks, so work on one project never waits for
  // another project's:
  //   state    the project's store connection and its workspace. Held only
  //            for short steps: one sync or coordination call, one MCP tool.
  //   publish  the files a publish or render writes (the git working copy).
  //            Held through a whole publish, which runs on a connection of
  //            its own (Workspace::connect), so the project's other requests
  //            carry on meanwhile.
  // Take publish before state, never the other way round. Reads of objects
  // (clone, pull, the checks on a push) take neither: they run on the
  // backend's read-only view (ProjectStore::reader). handle() and the job
  // runners take what they need themselves.
  std::unique_lock<std::timed_mutex> lock_state(const std::string& project);
  // Waits at most `wait`; the result does not own the lock if it was busy all that time.
  std::unique_lock<std::timed_mutex> lock_state(const std::string& project, std::chrono::milliseconds wait);
  std::unique_lock<std::timed_mutex> lock_publish(const std::string& project);
  // The project's workspace, brought up to date (nullptr if no such project).
  // Hold the project's state lock while using it.
  Workspace* workspace(const std::string& project);
  // A connection of its own to the project for one tool call, acting as
  // agent: calls for one project then run side by side instead of one after
  // the other under its state lock (as several hs mcp processes do on one
  // local store). Connections are kept for the next call, so what one has
  // read of the working state serves again while the state is unchanged.
  // nullopt for a cached workspace. Give it back with release when the call
  // is done; drop it instead if the call threw.
  std::optional<WorkspaceConnection> connect(const std::string& project, Workspace& ws, const std::string& agent);
  void release(const std::string& project, WorkspaceConnection&& c);
  // Lets go of what projects nobody has used for a while hold in memory: idle
  // connections and the working state read for them. Returns how many projects
  // were trimmed. The hub's memory follows what is in use, not what ever was.
  int trim_idle(long long now, long long idle_seconds = 120);

 private:
  struct ProjectLocks {
    std::timed_mutex state, publish;
    std::mutex pool;                         // guards idle
    std::vector<WorkspaceConnection> idle;   // connections waiting for the next call
    std::string idle_config;                 // the settings they were opened with
    // The working state as a connection last read it: one copy for the
    // project, handed to whichever connection serves the next call.
    std::shared_ptr<const Namespace> snapshot;
    long long last_use = 0;
  };
  ProjectLocks& locks(const std::string& project);
  std::string run_job(const HubJob& job);
  nlohmann::json push(const std::string& project, ProjectStore& p, const nlohmann::json& req, const Principal& who);
  nlohmann::json handle_op(const std::string& project, const std::string& op, const nlohmann::json& req,
                           const Principal& who);
  HubBackend& backend_;
  Access access_;
  HubOptions opt_;
  std::mutex maps_mu_;  // guards the two maps below (not what they hold)
  std::map<std::string, std::unique_ptr<ProjectLocks>> locks_;
  std::map<std::string, std::unique_ptr<Workspace>> workspaces_;
};

}  // namespace hs
