#include "ops/locks.h"

#include <algorithm>
#include <set>
#include <stdexcept>

#include "core/hash.h"
#include "core/model.h"
#include "ops/coord.h"
#include "ops/diff.h"
#include "ops/reqs.h"
#include "ops/work.h"

#include "ops/sync.h"
namespace hs {

static RemoteLockHook g_hook = nullptr;
static RemoteUnlockHook g_unlock_hook = nullptr;
void set_remote_unlock_hook(RemoteUnlockHook hook) { g_unlock_hook = hook; }

// This store as the authority on locks (a project without a hub).
static std::unique_ptr<Coordination> local_coordination(Repo& repo) {
  return sql_coordination(repo.store(), lock_times_of(repo.config()));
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
  return starts_with(target, "file:") || is_layout_lock(target) ? target : name;
}

std::string lock_shown(const std::string& target, const std::string& name) {
  return is_layout_lock(target) ? target : name;
}

static std::string agents(int n) { return std::to_string(n) + (n == 1 ? " other agent is" : " other agents are"); }

std::string lock_terms(Repo& repo, const LockInfo& l) {
  std::string left = std::to_string(lock_seconds_left(l));
  bool hub = !repo.coordination_override() && coordinated_by_hub(repo);
  if (is_layout_lock(l.target)) {
    // The order of a file's blocks: short, and let go by hand.
    std::string file = layout_lock_file(l.target);
    return "You hold the layout lock on " + file + " for " + left + " more seconds (until " + format_time(l.expires) +
           "): until then only you can move its blocks. Others can still edit the blocks and add new ones. That "
           "time is fixed and short: nothing renews or extends it. Make your moves now (hs_move, or hs move), and "
           "release the lock the moment the order is right: hs_unlock {names: [\"" + l.target + "\"]} (hs unlock " +
           l.target + "), or done with your last move. Do not leave it to run out: " +
           (l.waiting > 0 ? agents(l.waiting) + " waiting for it, and it goes to the first of them when you let go."
                          : "whoever wants to arrange this file next waits for it.") +
           (hub ? " The new order reaches the hub with your next push." : "");
  }
  std::string o = "You hold this lock for " + left + " more seconds (until " + format_time(l.expires) + "). That "
                  "time is fixed: nothing renews or extends it, and when it is up the lock ends and this key stops "
                  "working. Write your change within that time, with this key and the original text, then " +
                  (hub ? "verify, commit and push it (the push passes the lock on with your change; unlocking passes "
                         "it on without)."
                       : "verify and commit it (committing, or unlocking, lets the lock go at once).");
  if (l.waiting > 0)
    return o + " " + agents(l.waiting) + " waiting for it: when you are done, or when the time is up, it goes to the "
           "first in the queue. To change it after that you lock it again from the back of the queue, take the text "
           "as it is then, and merge your change into it.";
  return o + " If the time runs out first, lock it again - one call while nobody else wants it - take the text as it "
         "is then, and carry on from there.";
}

static std::string holder_text(const LockInfo& b) { return b.holder + (b.work.empty() ? "" : " for " + b.work); }

// "locked by bob for FEAT-12 for another 412 seconds (until 2026-12-12 14:03)"
static std::string held_text(const LockInfo& b) {
  return "locked by " + holder_text(b) + " for another " + std::to_string(lock_seconds_left(b)) + " seconds" +
         (b.expires ? " (until " + format_time(b.expires) + ")" : "");
}

// How soon someone who found the lock taken looks again, before the queue has
// said: the first step of its schedule, never past the end of the lock.
static long long first_look(const LockInfo& b, const LockTimes& t = {}) {
  return std::max(1LL, std::min(t.first_retry(b.target), lock_seconds_left(b)));
}

static std::string locked_message(const std::string& name, const LockInfo& b) {
  return name + " is " + held_text(b) + ". Its holder lets it go as soon as its change is in, so look again soon: "
         "run `" + delay_command(first_look(b)) + "`, then try again immediately. Locking it (hs_lock, or hs lock "
         "on the command line) puts you in the queue for the lock and tells you when to look again.";
}

LockedError::LockedError(const std::string& n, const LockInfo& h)
    : std::runtime_error(locked_message(n, h)), name(n), held(h) {}

static LockedError locked_error(const std::string& name, const LockInfo& b) { return LockedError(name, b); }

LockInfo acquire_lock(Repo& repo, const std::string& target, const std::string& name, std::string* hub_head) {
  // Refused here, before any work is done under the lock, where the project
  // builds only from requirements and the agent holds none (ops/reqs.h).
  require_requirement(repo, "to lock " + lock_shown(target, name));
  std::string work = current_work_id(repo);
  long long now = now_seconds();
  // The end given here is this store's reckoning; the one that counts is the authority's (below).
  LockInfo info{target, name, repo.agent(), work, now, now + lock_times_of(repo.config()).window(target)};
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
  // As the authority has it now: the time it was taken (its key depends on
  // it), the end it was given then, and how many are waiting.
  for (auto& l : current_locks(repo, hub_head))
    if (l.target == target && l.holder == info.holder) return l;
  return info;
}

bool release_lock(Repo& repo, const std::string& target, bool force) {
  auto l = lock_on(repo, target);
  // With a hub, this store may not have heard of it: a lock handed to this
  // agent from the queue is the hub's news. Ask, so it can be let go.
  if (!l && !repo.coordination_override() && coordinated_by_hub(repo)) {
    current_locks(repo);
    l = lock_on(repo, target);
  }
  if (!l) return false;
  if (!force && l->holder != repo.agent())
    throw std::runtime_error(l->name + " is locked by " + l->holder + " (use --force to break it)");
  if (auto* c = repo.coordination_override()) return c->release(target, l->holder, true);
  if (g_hook) {
    try {
      g_hook(repo, *l, false, force);
    } catch (std::exception&) {
      // Hub unreachable: release locally; on the hub the lock runs out on its own.
    }
  }
  // Releasing through this store's coordination also hands the lock to the
  // first request queued here (a project without a hub).
  local_coordination(repo)->release(target, l->holder, true);
  return true;
}

int release_locks(Repo& repo, const std::vector<std::string>& targets, bool force) {
  if (targets.size() == 1) return release_lock(repo, targets[0], force) ? 1 : 0;
  std::vector<LockInfo> held;
  for (auto& t : targets) {
    auto l = lock_on(repo, t);
    if (!l) continue;
    if (!force && l->holder != repo.agent())
      throw std::runtime_error(l->name + " is locked by " + l->holder + " (use --force to break it)");
    held.push_back(*l);
  }
  if (held.empty()) return 0;
  if (auto* c = repo.coordination_override()) {
    int n = 0;
    for (auto& l : held) n += c->release(l.target, l.holder, true);
    return n;
  }
  // One call to the hub for all of them, not one each.
  bool told = false;
  if (g_unlock_hook) {
    try {
      g_unlock_hook(repo, held, force);
      told = true;
    } catch (std::exception&) {
      // A hub that does not take several at once, or is unreachable: one by one below.
    }
  }
  for (auto& l : held) {
    if (!told && g_hook) {
      try {
        g_hook(repo, l, false, force);
      } catch (std::exception&) {
        // Hub unreachable: release locally; on the hub the lock runs out on its own.
      }
    }
    local_coordination(repo)->release(l.target, l.holder, true);
  }
  return (int)held.size();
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
    // The override, or this store: asking its coordination also hands locks
    // whose time ran out to whoever queued for them.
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

int release_all(Repo& repo) {
  std::vector<std::string> mine;
  for (auto& l : list_locks(repo))
    if (l.holder == repo.agent()) mine.push_back(l.target);
  return release_locks(repo, mine);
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
  // A layout lock is for the moments of rearranging: it never waits for a
  // push, and a commit lets go of one its agent forgot.
  if (is_layout_lock(l.target)) return false;
  if (!u.known) return true;
  if (starts_with(l.target, "file:")) {
    std::string path = l.target.substr(5);
    auto a = u.hub.files.find(path), b = u.work.files.find(path);
    if ((a == u.hub.files.end()) != (b == u.work.files.end())) return true;
    return a != u.hub.files.end() && (a->second.kind != b->second.kind || a->second.hash != b->second.hash);
  }
  if (starts_with(l.target, "text:")) {
    // A text between definitions (ops/edit_texts.h), named "<file>:<definition>#text:<id>": texts of its file changed.
    std::string file = l.name.substr(0, l.name.find(':'));
    for (auto& f : u.diff.files_glue_changed)
      if (f == file) return true;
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
    std::vector<std::string> gone;
    for (auto& l : list_locks(repo))
      if (l.holder == repo.agent() && !covers_unpushed(left, l)) gone.push_back(l.target);
    return release_locks(repo, gone);
  }
  Unpushed u = unpushed_work(repo);
  std::vector<std::string> done;
  // Every lock held in this agent's name, however this store came to know of it.
  for (auto& l : list_locks(repo)) {
    if (l.holder != repo.agent()) continue;
    if (covers_unpushed(u, l)) {
      mark_for_push(repo, l.target);
      if (kept_for_push) ++*kept_for_push;
    } else {
      done.push_back(l.target);
    }
  }
  return release_locks(repo, done);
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
  std::vector<std::string> landed;
  for (auto& l : list_locks(repo))
    if (l.holder == repo.agent() && marked.count(l.target) && !covers_unpushed(u, l)) landed.push_back(l.target);
  return release_locks(repo, landed);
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
    // Not the whole of what is left on it: the holder lets go when its change
    // is in. Locking again queues the agent, and the queue says when to look next.
    long long soon = first_look(*theirs, coordination(repo)->lock_times());
    throw WriteRefused("locked", soon,
                       "Not stored: " + name + " is " + held_text(*theirs) + ", and the key you sent is not the key "
                       "of that lock. Now " + relock_text(name) + " While it is still held, that call puts you in "
                       "the queue and tells you when to look again (the first time in about " + std::to_string(soon) +
                       " seconds: `" + delay_command(repo, soon, lock_spec(target, name)) + "` waits that long, and "
                       "returns sooner if the lock becomes free)." + merge_guide());
  }
  if (!mine)
    throw WriteRefused("not_locked", 0,
                       "Not stored: you do not hold a lock on " + name + ". It was never locked by you, or your "
                       "lock ran out (a lock lasts a fixed time from when it is taken, and nothing extends it), so "
                       "the key you sent is no longer valid. Now " +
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
                  "). ";
  if (ahead == 0) {
    o += "You are next, and the holder lets the lock go as soon as its change is in, which is usually well before "
         "its time is up. So look again in " + std::to_string(told) + " seconds";
    o += tries > 1 ? " (you have now asked " + std::to_string(tries) + " times while this lock was held: the wait "
                     "doubles each time, and is never past the end of the lock)"
                   : " (if it is still held then and you are still next, the wait after that is twice as long, and "
                     "so on, never past the end of the lock)";
  } else {
    o += "Those ahead of you have their turn first, so look again when the lock in the way has run its time: in " +
         std::to_string(told) + " seconds (a few of them picked at random, so that waiting agents do not all ask "
         "at the same moment)";
  }
  o += ". A lock is never extended, so you wait at most " + std::to_string(estimate_seconds) +
       " seconds in all. Run `" + command + "` in your shell now: it returns when the time is up, or sooner once "
       "the lock is handed to you" +
       (watches ? " - it takes the lock for you then, so your turn cannot pass while it runs" : "") + ". Then " +
       retry + " immediately. You keep your place in the queue meanwhile, and a lock handed to you waits for you "
       "until the moment you were told to look again, and for " + std::to_string(claim_seconds) +
       " seconds at least; after that it passes to the next in the queue and you start again at the back.";
  if (retest_in < told)
    o += " One delay is at most " + std::to_string(retest_in) + " seconds; trying again tells you how much longer "
         "to wait.";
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
          {"asked", tries},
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
  // One per agent and target: asking again keeps the place. Where the locks
  // are kept counts the asking and says when to look again.
  LockQueue q = c->wait_for_lock(r);

  LockWait w;
  w.name = lock_shown(target, name);
  w.held = q.held.target.empty() ? held : from_rec(q.held);  // as it is now
  w.request = q.request.id;
  w.ahead = q.ahead;
  w.position = w.ahead + 1;
  w.tries = q.tries;
  // The times of where the locks are kept (the hub's, when there is one).
  long long period = q.times.window(target);
  w.claim_seconds = q.times.claim(target);
  w.held_seconds_left = lock_seconds_left(w.held);
  // Each one ahead has the claim time to take the lock, then one lock period.
  w.estimate_seconds = w.held_seconds_left + w.ahead * (period + w.claim_seconds);
  w.told = std::max(1LL, q.retest_in);
  long long longest = repo.config().lock_max_delay > 0 ? repo.config().lock_max_delay : std::max(period, w.told);
  w.retest_in = std::clamp(w.told, 1LL, longest);
  w.command = delay_command(repo, w.retest_in, lock_spec(target, name));
  // A delay that watches the lock takes it when it is handed over. One that
  // can't (the hub's own workspace is not on the agent's machine) relies on
  // the lock waiting for the agent until the moment it was told to look again.
  w.watches = w.command.find(" --lock ") != std::string::npos;
  return w;
}

}  // namespace hs
