#include "hub/service.h"

#include <ctime>
#include <deque>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_set>

#include <httplib.h>

#include "core/model.h"
#include "core/util.h"
#include "hub/workspace.h"
#include "ops/publish.h"
#include "ops/repo.h"
#include "ops/owed.h"
#include "ops/reqs.h"
#include "ops/tests.h"
#include "ops/verify.h"

namespace hs {

using json = nlohmann::json;

namespace {

Object must(ObjectSource& p, const Hash& h) {
  auto o = p.get(h);
  if (!o) throw std::runtime_error("hub is missing object #" + short_hash(h));
  return *o;
}

// Every object reachable from root that the hub lacks. Stops descending at
// commits in stop (history the hub already holds completely). An object the
// hub deleted on purpose (ops/cleanup.h) is not missing: it is gone, on record.
std::vector<Hash> missing_closure(ObjectSource& p, const Hash& root, const std::unordered_set<Hash>& stop) {
  std::vector<Hash> missing;
  std::unordered_set<Hash> seen;
  std::deque<Hash> q{root};
  while (!q.empty()) {
    Hash h = q.front();
    q.pop_front();
    if (!seen.insert(h).second || stop.count(h)) continue;
    auto o = p.get(h);
    if (!o) {
      if (p.tombstone(h).is_null()) missing.push_back(h);
      continue;
    }
    for (auto& r : object_refs(*o)) q.push_back(r);
  }
  return missing;
}

std::unordered_set<Hash> ancestors(ObjectSource& p, const Hash& head) {
  std::unordered_set<Hash> out;
  std::deque<Hash> q;
  if (!head.empty()) q.push_back(head);
  while (!q.empty()) {
    Hash h = q.front();
    q.pop_front();
    if (!out.insert(h).second) continue;
    auto o = p.get(h);
    if (!o || o->kind != "commit") continue;
    json c = json::parse(o->body);
    for (auto& parent : c.at("parents")) q.push_back(parent);
  }
  return out;
}

// lineage -> definition hash for a namespace (same naming rules as flatten()).
std::map<std::string, Hash> lineage_hashes(ObjectSource& p, const Hash& ns_hash) {
  std::map<std::string, Hash> out;
  if (ns_hash.empty()) return out;
  json ns = json::parse(must(p, ns_hash).body);
  auto lineage = ns.at("lineage");
  std::function<void(const json&, const std::string&, const std::string&)> walk =
      [&](const json& parts, const std::string& file, const std::string& prefix) {
        std::map<std::string, int> seen;
        for (auto& part : parts) {
          if (part.at(0) == "f") {
            Hash h = part.at(1);
            json f = json::parse(must(p,h).body);
            out[f.at("id").get<std::string>()] = h;
            continue;
          }
          if (part.at(0) != "d") continue;
          Hash h = part.at(1);
          json d = json::parse(must(p, h).body);
          std::string name = member_name(d.at("name"), ++seen[d.at("name").get<std::string>()]);
          std::string path = prefix.empty() ? name : prefix + "." + name;
          std::string q = file + ":" + path;
          if (lineage.contains(q)) out[lineage[q].get<std::string>()] = h;
          walk(d.at("parts"), file, path);
        }
      };
  for (auto& [file, e] : ns.at("files").items()) {
    if (e.at(0) != "file") { out["file:"+file] = e.at(1).get<std::string>(); continue; }
    walk(json::parse(must(p, e.at(1).get<std::string>()).body).at("parts"), file, "");
  }
  return out;
}

json lock_json(const LockRec& l) { return l.to_json(); }

std::map<std::string, std::string> lineage_names(ObjectSource& p,const Hash& ns_hash) {
  std::map<std::string,std::string> out;
  if(ns_hash.empty())return out;
  json ns=json::parse(must(p,ns_hash).body);
  for(auto& [q,id]:ns.at("lineage").items())out[id.get<std::string>()]=q;
  std::function<void(const json&,const std::string&,const std::string&)> walk=
    [&](const json& parts,const std::string& file,const std::string& prefix) {
      std::map<std::string,int> seen;
      for(auto& part:parts) {
        if(part.at(0)=="f") {
          auto f=json::parse(must(p,part.at(1)).body);
          out[f.at("id").get<std::string>()]=prefix.empty()?file:file+":"+prefix;
        } else if(part.at(0)=="d") {
          auto d=json::parse(must(p,part.at(1)).body);
          std::string member=member_name(d.at("name"),++seen[d.at("name").get<std::string>()]);
          walk(d.at("parts"),file,prefix.empty()?member:prefix+"."+member);
        }
      }
    };
  for(auto& [file,e]:ns.at("files").items()) {
    if(e.at(0)=="file")walk(json::parse(must(p,e.at(1)).body).at("parts"),file,"");
    else out["file:"+file]=file;
  }
  return out;
}

// Operations that change something, and coordination calls that do.
const std::set<std::string> kWriteOps = {"push", "put_objects", "put_reviews", "lock", "unlock"};
const std::set<std::string> kWriteCoord = {"acquire", "release", "sync_locks", "renew", "put_work",
                                           "add_request", "wait_for_lock", "update_request", "subscribe",
                                           "unsubscribe"};

void need_scope(const Principal& who, const std::string& name) {
  if (who.is_worker() && !Access::in_scope(who.scope, name))
    throw std::runtime_error(name + " is outside your key's scope (" + who.scope + "): ask your orchestrator");
}

// A worker key acts as its work item: whatever identity the request names is
// replaced by it, so one agent can't act as another.
json bind_identity(const std::string& op, json req, const Principal& who) {
  const std::string& w = who.work;
  if (op == "lock") {
    need_scope(who, req.value("name", ""));
    req["agent"] = w, req["work"] = w;
  } else if (op == "unlock") {
    req["agent"] = w, req["force"] = false;
  } else if (op == "push") {
    req["agent"] = w;
    if (req.contains("locks"))
      for (auto& l : req["locks"]) l["work"] = w;
  } else if (op == "coord") {
    std::string m = req.value("method", "");
    if (m == "acquire") {
      need_scope(who, req["lock"].value("name", ""));
      req["lock"]["holder"] = w, req["lock"]["work"] = w;
    } else if (m == "release") {
      req["holder"] = w, req["force"] = false;
    } else if (m == "sync_locks" || m == "renew") {
      req["holder"] = w;
    } else if (m == "put_work") {
      if (req["work"].value("id", "") != w) throw std::runtime_error("your key is for work item " + w + " only");
      req["work"]["owner"] = w;
    } else if (m == "add_request" || m == "wait_for_lock") {
      req["request"]["requester"] = w, req["request"]["requester_work"] = w;
    } else if (m == "update_request") {
      req["actor"] = w;
    } else if (m == "subscribe" || m == "unsubscribe" || m == "events") {
      req["agent"] = w;
    } else if (m == "owed") {
      req["agent"] = w;  // what it ran, it ran
    } else if (m == "req") {
      // Requirements (ops/reqs.h): a worker key is for one piece of work, so
      // the requirement it claims, keeps open and finishes is that one. It may
      // read them all, put a note on any pad and record new ones it found.
      std::string op = req.value("op", ""), id = req.value("id", "");
      // Every agent given that work acts under its name, so the key is what
      // tells the one that evaluates from the ones that built and tested.
      req["agent"] = w, req["force"] = false, req["key"] = who.key_id;
      static const std::set<std::string> own = {"claim", "keep", "tests", "ran", "check", "change", "done",
                                                "implemented", "reject", "release", "block"};
      if (own.count(op)) {
        if (!id.empty() && id != w) throw std::runtime_error("your key is for " + w + " only, not " + id);
        req["id"] = w;
      } else if (op == "unblock" || op == "drop" || op == "reopen" || op == "amend") {
        if (id != w) throw std::runtime_error("your key is for " + w + " only: an orchestrator changes other requirements");
      }
    }
  }
  return req;
}

std::string commit_ns(ObjectSource& p, const Hash& c) {
  if (c.empty()) return "";
  return json::parse(must(p, c).body).at("ns");
}

// Operations that only read objects and the records keyed by them: what a
// clone or pull asks for, batch after batch. They run on a read-only view of
// the project, without its lock (see HubService::handle_op).
const std::set<std::string> kObjectReads = {"missing", "get_objects", "reachable", "verification", "reviews",
                                            "deletions"};

json object_read(ObjectSource& p, const std::string& op, const json& req) {
  if (op == "missing") {
    // A client that still has an object deleted here uploads it again (the
    // states it pushes must be whole); purged says which were deleted on purpose.
    json out = json::array(), purged = json::array();
    for (auto& h : req.at("hashes"))
      if (!p.has(h)) {
        out.push_back(h);
        if (!p.tombstone(h).is_null()) purged.push_back(h);
      }
    json res = {{"missing", out}};
    if (!purged.empty()) res["purged"] = purged;
    return res;
  }
  if (op == "get_objects") {
    json out = json::array();
    for (auto& h : req.at("hashes")) {
      auto o = p.get(h);
      if (o) out.push_back({{"h", h}, {"k", o->kind}, {"b", base64_encode(o->body)}});
    }
    return {{"objects", out}};
  }
  if (op == "reachable") {
    std::unordered_set<Hash> have;
    for (auto& h : req.value("have", json::array())) have.insert(h);
    std::vector<Hash> out;
    json purged = json::array();  // deleted here on purpose: the client records who deleted them, and why
    std::unordered_set<Hash> seen;
    std::deque<Hash> q{req.at("from").get<std::string>()};
    while (!q.empty()) {
      Hash h = q.front();
      q.pop_front();
      if (!seen.insert(h).second || have.count(h)) continue;
      // The kind alone first: the bodies of blobs (most of a project's bytes)
      // name nothing, so the walk does not read them; get_objects reads them once.
      std::string kind = p.kind_of(h);
      if (kind.empty()) {
        json t = p.tombstone(h);
        if (!t.is_null()) purged.push_back(t);
        continue;
      }
      out.push_back(h);
      if (!kind_has_refs(kind)) continue;
      auto o = p.get(h);
      if (o)
        for (auto& r : object_refs(*o)) q.push_back(r);
    }
    json res = {{"hashes", out}};
    if (!purged.empty()) res["purged"] = purged;
    return res;
  }
  if (op == "deletions") {
    json q = req.is_object() ? req : json::object();
    return {{"deletions", p.deletions(q.value("after", 0LL), q.value("limit", 50))}};
  }
  if (op == "reviews") return p.reviews_after(req.value("after", 0LL));
  if (op == "verification") {
    auto one = [&](const Hash& ns) {
      std::string rep = p.verification_report(ns);
      json out = {{"ns", ns}, {"status", p.verification(ns)}};
      try {
        out["report"] = rep.empty() ? json::object() : json::parse(rep);
      } catch (...) {
        out["report"] = json::object();
      }
      return out;
    };
    if (req.at("ns").is_string()) return one(req["ns"]);
    json all = json::array();
    for (auto& ns : req["ns"]) all.push_back(one(ns));
    return {{"reports", all}};
  }
  throw std::runtime_error("unknown operation " + op);
}

}  // namespace

HubService::HubService(HubBackend& backend, HubOptions opt) : backend_(backend), access_(backend), opt_(std::move(opt)) {
  if (opt_.cache_dir.empty()) opt_.cache_dir = to_generic(fs::temp_directory_path() / "hshub-cache");
}
HubService::~HubService() = default;

HubService::ProjectLocks& HubService::locks(const std::string& project) {
  std::lock_guard<std::mutex> g(maps_mu_);
  auto& l = locks_[project];
  if (!l) l = std::make_unique<ProjectLocks>();
  return *l;
}
std::unique_lock<std::timed_mutex> HubService::lock_state(const std::string& project) {
  return std::unique_lock<std::timed_mutex>(locks(project).state);
}
std::unique_lock<std::timed_mutex> HubService::lock_state(const std::string& project, std::chrono::milliseconds wait) {
  return std::unique_lock<std::timed_mutex>(locks(project).state, wait);
}
std::unique_lock<std::timed_mutex> HubService::lock_publish(const std::string& project) {
  return std::unique_lock<std::timed_mutex>(locks(project).publish);
}

std::optional<WorkspaceConnection> HubService::connect(const std::string& project, Workspace& ws, const std::string& agent) {
  if (ws.cached()) return std::nullopt;
  ProjectLocks& l = locks(project);
  // The settings a connection reads when it is opened: one opened under other
  // settings is not used again.
  std::string config;
  {
    std::error_code ec;
    fs::path p = ws.repo().hs_dir() / "config.toml";
    auto t = fs::last_write_time(p, ec);
    config = ec ? "" : std::to_string((long long)t.time_since_epoch().count()) + "/" + std::to_string((unsigned long long)fs::file_size(p, ec));
  }
  {
    std::lock_guard<std::mutex> g(l.pool);
    if (l.idle_config != config) {
      l.idle.clear();
      l.idle_config = config;
    }
    l.last_use = now_seconds();
    if (!l.idle.empty()) {
      WorkspaceConnection c = std::move(l.idle.back());
      l.idle.pop_back();
      c.repo->set_agent(agent);
      c.repo->adopt_work(l.snapshot);
      return c;
    }
  }
  auto c = ws.connect(agent);
  if (c) {
    std::lock_guard<std::mutex> g(l.pool);
    c->repo->adopt_work(l.snapshot);
  }
  return c;
}

void HubService::release(const std::string& project, WorkspaceConnection&& c) {
  c.repo->set_agent("hub");
  c.repo->set_actor(std::nullopt);
  c.repo->set_authority(nullptr);
  ProjectLocks& l = locks(project);
  std::lock_guard<std::mutex> g(l.pool);
  // The state it read (or saved) serves the project's next call; the
  // connection itself keeps nothing while it waits.
  if (auto seen = c.repo->work_cached(); seen && (!l.snapshot || seen->gen >= l.snapshot->gen)) l.snapshot = seen;
  c.repo->adopt_work(nullptr);
  l.last_use = now_seconds();
  if (l.idle.size() < 4) l.idle.push_back(std::move(c));
}

int HubService::trim_idle(long long now, long long idle_seconds) {
  std::vector<std::pair<std::string, ProjectLocks*>> all;
  {
    std::lock_guard<std::mutex> g(maps_mu_);
    for (auto& [name, l] : locks_) all.emplace_back(name, l.get());
  }
  int trimmed = 0;
  for (auto& [name, l] : all) {
    {
      std::lock_guard<std::mutex> g(l->pool);
      if (now - l->last_use < idle_seconds) continue;
      if (l->idle.empty() && !l->snapshot) continue;
      l->idle.clear();
      l->snapshot.reset();
    }
    // The workspace's own connection, if nobody is using it right now.
    std::unique_lock<std::timed_mutex> held(l->state, std::try_to_lock);
    if (held.owns_lock()) {
      std::lock_guard<std::mutex> g(maps_mu_);
      auto it = workspaces_.find(name);
      if (it != workspaces_.end()) it->second->repo().adopt_work(nullptr);
    }
    ++trimmed;
  }
  return trimmed;
}

Workspace* HubService::workspace(const std::string& project) {
  Workspace* ws = nullptr;
  {
    std::lock_guard<std::mutex> g(maps_mu_);
    auto it = workspaces_.find(project);
    if (it != workspaces_.end()) ws = it->second.get();
  }
  if (!ws) {
    auto p = backend_.project(project, false);
    if (!p) return nullptr;
    auto made = std::make_unique<Workspace>(p, from_utf8(opt_.cache_dir), opt_.force_cache);
    std::lock_guard<std::mutex> g(maps_mu_);
    ws = workspaces_.emplace(project, std::move(made)).first->second.get();
  }
  ws->refresh();
  return ws;
}

json HubService::push(const std::string& project, ProjectStore& p, const json& req, const Principal& who) {
  std::string branch = req.value("branch", "main");
  Hash old_head = req.value("old", ""), new_head = req.at("new");
  std::string agent = req.value("agent", "someone");

  // The checks below walk the pushed history: they read only objects, so on
  // a read-only view they hold no lock, and a large push is checked while the
  // project's other requests carry on. (Without a view they read the store
  // itself, under the lock.) Nothing they find can be invalidated before the
  // push lands: the branch moves only by compare-and-swap from old_head.
  std::unique_ptr<ObjectSource> view = p.reader();
  std::unique_lock<std::timed_mutex> held;
  if (!view) held = lock_state(project);
  ObjectSource& r = view ? *view : static_cast<ObjectSource&>(p);

  auto o = r.get(new_head);
  if (!o || o->kind != "commit") throw std::runtime_error("push: commit #" + short_hash(new_head) + " not uploaded");
  auto known = ancestors(r, old_head);
  auto missing = missing_closure(r, new_head, known);
  if (!missing.empty())
    throw std::runtime_error("push: " + std::to_string(missing.size()) + " objects missing, e.g. #" +
                             short_hash(missing[0]));
  auto pushed = ancestors(r, new_head);
  if (!old_head.empty() && !pushed.count(old_head))
    throw std::runtime_error("push: not a fast-forward of " + branch + "; pull and merge first");

  // Locks: the pushing agent's locks replace its previous set on the hub; a
  // change to a definition someone else holds is refused.
  Hash old_ns = commit_ns(r, old_head), new_ns = commit_ns(r, new_head);
  auto before = lineage_hashes(r, old_ns), after = lineage_hashes(r, new_ns);
  std::set<std::string> changed;
  for (auto& [id, h] : after)
    if (!before.count(id) || before[id] != h) changed.insert(id);
  for (auto& [id, h] : before)
    if (!after.count(id)) changed.insert(id);
  if (who.is_worker() && !who.scope.empty()) {
    auto names = lineage_names(r, new_ns), old_names = lineage_names(r, old_ns);
    for (auto& id : changed) {
      std::string n = names.count(id) ? names[id] : old_names[id];
      if (!Access::in_scope(who.scope, n))
        throw std::runtime_error("push: " + n + " is outside your key's scope (" + who.scope + ")");
    }
  }
  // Requests resolved by the commits this push brings are done once it lands.
  std::vector<std::string> landed;
  for (auto& c : pushed)
    if (!known.count(c)) landed.push_back(c);

  // From here the push changes the project: under its lock, briefly.
  view.reset();
  if (!held.owns_lock()) held = lock_state(project);
  for (auto& l : p.coord().locks())
    if (changed.count(l.target) && l.holder != agent)
      throw std::runtime_error("push: " + l.name + " is locked on the hub by " + l.holder +
                               (l.work.empty() ? "" : " for " + l.work));

  // Verification gate.
  std::string status = req.value("/verification/status"_json_pointer, std::string());
  if (status != "passed") throw std::runtime_error("push: commit is not verified (run hs verify, then push)");
  std::string report = req.contains("verification") && req["verification"].contains("report")
                           ? req["verification"]["report"].dump()
                           : "{}";
  if (opt_.verify_on_push) {
    Workspace* ws = workspace(p.name());
    ws->fetch(new_head);
    Repo& r = ws->repo();
    // The pushed state as it is, whoever wrote it. The hub's own working
    // state is not touched for the run.
    json v = verify(r, false, {}, true, new_ns);
    if (v["status"] != "passed") throw std::runtime_error("push: hub verification failed: " + v["failures"].dump());
    report = v.dump();
  }
  // Where the project builds only from requirements, every commit a push
  // brings is a recorded change of one (ops/reqs.h).
  try {
    p.coord().requirements({{"op", "push_check"}, {"commits", landed}});
  } catch (std::exception& e) {
    if (std::string(e.what()).find("unknown coordination call") == std::string::npos) throw;  // a home that keeps none
  }
  // The report carries the test results; workspaces read them from here.
  p.set_verification(new_ns, "passed", report);

  if (!p.cas_branch(branch, old_head, new_head))
    throw std::runtime_error("push: " + branch + " moved on the hub; pull and retry");
  p.log_push(branch, old_head, new_head, agent);
  int done = p.coord().land(landed, new_head);
  // The tests this push could not perform where it was verified are owed a run where they are
  // for; the ones it did perform there are run (ops/owed.h).
  json owed;
  try {
    owed = p.coord().owed({{"op", "pushed"}, {"report", json::parse(report, nullptr, false)}, {"commit", new_head}, {"agent", agent}});
  } catch (std::exception&) {
    // The push stands: the list is a record of it, not a condition.
  }

  // This agent's locks become the set it sent (released ones go to whoever queued).
  std::vector<LockRec> keep;
  for (auto& l : req.value("locks", json::array()))
    keep.push_back({l.at("target"), l.value("name", ""), agent, l.value("work", ""), 0, l.value("expires", 0LL)});
  p.coord().sync_locks(agent, keep);

  // Keep the hub's working state, index and graph at the branch head.
  Workspace* ws = workspace(p.name());
  if (ws && ws->repo().branch() == branch && publish_on_push(ws->repo()))
    backend_.enqueue({0, p.name(), "publish", branch});
  json answer = {{"head", new_head}, {"branch", branch}, {"requests_done", done}};
  if (owed.is_object()) answer["owed"] = owed;
  return answer;
}

json HubService::handle(const std::string& project, const std::string& op, const json& req_in,
                        const std::string& key) {
  if (op == "create") return handle_op(project, op, req_in, {});
  Principal who = access_.authenticate(project, key);
  bool writes = kWriteOps.count(op) || (op == "coord" && kWriteCoord.count(req_in.value("method", ""))) ||
                (op == "coord" && req_in.value("method", "") == "req" && requirement_call_writes(req_in)) ||
                (op == "coord" && req_in.value("method", "") == "owed" && owed_call_writes(req_in));
  if (writes && who.role.empty() && access_.required(project))
    throw std::runtime_error("project " + project + " needs an access key to change anything: ask your orchestrator "
                             "for one and set HS_WORK_KEY");
  if (op == "whoami") return who.to_json();
  if (op == "issue_key" || op == "keys" || op == "revoke_key") {
    if (!who.is_orchestrator()) throw std::runtime_error(op + " needs an orchestrator key (HS_ORCH_KEY)");
    if (op == "keys") {
      json out = json::array();
      for (auto& k : access_.keys(project)) out.push_back(k.to_json());
      return {{"keys", out}};
    }
    if (op == "revoke_key") {
      access_.revoke(project, req_in.at("id"), "", &who);
      return {{"revoked", req_in.at("id")}};
    }
    auto p = backend_.project(project, false);
    if (!p) throw std::runtime_error("no project '" + project + "' on this hub");
    WorkItem w;
    w.id = req_in.at("work");
    w.owner = w.id;
    w.title = req_in.value("title", "");
    w.kind = req_in.value("kind", "");
    w.link = req_in.value("link", "");
    w.priority = req_in.value("priority", -1);
    {
      auto held = lock_state(project);
      if (!p->coord().work(w.id) && w.title.empty()) {
        // A key for a requirement: the work item is that requirement.
        try {
          json r = p->coord().requirements({{"op", "get"}, {"id", w.id}}).at("requirement");
          w.title = r.value("title", ""), w.kind = r.value("kind", ""), w.priority = r.value("priority", -1);
        } catch (std::exception&) {
        }
      }
      if (!p->coord().work(w.id) && w.title.empty())
        throw std::runtime_error("new work item " + w.id + " needs a title (what it is for)");
      p->coord().put_work(w);
    }
    auto issued = access_.issue_worker(who, w.id, req_in.value("scope", ""), req_in.value("hours", 24),
                                       req_in.value("label", ""));
    return {{"key", issued.key.to_json()}, {"text", issued.text}};
  }
  return handle_op(project, op, who.is_worker() ? bind_identity(op, req_in, who) : req_in, who);
}

json HubService::handle_op(const std::string& project, const std::string& op, const json& req, const Principal& who) {
  if (op == "create") {
    backend_.project(project, true);
    return {{"created", project}};
  }
  auto p = backend_.project(project, false);
  if (!p) throw std::runtime_error("no project '" + project + "' on this hub");

  // Object reads (a clone or pull, batch after batch) take no lock: each runs
  // on its own read-only view, so fetching a whole project holds up nobody.
  if (kObjectReads.count(op)) {
    if (auto view = p->reader()) return object_read(*view, op, req);
    auto held = lock_state(project);
    return object_read(*p, op, req);
  }
  if (op == "push") return push(project, *p, req, who);  // locks only while it changes the project

  if (op == "put_objects") {
    // Decoded and checked before anything is locked; then stored on a
    // connection of its own, so an upload holds up no lock, unlock or other
    // request of the project. (Without one: under the project's lock.)
    std::vector<std::pair<Hash, Object>> objects;
    for (auto& o : req.at("objects")) {
      Object obj{o.at("k"), base64_decode(o.at("b").get<std::string>())};
      Hash h = o.at("h");
      if (hash_bytes(obj.kind, obj.body) != h) throw std::runtime_error("object #" + short_hash(h) + " doesn't match its hash");
      objects.emplace_back(h, std::move(obj));
    }
    if (auto sink = p->sink()) {
      sink->put_all(objects);
      return {{"stored", (int)objects.size()}};
    }
    auto held = lock_state(project);
    p->begin();
    try {
      for (auto& [h, obj] : objects) p->put(h, obj);
      p->commit();
    } catch (...) {
      p->rollback();
      throw;
    }
    return {{"stored", (int)objects.size()}};
  }

  // Everything else is one short step on the project's store, under its lock.
  auto held = lock_state(project);
  if (op == "refs") {
    json locks = json::array();
    for (auto& l : p->coord().locks()) locks.push_back(lock_json(l));
    return {{"branches", p->branches()}, {"locks", locks}};
  }
  if (op == "put_reviews") {
    int n = 0;
    for (auto& r : req.at("reviews")) {
      p->put_review(r);
      ++n;
    }
    return {{"stored", n}};
  }
  if (op == "lock") {
    // How long it lasts is this project's setting here, whatever the client asks for.
    long long now = now_seconds();
    LockRec l{req.at("target"), req.value("name", ""), req.at("agent"), req.value("work", ""), now, 0};
    if (auto b = p->coord().acquire(l)) return {{"ok", false}, {"held_by", lock_json(*b)}};
    for (auto& held : p->coord().locks())
      if (held.target == l.target && held.holder == l.holder) l = held;
    return {{"ok", true}, {"lock", lock_json(l)}};
  }
  if (op == "unlock") {
    if (req.contains("targets")) {  // several in one call
      int n = 0;
      for (auto& t : req["targets"])
        n += p->coord().release(t.get<std::string>(), req.value("agent", ""), req.value("force", false));
      return {{"released", n > 0}, {"count", n}};
    }
    return {{"released", p->coord().release(req.at("target"), req.value("agent", ""), req.value("force", false))}};
  }
  if (op == "locks") {
    json locks = json::array();
    for (auto& l : p->coord().locks()) locks.push_back(lock_json(l));
    return {{"locks", locks}};
  }
  if (op == "coord") return coord_dispatch(p->coord(), req);
  throw std::runtime_error("unknown operation " + op);
}

int HubService::run_jobs() {
  int n = 0;
  while (auto j = backend_.next_job()) {
    std::string result;
    try {
      result = run_job(*j);
    } catch (std::exception& e) {
      result = std::string("error: ") + e.what();
    }
    backend_.finish_job(j->id, result);
    ++n;
  }
  return n;
}

// A publish renders the branch into the git working copy and commits it:
// minutes for a large project. It holds the project's publish lock (one
// publish or render of a project at a time) and works on a connection of its
// own; the state lock is held only to bring the workspace up to date first.
std::string HubService::run_job(const HubJob& j) {
  if (j.kind != "publish") return "unknown job kind";
  auto publishing = lock_publish(j.project);
  if (opt_.publish_runner) return opt_.publish_runner(j.project, j.arg);
  std::optional<WorkspaceConnection> own;
  {
    auto held = lock_state(j.project);
    Workspace* ws = workspace(j.project);
    if (!ws) throw std::runtime_error("no project " + j.project);
    own = ws->connect("hub");
    if (!own) return publish(ws->repo(), j.arg).dump();  // a cached workspace changes only under its lock
  }
  return publish(*own->repo, j.arg).dump();
}

// The most recent time of day "HH:MM" (local) that is not after now: its
// moment in seconds and its date. False if the text is not a time.
static bool last_slot(const std::string& hhmm, long long now, long long& at, std::string& date) {
  int h = -1, m = -1;
  size_t colon = hhmm.find(':');
  try {
    if (colon == std::string::npos) return false;
    h = std::stoi(hhmm.substr(0, colon));
    m = std::stoi(hhmm.substr(colon + 1));
  } catch (...) {
    return false;
  }
  if (h < 0 || h > 23 || m < 0 || m > 59) return false;
  for (int back = 0; back < 2; ++back) {
    std::time_t t = (std::time_t)now;
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    tm.tm_mday -= back;
    tm.tm_hour = h, tm.tm_min = m, tm.tm_sec = 0, tm.tm_isdst = -1;
    std::time_t slot = std::mktime(&tm);
    if (slot == (std::time_t)-1 || (long long)slot > now) continue;
    char buf[16];
    std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
    at = (long long)slot;
    date = buf;
    return true;
  }
  return false;
}

int HubService::schedule_publishes(long long now, long long started) {
  int queued = 0;
  for (auto& name : backend_.projects()) {
    try {
      auto p = backend_.project(name, false);
      if (!p) continue;
      Config c = Repo::parse_config(p->config_text());
      if (c.publish_nightly.empty() || c.publish_git_dir.empty()) continue;
      long long at = 0;
      std::string date;
      if (!last_slot(c.publish_nightly, now, at, date)) continue;
      std::string key = "publish-nightly/" + name;
      if (backend_.setting(key) == date) continue;  // that day's run was queued already
      if (now - at > 300 && now - started < 600) continue;  // a missed run: not while the machine is starting
      auto heads = p->branches();
      std::string branch = heads.count("main") ? "main" : heads.empty() ? "" : heads.begin()->first;
      backend_.set_setting(key, date);
      if (branch.empty()) continue;  // nothing committed yet: nothing to publish
      backend_.enqueue({0, name, "publish", branch});
      ++queued;
    } catch (std::exception&) {
      // One project's settings must not stop the others.
    }
  }
  return queued;
}

// Webhooks: each subscription gets its agent's new events, in order, as
// {project, agent, events}. A failed post is retried on the next round. The
// events are read under the project's lock and posted without it, so a slow
// or unreachable subscriber holds up no one.
int HubService::deliver_webhooks() {
  struct Due {
    long long sub, last;
    std::string url, agent;
    json events;
  };
  int posts = 0;
  for (auto& name : backend_.projects()) {
    auto p = backend_.project(name, false);
    if (!p) continue;
    std::vector<Due> due;
    {
      auto held = lock_state(name);
      Coordination& c = p->coord();
      for (auto& sub : c.subscriptions()) {
        auto events = c.events(sub.agent, sub.after, 50);
        if (events.empty()) continue;
        json arr = json::array();
        for (auto& e : events) arr.push_back(e.to_json());
        due.push_back({sub.id, events.back().seq, sub.url, sub.agent, arr});
      }
    }
    for (auto& d : due) {
      size_t scheme = d.url.find("://");
      size_t slash = d.url.find('/', scheme + 3);
      std::string base = d.url.substr(0, slash);
      std::string path = slash == std::string::npos ? "/" : d.url.substr(slash);
      try {
        httplib::Client cli(base);
        cli.set_connection_timeout(5);
        cli.set_read_timeout(10);
        auto res = cli.Post(path, json{{"project", name}, {"agent", d.agent}, {"events", d.events}}.dump(), "application/json");
        ++posts;
        if (res && res->status >= 200 && res->status < 300) {
          auto held = lock_state(name);
          p->coord().set_subscription_cursor(d.sub, d.last);
        }
      } catch (...) {
      }
    }
  }
  return posts;
}

}  // namespace hs
