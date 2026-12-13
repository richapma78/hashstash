#include "ops/locks.h"

#include <algorithm>
#include <set>
#include <stdexcept>

#include "core/hash.h"
#include "core/model.h"
#include "ops/coord.h"
#include "ops/diff.h"
#include "ops/work.h"

#include "ops/sync.h"
namespace hs {

static RemoteLockHook g_hook = nullptr;

// This store as the authority on locks (a project without a hub).
static std::unique_ptr<Coordination> local_coordination(Repo& repo) {
  return sql_coordination(repo.store(), repo.config().lock_minutes, repo.config().lock_claim_seconds);
}
void set_remote_lock_hook(RemoteLockHook hook) { g_hook = hook; }

static LockInfo read_lock(Stmt& st) {
  return LockInfo{st.text(0), st.text(1), st.text(2), st.text(5), st.integer(3), st.integer(4)};
}
static LockInfo from_rec(const LockRec& l) {
  return LockInfo{l.target, l.name, l.holder, l.work, l.acquired, l.expires, l.waiting};
}

std::optional<LockInfo> lock_on(Repo& repo, const std::string& target) {
  if (auto* c = repo.coordination_override()) {
    for (auto& l : c->locks())
      if (l.target == target) return from_rec(l);
    return std::nullopt;
  }
  Stmt st(repo.store().db(),
          "SELECT target, name, holder, acquired, expires, work FROM lock WHERE target = ? AND expires > ?");
  st.bind(1, target).bind(2, now_seconds());
  if (!st.step()) return std::nullopt;
  return read_lock(st);
}

std::optional<LockInfo> blocking_lock(Repo& repo, const std::string& target) {
  auto l = lock_on(repo, target);
  if (l && l->holder != repo.agent()) return l;
  std::string name;
  for(auto& [q,id]:repo.work_ns().lineage)if(id==target){name=q;break;}
  if(!name.empty())for(auto& held:list_locks(repo))
    if(held.holder!=repo.agent()&&checkout_names_overlap(held.name,name))return held;
  return std::nullopt;
}

std::string lock_key(const LockInfo& l) {
  return "lk_" + short_hash(hash_bytes("lock-key", l.target + "\n" + l.holder + "\n" + std::to_string(l.acquired)), 20);
}

long long lock_seconds_left(const LockInfo& l) { return std::max(0LL, l.expires - now_seconds()); }

std::string delay_command(long long seconds) { return "hs delay --retest-in " + std::to_string(std::max(1LL, seconds)); }

std::string delay_command(Repo& repo, long long seconds, const std::string& lock) {
  std::string c = delay_command(seconds);
  std::string root = to_generic(repo.root());
  // The hub's own workspace is not on the agent's machine: there the delay only waits.
  if (lock.empty() || repo.coordination_override()) return c;
  for (const std::string& part : {lock, repo.agent(), root})
    if (part.find_first_of("\"`$\\\n") != std::string::npos) return c;  // not safe to quote in every shell
  return c + " --lock \"" + lock + "\" --agent \"" + repo.agent() + "\" --project \"" + root + "\"";
}

// What "hs delay" is given to find the lock again: a file lock by its target,
// anything else by the name it was locked as.
static std::string lock_spec(const std::string& target, const std::string& name) {
  return starts_with(target, "file:") ? target : name;
}

static std::string agents(int n) { return std::to_string(n) + (n == 1 ? " other agent is" : " other agents are"); }

std::string lock_terms(Repo& repo, const LockInfo& l) {
  std::string left = std::to_string(lock_seconds_left(l));
  bool hub = !repo.coordination_override() && coordinated_by_hub(repo);
  if (l.waiting > 0)
    return "You hold this lock for " + left + " more seconds (until " + format_time(l.expires) + ") and it will NOT be "
           "renewed: " + agents(l.waiting) + " waiting for it. Write your change now, with this key and the original "
           "text, then " +
           (hub ? "verify, commit and push it within that time (the push passes the lock on with your change; "
                  "unlocking passes it on without)."
                : "verify and commit it within that time (committing, or unlocking, passes the lock on at once).") +
           " When the time is up the lock goes to the next in the queue and this key stops working; to change it "
           "after that you lock it again from the back of the queue, take the text as it is then, and merge your "
           "change into it.";
  return "You hold this lock for " + left + " seconds (until " + format_time(l.expires) +
         "); then it expires and its key stops working. Make your change and write it within that time, with this "
         "key and the original text. While nobody else is waiting for it, writing under the lock or locking it again "
         "renews it for another " + std::to_string(repo.config().lock_minutes) + " minutes, and so does every tool "
         "call over MCP. Once another agent queues for it, it is not renewed any more: finish and commit before it "
         "runs out.";
}

static std::string holder_text(const LockInfo& b) { return b.holder + (b.work.empty() ? "" : " for " + b.work); }

// "locked by bob for FEAT-12 for another 412 seconds (until 2026-12-12 14:03)"
static std::string held_text(const LockInfo& b) {
  return "locked by " + holder_text(b) + " for another " + std::to_string(lock_seconds_left(b)) + " seconds" +
         (b.expires ? " (until " + format_time(b.expires) + ")" : "");
}

static std::string locked_message(const std::string& name, const LockInfo& b) {
  return name + " is " + held_text(b) + ". Wait for it: run `" + delay_command(lock_seconds_left(b)) +
         "` (it returns when the time is up), then try again immediately. Locking it (hs_lock, or hs lock on "
         "the command line) puts you in the queue for the lock and tells you how long to wait.";
}

LockedError::LockedError(const std::string& n, const LockInfo& h)
    : std::runtime_error(locked_message(n, h)), name(n), held(h) {}

static LockedError locked_error(const std::string& name, const LockInfo& b) { return LockedError(name, b); }

LockInfo acquire_lock(Repo& repo, const std::string& target, const std::string& name, std::string* hub_head) {
  std::string work = current_work_id(repo);
  long long now = now_seconds();
  LockInfo info{target, name, repo.agent(), work, now, now + 60LL * repo.config().lock_minutes};
  LockRec want{target, name, info.holder, work, now, info.expires};
  if (auto* c = repo.coordination_override()) {
    if (auto b = c->acquire(want)) throw locked_error(name, from_rec(*b));
  } else if (coordinated_by_hub(repo)) {
    // With a hub, the hub alone decides: this store's copy of other agents'
    // locks may be out of date (released, or handed to this agent from the queue).
    if (g_hook) g_hook(repo, info, true, false);  // throws LockedError when someone else holds it
    // Kept here too, in case the hub can't be asked again below.
    Stmt st(repo.store().db(),
            "INSERT INTO lock(target, name, holder, acquired, expires, work, origin) VALUES (?, ?, ?, ?, ?, ?, '') "
            "ON CONFLICT(target) DO UPDATE SET name = excluded.name, "
            "acquired = CASE WHEN lock.holder = excluded.holder AND lock.expires > excluded.acquired "
            "THEN lock.acquired ELSE excluded.acquired END, "
            "holder = excluded.holder, expires = excluded.expires, work = excluded.work, origin = ''");
    st.bind(1, target).bind(2, name).bind(3, info.holder).bind(4, now).bind(5, info.expires).bind(6, work).run();
  } else {
    // This store decides, by the same rules as a hub (ops/coord.h).
    if (auto b = local_coordination(repo)->acquire(want))
      throw locked_error(name, from_rec(*b));
  }
  // As the authority has it now: the time it was first taken (its key depends
  // on it), the time it has left (a lock others wait for is not renewed) and
  // how many are waiting.
  for (auto& l : current_locks(repo, hub_head))
    if (l.target == target && l.holder == info.holder) return l;
  return info;
}

bool release_lock(Repo& repo, const std::string& target, bool force) {
  auto l = lock_on(repo, target);
  if (!l) return false;
  if (!force && l->holder != repo.agent())
    throw std::runtime_error(l->name + " is locked by " + l->holder + " (use --force to break it)");
  if (auto* c = repo.coordination_override()) return c->release(target, l->holder, true);
  if (g_hook) {
    try {
      g_hook(repo, *l, false, force);
    } catch (std::exception&) {
      // Hub unreachable: release locally; the hub lease expires on its own.
    }
  }
  // Releasing through this store's coordination also hands the lock to the
  // first request queued here (a project without a hub).
  local_coordination(repo)->release(target, l->holder, true);
  return true;
}

std::vector<LockInfo> list_locks(Repo& repo) {
  std::vector<LockInfo> out;
  if (auto* c = repo.coordination_override()) {
    for (auto& l : c->locks()) out.push_back(from_rec(l));
    return out;
  }
  Stmt st(repo.store().db(),
          "SELECT target, name, holder, acquired, expires, work FROM lock WHERE expires > ? ORDER BY name");
  st.bind(1, now_seconds());
  while (st.step()) out.push_back(read_lock(st));
  return out;
}

// This store's lock table becomes the hub's list: other agents' locks as
// copies, this agent's as its own (those to be released by the next push stay
// marked), each with the time the hub first gave it.
static void copy_hub_locks(Repo& repo, const std::vector<LockRec>& locks) {
  Store& s = repo.store();
  s.transaction([&] {
    std::set<std::string> on_push;
    {
      Stmt marked(s.db(), "SELECT target FROM lock WHERE holder = ? AND origin = ?");
      marked.bind(1, repo.agent()).bind(2, std::string(kReleaseOnPush));
      while (marked.step()) on_push.insert(marked.text(0));
    }
    s.exec("DELETE FROM lock");
    Stmt ins(s.db(),
             "INSERT OR REPLACE INTO lock(target, name, holder, acquired, expires, origin, work) VALUES (?, ?, ?, ?, ?, ?, ?)");
    for (auto& l : locks) {
      std::string origin = l.holder != repo.agent() ? "origin" : on_push.count(l.target) ? kReleaseOnPush : "";
      ins.bind(1, l.target).bind(2, l.name).bind(3, l.holder).bind(4, l.acquired).bind(5, l.expires)
          .bind(6, origin).bind(7, l.work).run();
      ins.reset();
    }
  });
}

// The hub this project is coordinated by.
static HubTransport* hub_of(Repo& repo, std::unique_ptr<HubTransport>& owned) {
  if (HubTransport* t = lock_transport_override()) return t;
  owned = open_remote(repo, "origin");
  return owned.get();
}

std::vector<LockInfo> current_locks(Repo& repo, std::string* hub_head) {
  std::vector<LockInfo> out;
  if (hub_head) hub_head->clear();
  if (repo.coordination_override() || !coordinated_by_hub(repo)) {
    // The override, or this store: asking its coordination also hands leases
    // that ran out to whoever queued for them.
    for (auto& l : coordination(repo)->locks()) out.push_back(from_rec(l));
    return out;
  }
  std::vector<LockRec> hub;
  try {
    // One call for both: the locks, and where the branch is on the hub.
    std::unique_ptr<HubTransport> owned;
    nlohmann::json refs = hub_of(repo, owned)->call("refs", nlohmann::json::object());
    for (auto& l : refs.at("locks")) hub.push_back(LockRec::from_json(l));
    if (hub_head && refs.contains("branches") && refs["branches"].is_object())
      *hub_head = refs["branches"].value(repo.branch(), "");
  } catch (std::exception&) {
    return list_locks(repo);  // hub unreachable: what this store last saw
  }
  copy_hub_locks(repo, hub);
  for (auto& l : hub) out.push_back(from_rec(l));
  return out;
}

void renew_locks(Repo& repo) {
  long long now = now_seconds();
  long long until = now + 60LL * repo.config().lock_minutes;
  // Through the coordination, which leaves a lock another agent is queued for as it is.
  auto renew_in = [&](Coordination& c) {
    for (auto l : c.locks())
      if (l.holder == repo.agent() && l.acquired != 0) {  // one handed over is taken only by asking for it
        l.expires = until;
        c.acquire(l);
      }
  };
  if (auto* c = repo.coordination_override()) return renew_in(*c);
  if (!coordinated_by_hub(repo)) return renew_in(*local_coordination(repo));
  {
    // Nothing held, nothing to ask the hub for.
    Stmt mine(repo.store().db(), "SELECT 1 FROM lock WHERE holder = ? AND expires > ? LIMIT 1");
    mine.bind(1, repo.agent()).bind(2, now);
    if (!mine.step()) return;
  }
  try {
    std::unique_ptr<HubTransport> owned;
    nlohmann::json res = hub_of(repo, owned)->call(
        "coord", {{"method", "renew"}, {"holder", repo.agent()}, {"minutes", repo.config().lock_minutes}});
    if (res.contains("locks")) {
      // What the hub gave: a lock others are queued for keeps the time it had.
      Stmt st(repo.store().db(), "UPDATE lock SET expires = ?, acquired = ? WHERE target = ? AND holder = ?");
      for (auto& j : res["locks"]) {
        LockRec l = LockRec::from_json(j);
        st.bind(1, l.expires).bind(2, l.acquired).bind(3, l.target).bind(4, repo.agent()).run();
        st.reset();
      }
      return;
    }
  } catch (std::exception&) {
    return;  // hub unreachable: the leases run their course
  }
  Stmt st(repo.store().db(), "UPDATE lock SET expires = ? WHERE holder = ? AND expires > ?");
  st.bind(1,until).bind(2,repo.agent()).bind(3,now).run();
}

int release_all(Repo& repo) {
  int n = 0;
  for (auto& l : list_locks(repo))
    if (l.holder == repo.agent()) n += release_lock(repo, l.target);
  return n;
}

namespace {
// The work this store has that the hub does not: how the working state
// differs from the hub's head, as this store last saw it.
struct Unpushed {
  bool known = false;  // false: never synced with the hub, so everything may be new to it
  Namespace hub, work;
  NamespaceDiff diff;
};
Unpushed unpushed_work(Repo& repo) {
  Unpushed u;
  Store& s = repo.store();
  auto head = s.ref("remote/origin/" + repo.branch());
  if (!head || !s.has(*head)) return u;
  u.hub = load_namespace(s, load_commit(s, *head).ns);
  u.work = repo.work_ns();
  u.diff = diff_namespaces(s, u.hub, u.work);
  u.known = true;
  return u;
}
// Does the lock cover any of it?
bool covers_unpushed(const Unpushed& u, const LockInfo& l) {
  if (!u.known) return true;
  if (starts_with(l.target, "file:")) {
    std::string path = l.target.substr(5);
    auto a = u.hub.files.find(path), b = u.work.files.find(path);
    if ((a == u.hub.files.end()) != (b == u.work.files.end())) return true;
    return a != u.hub.files.end() && (a->second.kind != b->second.kind || a->second.hash != b->second.hash);
  }
  for (auto& c : u.diff.defs)
    if (c.lineage == l.target || checkout_names_overlap(c.old_name, l.name) || checkout_names_overlap(c.new_name, l.name))
      return true;
  return false;
}
void mark_for_push(Repo& repo, const std::string& target) {
  Stmt st(repo.store().db(), "UPDATE lock SET origin = ? WHERE target = ? AND holder = ?");
  st.bind(1, std::string(kReleaseOnPush)).bind(2, target).bind(3, repo.agent()).run();
}
}  // namespace

int release_after_commit(Repo& repo, int* kept_for_push) {
  if (kept_for_push) *kept_for_push = 0;
  if (repo.coordination_override() || !coordinated_by_hub(repo)) {
    // Nowhere to land: a lock goes once its work is committed. A commit takes
    // only what its agent wrote or named (ops/scope.h), so a lock over work
    // that is still uncommitted stays.
    Unpushed left;
    Store& s = repo.store();
    left.hub = load_namespace(s, repo.head_ns_hash());
    left.work = repo.work_ns();
    left.diff = diff_namespaces(s, left.hub, left.work);
    left.known = true;
    if (left.diff.empty()) return release_all(repo);
    int gone = 0;
    for (auto& l : list_locks(repo))
      if (l.holder == repo.agent() && !covers_unpushed(left, l)) gone += release_lock(repo, l.target);
    return gone;
  }
  Unpushed u = unpushed_work(repo);
  int released = 0;
  // Every lock held in this agent's name, however this store came to know of it.
  for (auto& l : list_locks(repo)) {
    if (l.holder != repo.agent()) continue;
    if (covers_unpushed(u, l)) {
      mark_for_push(repo, l.target);
      if (kept_for_push) ++*kept_for_push;
    } else {
      released += release_lock(repo, l.target);
    }
  }
  return released;
}

int release_landed_locks(Repo& repo) {
  if (repo.coordination_override() || !coordinated_by_hub(repo)) return 0;
  Unpushed u = unpushed_work(repo);
  if (!u.known) return 0;
  std::set<std::string> marked;
  {
    Stmt st(repo.store().db(), "SELECT target FROM lock WHERE holder = ? AND origin = ?");
    st.bind(1, repo.agent()).bind(2, std::string(kReleaseOnPush));
    while (st.step()) marked.insert(st.text(0));
  }
  int released = 0;
  for (auto& l : list_locks(repo))
    if (l.holder == repo.agent() && marked.count(l.target) && !covers_unpushed(u, l)) released += release_lock(repo, l.target);
  return released;
}

// ---- keys, waiting and refused writes ---------------------------------------

WriteRefused::WriteRefused(std::string r, long long wait, const std::string& message)
    : std::runtime_error(message), reason(std::move(r)), wait_seconds(wait) {}

// True when a lock on outer also covers inner: the same name, or a
// definition, fragment or file that contains it.
static bool name_covers(const std::string& outer, const std::string& inner) {
  if (outer.empty() || inner.empty()) return false;
  if (outer == inner) return true;
  return inner.size() > outer.size() && inner.compare(0, outer.size(), outer) == 0 &&
         (inner[outer.size()] == '.' || inner[outer.size()] == '#' || inner[outer.size()] == ':');
}

LockTurn lock_turn(Repo& repo, const std::string& target, const std::string& name) {
  bool blocked = false;
  for (auto& l : current_locks(repo)) {
    if (l.holder == repo.agent()) {
      if (l.target == target) return LockTurn::mine;
    } else if (l.target == target || checkout_names_overlap(l.name, name)) {
      blocked = true;
    }
  }
  return blocked ? LockTurn::waiting : LockTurn::free;
}

// What every refused writer does once it has locked again.
static std::string merge_guide() {
  return " If that text is not the original you based your change on, it was changed without you and your change "
         "is not valid as written: find out what changed and why (hs_log, hs_diff, hs_context), then merge - decide "
         "what the correct version is, keeping whatever of the other change must be preserved - and write that with "
         "the new key and the new original text. Do not write your old version over it.";
}

static std::string relock_text(const std::string& name) {
  return "lock " + name + " again (hs_lock, or hs lock on the command line) to get a new key and the text as it is "
         "then; if others are waiting for it you join the back of the queue.";
}

LockInfo require_lock_key(Repo& repo, const std::string& target, const std::string& name, const std::string& key) {
  std::optional<LockInfo> mine, theirs;
  bool key_fits = false;
  for (auto& l : current_locks(repo)) {
    bool same = l.target == target;
    if (l.holder == repo.agent()) {
      if (!same && !name_covers(l.name, name)) continue;
      bool fits = !key.empty() && lock_key(l) == key;
      if (!mine || (fits && !key_fits)) mine = l;
      key_fits = key_fits || fits;
    } else if (!theirs && (same || checkout_names_overlap(l.name, name))) {
      theirs = l;
    }
  }
  if (mine && key_fits) {
    // Written under again: it is in use, and no longer released by the next push.
    if (!repo.coordination_override()) {
      Stmt st(repo.store().db(), "UPDATE lock SET origin = '' WHERE target = ? AND holder = ? AND origin = ?");
      st.bind(1, mine->target).bind(2, repo.agent()).bind(3, std::string(kReleaseOnPush)).run();
    }
    return *mine;
  }
  if (theirs) {
    long long left = lock_seconds_left(*theirs);
    throw WriteRefused("locked", left,
                       "Not stored: " + name + " is " + held_text(*theirs) + ", and the key you sent is not the key "
                       "of that lock. Run `" + delay_command(repo, left, lock_spec(target, name)) + "` in your shell: "
                       "it returns when that time is up (sooner if the lock becomes free). Then " + relock_text(name) +
                       merge_guide());
  }
  if (!mine)
    throw WriteRefused("not_locked", 0,
                       "Not stored: you do not hold a lock on " + name + ". It was never locked by you, or your "
                       "lock ran out (a lock lasts " + std::to_string(repo.config().lock_minutes) + " minutes, and is "
                       "not renewed while another agent waits for it), so the key you sent is no longer valid. Now " +
                       relock_text(name) + merge_guide());
  throw WriteRefused("stale_key", 0,
                     "Not stored: the key you sent is not the key of the lock you hold on " + name + ". It is from "
                     "an earlier lock that ran out or was released; the lock you hold now was taken after that, and "
                     "the text may have changed in between. Now " + relock_text(name) + merge_guide());
}

std::string LockWait::instructions(const std::string& retry) const {
  std::string o = name + " is " + held_text(held) + ". You are in the queue for the lock: position " +
                  std::to_string(position) + " (" +
                  (ahead == 0 ? std::string("nobody is ahead of you")
                              : std::to_string(ahead) + (ahead == 1 ? " request is" : " requests are") +
                                    " ahead of yours") +
                  "). The holder cannot renew the lock while you wait, so you wait at most " +
                  std::to_string(estimate_seconds) + " seconds. Run `" + command +
                  "` in your shell now: it returns when the time is up, or sooner once the lock is yours. Then " +
                  retry + " immediately: a lock handed to you must be taken within " + std::to_string(claim_seconds) +
                  " seconds, or it passes to the next in the queue and you start again at the back.";
  if (retest_in < estimate_seconds)
    o += " One delay is at most " + std::to_string(retest_in) + " seconds; you keep your place in the queue, and "
         "trying again tells you how much longer to wait.";
  return o;
}

nlohmann::json LockWait::to_json() const {
  return {{"locked", false},
          {"queued", true},
          {"name", name},
          {"locked_by", held.holder},
          {"locked_for", held.work},
          {"lock_expires_in_seconds", held_seconds_left},
          {"lock_expires", format_time(held.expires)},
          {"request", request},
          {"position", position},
          {"ahead", ahead},
          {"estimated_wait_seconds", estimate_seconds},
          {"retest_in_seconds", retest_in},
          {"run", command}};
}

LockWait queue_for_lock(Repo& repo, const std::string& target, const std::string& name, const LockInfo& held) {
  auto c = coordination(repo);
  Request r;
  r.kind = "lock";
  r.target = target;
  r.name = name;
  r.requester = repo.agent();
  r.requester_work = current_work_id(repo);
  Request mine = c->add_request(r);  // one per agent and target: asking again keeps the place

  LockWait w;
  w.name = name;
  w.held = held;
  w.request = mine.id;
  // The queue is served highest priority first, then oldest: the order
  // requests() returns. Everyone else's open request on this region, or on one
  // that overlaps it, that comes before this agent's is ahead of it.
  RequestFilter everyone;
  for (auto& o : c->requests(everyone)) {
    if (o.id == mine.id) break;
    if (!o.is_open() || o.requester == mine.requester) continue;
    if (o.target == target || checkout_names_overlap(o.name, name)) ++w.ahead;
  }
  w.position = w.ahead + 1;
  long long period = 60LL * std::max(1, repo.config().lock_minutes);
  w.claim_seconds = std::max(1, repo.config().lock_claim_seconds);
  w.held_seconds_left = lock_seconds_left(held);
  // Each one ahead has the claim time to take the lock, then one lock period.
  w.estimate_seconds = w.held_seconds_left + w.ahead * (period + w.claim_seconds);
  long long longest = repo.config().lock_max_delay > 0 ? repo.config().lock_max_delay : period;
  w.command = delay_command(repo, 1, lock_spec(target, name));
  // A delay that can't watch the lock (the hub's own workspace is not on the
  // agent's machine) must end in time to take a lock handed over meanwhile.
  bool watches = w.command.find(" --lock ") != std::string::npos;
  if (!watches) longest = std::min(longest, std::max(1LL, w.claim_seconds / 2));
  w.retest_in = std::clamp(w.estimate_seconds, 1LL, longest);
  w.command = delay_command(repo, w.retest_in, lock_spec(target, name));
  return w;
}

}  // namespace hs
