#include "ops/sync.h"

#include "ops/coord.h"

#include <httplib.h>

#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_set>

#include "ops/cleanup.h"
#include "ops/locks.h"
#include "ops/review.h"
#include "ops/tests.h"
#include "ops/verify.h"

#include "core/diagnostics.h"
namespace hs {

using json = nlohmann::json;

namespace {

class HttpTransport : public HubTransport {
 public:
  explicit HttpTransport(const std::string& url) {
    // http://host:port/project
    size_t scheme = url.find("://");
    if (scheme == std::string::npos) throw std::runtime_error("remote URL must look like http://host:port/project");
    size_t slash = url.find('/', scheme + 3);
    if (slash == std::string::npos || slash + 1 >= url.size())
      throw std::runtime_error("remote URL has no project: " + url);
    base_ = url.substr(0, slash);
    project_ = url.substr(slash + 1);
    while (!project_.empty() && project_.back() == '/') project_.pop_back();
    // "localhost" names both ::1 and 127.0.0.1, and a hub listens on IPv4:
    // trying IPv6 first costs seconds on every call (Windows retries a refused
    // connection), so IPv4 goes first and the other is the fallback.
    std::string host = base_.substr(scheme + 3);
    host = host.substr(0, host.find(':'));
    ipv4_first_ = host == "localhost";
    connect(ipv4_first_);
  }
  json call(const std::string& op, const json& req) override {
    OperationLog audit({},"hub.call",{{"operation",op},{"project",project_}});
    httplib::Headers headers;
    if(!current_trace_id().empty())headers.emplace("X-HS-Trace",current_trace_id());
    if (std::string k = access_key(); !k.empty()) headers.emplace("X-HS-Key", k);
    auto res = client_->Post("/api/p/" + project_ + "/" + op, headers, req.dump(), "application/json");
    if (!res && ipv4_first_ && res.error() == httplib::Error::Connection) {
      ipv4_first_ = false;  // not listening on IPv4: any address it has
      connect(false);
      res = client_->Post("/api/p/" + project_ + "/" + op, headers, req.dump(), "application/json");
    }
    if (!res) throw std::runtime_error("hub " + base_ + " unreachable (" + httplib::to_string(res.error()) + ")");
    audit.annotate({{"http_status",res->status}});
    json body;
    try {
      body = json::parse(res->body);
    } catch (...) {
      throw std::runtime_error("hub returned " + std::to_string(res->status) + ": " + res->body.substr(0, 200));
    }
    if (res->status != 200) throw std::runtime_error(body.value("error", "hub error " + std::to_string(res->status)));
    return body;
  }

 private:
  void connect(bool ipv4) {
    client_ = std::make_unique<httplib::Client>(base_);
    if (ipv4) client_->set_address_family(AF_INET);
    client_->set_keep_alive(true);  // a pull or push is many calls: one connection
    client_->set_connection_timeout(10);
    client_->set_read_timeout(600);
    client_->set_write_timeout(600);
    if (const char* t = std::getenv("HS_TOKEN"); t && *t) client_->set_bearer_token_auth(t);
  }

  std::string base_, project_;
  bool ipv4_first_ = false;
  std::unique_ptr<httplib::Client> client_;
};

HubTransport* g_lock_override = nullptr;

// absent: objects on the way that this store doesn't have (deleted on purpose, or lost).
std::vector<Hash> local_reachable(const Store& s, const Hash& root, const std::unordered_set<Hash>& stop,
                                  std::vector<Hash>* absent = nullptr) {
  std::vector<Hash> out;
  std::unordered_set<Hash> seen;
  std::deque<Hash> q{root};
  while (!q.empty()) {
    Hash h = q.front();
    q.pop_front();
    if (!seen.insert(h).second || stop.count(h)) continue;
    auto o = s.get(h);
    if (!o) {
      if (absent) absent->push_back(h);
      continue;
    }
    out.push_back(h);
    for (auto& r : object_refs(*o)) q.push_back(r);
  }
  return out;
}

std::unordered_set<Hash> local_ancestors(const Store& s, const Hash& head) {
  std::unordered_set<Hash> out;
  std::deque<Hash> q;
  if (!head.empty()) q.push_back(head);
  while (!q.empty()) {
    Hash h = q.front();
    q.pop_front();
    if (!out.insert(h).second) continue;
    auto o = s.get(h);
    if (!o || o->kind != "commit") continue;
    for (auto& p : load_commit(s, h).parents) q.push_back(p);
  }
  return out;
}

// Commits reachable from head that are not ancestors of base.
std::vector<Hash> local_reachable_commits(const Store& s, const Hash& head, const Hash& base) {
  auto stop = local_ancestors(s, base);
  std::vector<Hash> out;
  for (auto& h : local_ancestors(s, head))
    if (!stop.count(h)) out.push_back(h);
  return out;
}

void sync_locks_down(Repo& repo, const std::string& remote, const json& locks) {
  Store& s = repo.store();
  s.transaction([&] {
    Stmt del(s.db(), "DELETE FROM lock WHERE origin = ?");
    del.bind(1, remote).run();
    Stmt ins(s.db(),
             "INSERT OR REPLACE INTO lock(target, name, holder, acquired, expires, origin, work) VALUES (?, ?, ?, ?, ?, ?, ?)");
    // Ours that we don't have yet: handed to us by the hub (a queued request).
    Stmt own(s.db(),
             "INSERT OR IGNORE INTO lock(target, name, holder, acquired, expires, origin, work) VALUES (?, ?, ?, ?, ?, '', ?)");
    for (auto& l : locks) {
      Stmt& st = l.at("holder") == repo.agent() ? own : ins;
      st.bind(1, l.at("target").get<std::string>()).bind(2, l.at("name").get<std::string>())
          .bind(3, l.at("holder").get<std::string>()).bind(4, l.value("acquired", now_seconds()))
          .bind(5, l.at("expires").get<long long>());
      if (&st == &ins) ins.bind(6, remote).bind(7, l.value("work", ""));
      else own.bind(6, l.value("work", ""));
      st.run();
      st.reset();
    }
  });
}

// Takes/releases locks on the hub when a remote "origin" is configured.
void remote_lock_hook(Repo& repo, const LockInfo& l, bool acquire, bool force) {
  if (const char* off = std::getenv("HS_OFFLINE"); off && *off) return;
  std::unique_ptr<HubTransport> owned;
  HubTransport* t = g_lock_override;
  if (!t) {
    if (!remote_url(repo, "origin")) return;
    owned = open_remote(repo, "origin");
    t = owned.get();
  }
  if (acquire) {
    json r = t->call("lock", {{"target", l.target}, {"name", l.name}, {"agent", l.holder}, {"work", l.work}});
    if (!r.value("ok", false)) {
      LockRec b = LockRec::from_json(r["held_by"]);
      throw LockedError(l.name, LockInfo{b.target, b.name, b.holder, b.work, b.acquired, b.expires});
    }
  } else {
    t->call("unlock", {{"target", l.target}, {"agent", l.holder}, {"force", force}});
  }
}

// Releases several locks on the hub in one call.
void remote_unlock_hook(Repo& repo, const std::vector<LockInfo>& locks, bool force) {
  if (const char* off = std::getenv("HS_OFFLINE"); off && *off) return;
  std::unique_ptr<HubTransport> owned;
  HubTransport* t = g_lock_override;
  if (!t) {
    if (!remote_url(repo, "origin")) return;
    owned = open_remote(repo, "origin");
    t = owned.get();
  }
  json targets = json::array();
  for (auto& l : locks) targets.push_back(l.target);
  t->call("unlock", {{"targets", targets}, {"agent", locks.front().holder}, {"force", force}});
}

struct RegisterHook {
  RegisterHook() {
    set_remote_lock_hook(remote_lock_hook);
    set_remote_unlock_hook(remote_unlock_hook);
  }
} register_hook;

}  // namespace

std::unique_ptr<HubTransport> http_transport(const std::string& url) { return std::make_unique<HttpTransport>(url); }

int send_reviews(Repo& repo, HubTransport& hub) {
  auto rs = unsynced_reviews(repo.store());
  if (rs.empty()) return 0;
  json arr = json::array();
  for (auto& r : rs) arr.push_back(review_to_json(r));
  hub.call("put_reviews", {{"reviews", arr}});
  mark_reviews_synced(repo.store(), rs);
  return (int)rs.size();
}

int fetch_reviews(Repo& repo, HubTransport& hub, const std::string& remote) {
  Store& s = repo.store();
  std::string key = "remote/" + remote + "/review_seq";
  long long seq = 0;
  try {
    seq = std::stoll(s.ref(key).value_or("0"));
  } catch (...) {
  }
  int got = 0;
  for (;;) {
    json res = hub.call("reviews", {{"after", seq}});
    for (auto& r : res["reviews"])
      if (store_review(s, review_from_json(r), true)) ++got;
    long long last = res.value("last", seq);
    if (last == seq || res["reviews"].empty()) break;
    seq = last;
  }
  s.set_ref(key, std::to_string(seq));
  return got;
}

std::string share_reviews(Repo& repo) {
  if (const char* off = std::getenv("HS_OFFLINE"); off && *off) return "";
  if (!remote_url(repo, "origin")) return "";
  try {
    auto hub = open_remote(repo, "origin");
    send_reviews(repo, *hub);
    return "";
  } catch (std::exception& e) {
    return std::string("review saved here; not sent to the hub yet (") + e.what() + "); hs push sends it later";
  }
}

void set_lock_transport_override(HubTransport* t) { g_lock_override = t; }
HubTransport* lock_transport_override() { return g_lock_override; }

static std::string g_access_key;
void set_access_key(const std::string& key) { g_access_key = key; }
std::string access_key() {
  if (!g_access_key.empty()) return g_access_key;
  for (const char* v : {"HS_WORK_KEY", "HS_ORCH_KEY"})
    if (const char* k = std::getenv(v); k && *k) return k;
  return "";
}

void set_remote(Repo& repo, const std::string& name, const std::string& url) {
  repo.store().set_ref("remote/" + name, url);
}

std::optional<std::string> remote_url(Repo& repo, const std::string& name) {
  auto u = repo.store().ref("remote/" + name);
  if (!u || u->empty()) return std::nullopt;
  return u;
}

std::unique_ptr<HubTransport> open_remote(Repo& repo, const std::string& name) {
  auto u = remote_url(repo, name);
  if (!u) throw std::runtime_error("no remote '" + name + "' (hs remote add " + name + " <url>)");
  return http_transport(*u);
}

json push(Repo& repo, HubTransport& hub, const std::string& remote, const std::string& branch_in) {
  OperationLog audit(repo.hs_dir()/"logs","sync.push",{{"agent",repo.agent()}});
  Store& s = repo.store();
  std::string branch = branch_in.empty() ? repo.branch() : branch_in;
  auto head = s.ref("branch/" + branch);
  if (!head || head->empty()) throw std::runtime_error("nothing to push: " + branch + " has no commits");
  Hash ns = load_commit(s, *head).ns;

  // Verification gate (checked here for a clear message; the hub enforces it).
  std::string report = "{}", status;
  {
    Stmt st(s.db(), "SELECT status, report FROM verification WHERE ns = ?");
    st.bind(1, ns);
    if (st.step()) {
      status = st.text(0);
      report = st.text(1);
    }
  }
  if (status != "passed")
    throw std::runtime_error("head #" + short_hash(*head) + " is " + (status.empty() ? "not verified" : "failing verification") +
                             ": run hs verify (it must pass) before pushing. A test for another operating system, or "
                             "one that needs what only some machines have, is flagged with where it should pass (hs "
                             "tests env); one that should pass here and cannot yet is recorded with the reason (hs "
                             "tests known)");

  json refs = hub.call("refs", json::object());
  std::string theirs = refs["branches"].value(branch, "");
  if (theirs == *head) {
    int sent = send_reviews(repo, hub);
    return {{"branch", branch}, {"head", *head}, {"uploaded", 0}, {"reviews_sent", sent},
            {"note", sent ? "already up to date; sent " + std::to_string(sent) + " review(s)" : "already up to date"}};
  }
  auto mine = local_ancestors(s, *head);
  if (!theirs.empty() && !mine.count(theirs))
    throw std::runtime_error("the hub's " + branch + " has commits you don't have: pull first");

  // Objects the hub lacks: everything reachable from our head, minus the
  // history it already has, filtered by asking.
  auto known = local_ancestors(s, theirs);
  std::vector<Hash> absent;
  auto candidates = local_reachable(s, *head, known, &absent);
  if (!absent.empty()) {
    // Objects of this history deleted here: fine if the hub has them, or deleted them too.
    json res = hub.call("missing", {{"hashes", json(std::vector<Hash>(absent.begin(), absent.begin() + std::min<size_t>(absent.size(), 2000)))}});
    std::unordered_set<Hash> gone_there;
    for (auto& h : res.value("purged", json::array())) gone_there.insert(h.get<std::string>());
    std::vector<Hash> lacking;
    for (auto& h : res["missing"])
      if (!gone_there.count(h.get<std::string>())) lacking.push_back(h);
    if (!lacking.empty()) {
      Hash h = lacking[0];
      auto t = s.tombstone(h);
      throw std::runtime_error("push: " + std::to_string(lacking.size()) + " object(s) of this history are not "
                               "here, and the hub doesn't have them either, e.g. #" + short_hash(h) +
                               (t ? ", which was " + t->describe() + ". Run the same cleanup on the hub first (hs_cleanup "
                                                                      "there), then push"
                                  : " (missing from this store)"));
    }
  }
  std::vector<Hash> missing;
  for (size_t i = 0; i < candidates.size(); i += 2000) {
    json batch(std::vector<Hash>(candidates.begin() + i, candidates.begin() + std::min(candidates.size(), i + 2000)));
    json res = hub.call("missing", {{"hashes", batch}});
    for (auto& h : res["missing"]) missing.push_back(h);
  }
  size_t uploaded = 0;
  json objs = json::array();
  size_t bytes = 0;
  auto flush = [&] {
    if (objs.empty()) return;
    hub.call("put_objects", {{"objects", objs}});
    uploaded += objs.size();
    objs = json::array();
    bytes = 0;
  };
  for (auto& h : missing) {
    Object o = s.must_get(h);
    bytes += o.body.size();
    objs.push_back({{"h", h}, {"k", o.kind}, {"b", base64_encode(o.body)}});
    if (bytes > 4 * 1024 * 1024 || objs.size() >= 2000) flush();
  }
  flush();

  // The agent's locks travel with the push - except those kept only until its
  // commits land (release_after_commit): the hub releases those once the push
  // is in, to whoever is queued for them.
  json locks = json::array();
  {
    Stmt st(s.db(), "SELECT target, name, work, expires FROM lock WHERE holder = ? AND expires > ? AND origin != ?");
    st.bind(1, repo.agent()).bind(2, now_seconds()).bind(3, std::string(kReleaseOnPush));
    while (st.step())
      locks.push_back({{"target", st.text(0)}, {"name", st.text(1)}, {"work", st.text(2)}, {"expires", st.integer(3)}});
  }
  json verification = {{"status", status}};
  try {
    verification["report"] = json::parse(report);
  } catch (...) {
  }
  json res = hub.call("push", {{"branch", branch}, {"old", theirs}, {"new", *head}, {"agent", repo.agent()},
                               {"verification", verification}, {"locks", locks}});
  s.set_ref("remote/" + remote + "/" + branch, *head);
  {
    Stmt landed(s.db(), "DELETE FROM lock WHERE holder = ? AND origin = ?");
    landed.bind(1, repo.agent()).bind(2, std::string(kReleaseOnPush)).run();
  }
  repo.record("push", ns, *head, "pushed " + branch + " to " + remote);
  log_push(s, branch, theirs, *head, repo.agent());
  int sent = send_reviews(repo, hub);
  // How much of what was just pushed a person has looked at.
  int commits = 0, human = 0, ai = 0;
  for (auto& c : local_reachable_commits(s, *head, theirs)) {
    ++commits;
    auto st = review_status(s, c);
    if (st.human_reviewed) ++human;
    else if (st.ai_reviewed) ++ai;
  }
  json out = {{"branch", branch}, {"head", *head}, {"uploaded", uploaded}, {"reviews_sent", sent},
              {"commits", commits}, {"human_reviewed", human}, {"ai_reviewed_only", ai},
              {"unreviewed", commits - human - ai}};
  // Tests this push could not perform here, now owed a run where they are for (ops/owed.h).
  if (res.contains("owed") && res["owed"].is_object()) out["owed"] = res["owed"];
  return out;
}

json pull(Repo& repo, HubTransport& hub, const std::string& remote, const std::string& branch_in) {
  OperationLog audit(repo.hs_dir()/"logs","sync.pull",{{"agent",repo.agent()}});
  Store& s = repo.store();
  std::string branch = branch_in.empty() ? repo.branch() : branch_in;
  json refs = hub.call("refs", json::object());
  sync_locks_down(repo, remote, refs["locks"]);
  std::string theirs = refs["branches"].value(branch, "");
  json out = {{"branch", branch}, {"locks", refs["locks"].size()}};
  send_reviews(repo, hub);
  out["reviews_fetched"] = fetch_reviews(repo, hub, remote);
  if (theirs.empty()) {
    out["note"] = "the hub has no " + branch + " branch yet";
    return out;
  }

  // Fetch what we lack. The hub leaves out the history of the commits we
  // have: only those our branches and remote refs lead to, whose objects are
  // all here. (An interrupted pull can leave a commit stored without all of
  // its history; that one is fetched again.)
  std::unordered_set<Hash> complete;
  for (const char* prefix : {"branch/", "remote/"})
    for (auto& [name, head] : s.refs_with_prefix(prefix))
      if (!head.empty() && !complete.count(head) && s.has(head))
        for (auto& c : local_ancestors(s, head)) complete.insert(c);
  json have = json::array();
  for (auto& c : complete) have.push_back(c);
  // While objects arrive before the refs that lead to them, they look
  // unreferenced: this marker keeps hs cleanup from taking them meanwhile.
  std::string marker = "inflight/" + new_uuid().substr(0, 12);
  s.set_ref(marker, std::to_string(now_seconds()));
  struct Unmark {
    Store& s;
    std::string name;
    ~Unmark() {
      try {
        s.delete_ref(name);
      } catch (...) {
      }
    }
  } unmark{s, marker};
  json reached = hub.call("reachable", {{"from", theirs}, {"have", have}});
  json reach = reached["hashes"];
  if (reached.contains("purged")) out["purged_on_hub"] = record_hub_tombstones(repo, remote, reached["purged"]);
  std::vector<Hash> want;
  for (auto& h : reach)
    if (!s.has(h)) want.push_back(h);
  out["fetched"] = want.size();
  // Each batch is stored in a transaction of its own, so a long clone or pull
  // never keeps this store's other users (agents, the editor) from writing.
  // Commits are kept back and stored last, oldest first (the hub lists newest
  // first): a commit is in the store only once everything it names is.
  // The next batch is fetched while the last is checked and stored: one
  // worker stores them, in order, two at most waiting; the calls stay on this
  // thread (its operation log and trace). The store is the worker's alone
  // until it is joined.
  std::vector<Object> pending_commits;
  {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<json> ready;
    bool fetched_all = false;
    std::exception_ptr failed;
    std::thread storer([&] {
      try {
        for (;;) {
          json got;
          {
            std::unique_lock<std::mutex> l(mu);
            cv.wait(l, [&] { return !ready.empty() || fetched_all; });
            if (ready.empty()) return;
            got = std::move(ready.front());
            ready.pop_front();
          }
          cv.notify_all();
          s.transaction([&] {
            for (auto& o : got["objects"]) {
              Object obj{o.at("k"), base64_decode(o.at("b").get<std::string>())};
              if (hash_bytes(obj.kind, obj.body) != o.at("h").get<std::string>())
                throw std::runtime_error("hub sent a corrupt object");
              if (obj.kind == "commit") pending_commits.push_back(std::move(obj));
              else s.put(obj.kind, obj.body);
            }
          });
        }
      } catch (...) {
        std::lock_guard<std::mutex> l(mu);
        failed = std::current_exception();
        cv.notify_all();
      }
    });
    auto join = [&] {
      {
        std::lock_guard<std::mutex> l(mu);
        fetched_all = true;
      }
      cv.notify_all();
      storer.join();
    };
    try {
      for (size_t i = 0; i < want.size(); i += 1000) {
        {
          std::unique_lock<std::mutex> l(mu);
          cv.wait(l, [&] { return ready.size() < 2 || failed; });
          if (failed) break;
        }
        json batch(std::vector<Hash>(want.begin() + i, want.begin() + std::min(want.size(), i + 1000)));
        json got = hub.call("get_objects", {{"hashes", batch}});
        {
          std::lock_guard<std::mutex> l(mu);
          ready.push_back(std::move(got));
        }
        cv.notify_all();
      }
    } catch (...) {
      join();
      throw;
    }
    join();
    if (failed) std::rethrow_exception(failed);
  }
  s.transaction([&] {
    for (auto it = pending_commits.rbegin(); it != pending_commits.rend(); ++it) s.put(it->kind, it->body);
  });
  const std::string seen = s.ref("remote/" + remote + "/" + branch).value_or("");  // the hub's head at the last sync
  s.set_ref("remote/" + remote + "/" + branch, theirs);

  // Integrate: fast-forward when possible.
  std::string mine = s.ref("branch/" + branch).value_or("");
  if (mine == theirs) {
    out["result"] = "up to date";
    return out;
  }
  auto theirs_anc = local_ancestors(s, theirs);
  if (!mine.empty() && local_ancestors(s, mine).count(theirs)) {
    out["result"] = "ahead of the hub (push to share)";
    return out;
  }
  // A branch that is where the hub's was at the last sync holds nothing of
  // its own, so it follows the hub's wherever that went: also when the hub's
  // history started again since (stores converted with hs migrate each make
  // their first commit from where they stood, and a clone that was behind
  // stood somewhere else than the hub).
  bool restarted = !mine.empty() && !theirs_anc.count(mine) && mine == seen;
  if (!mine.empty() && !theirs_anc.count(mine) && !restarted)
    throw std::runtime_error("your " + branch + " and the hub's have diverged; merging is not supported yet");
  bool on_branch = repo.branch() == branch;
  Hash old_ns = mine.empty() ? empty_namespace(s) : load_commit(s, mine).ns;
  if (on_branch && repo.work_ns_hash() != old_ns)
    throw std::runtime_error("you have uncommitted changes: commit them, then pull");
  Hash new_ns = load_commit(s, theirs).ns;
  s.set_ref("branch/" + branch, theirs);
  // A branch with no commit of its own yet (a clone) takes everything from the
  // hub: nobody here is its writer (WorkSaveOptions::owners).
  if (on_branch)
    repo.set_work_ns_hash(new_ns, "pull", "fast-forward to #" + short_hash(theirs) + " from " + remote, !mine.empty());
  // The hub verified each commit before accepting it; the reports carry the
  // test results, so summaries here match the hub's. Oldest first, so the
  // newest result for a test wins.
  {
    auto mine_anc = mine.empty() ? std::unordered_set<Hash>{} : local_ancestors(s, mine);
    std::vector<std::pair<long long, Hash>> fresh;
    for (auto& c : theirs_anc)
      if (!mine_anc.count(c)) {
        Commit cc = load_commit(s, c);
        fresh.push_back({cc.time, cc.ns});
      }
    std::sort(fresh.begin(), fresh.end());
    Stmt st(s.db(), "INSERT OR IGNORE INTO verification(ns, status, time, agent, report) VALUES (?, 'passed', ?, ?, ?)");
    for (size_t i = 0; i < fresh.size(); i += 200) {
      json batch = json::array();
      for (size_t j = i; j < std::min(fresh.size(), i + 200); ++j) batch.push_back(fresh[j].second);
      json reports;
      try {
        reports = hub.call("verification", {{"ns", batch}})["reports"];
      } catch (...) {
        reports = json::array();  // an older hub: results stay local
      }
      std::map<std::string, json> by_ns;
      for (auto& r : reports) by_ns[r.value("ns", "")] = r.value("report", json::object());
      for (size_t j = i; j < std::min(fresh.size(), i + 200); ++j) {
        json rep = by_ns.count(fresh[j].second) ? by_ns[fresh[j].second] : json::object();
        st.bind(1, fresh[j].second).bind(2, now_seconds()).bind(3, "hub:" + remote).bind(4, rep.dump()).run();
        st.reset();
        record_test_results(s, rep);
      }
    }
  }
  out["result"] = "fast-forward to #" + short_hash(theirs);
  if (restarted) out["note"] = "the hub's history started again since the last sync; this branch held nothing of its own";
  return out;
}

}  // namespace hs
