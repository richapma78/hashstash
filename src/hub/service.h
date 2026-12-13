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
#include <map>
#include <memory>
#include <mutex>

#include "hub/access.h"
#include "hub/backend.h"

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

 private:
  struct ProjectLocks {
    std::timed_mutex state, publish;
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
