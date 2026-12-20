#pragma once
// Hard, leased locks on definitions (by lineage id), fragments (by crumb id),
// whole files ("file:<path>") and the order of a file's blocks
// ("layout:<path>", ops/layout.h: a much shorter time, [locks] layout_seconds,
// and its holder lets it go as soon as the order is right).
// A lock blocks every other agent from changing the target until it is
// released or its time is up. It lasts a fixed time from the moment it is
// taken ([locks] minutes where the locks are kept: the hub's setting for the
// project, or this store's without a hub), and nothing renews or extends it:
// the end its holder is told is the end. Then it goes to the first in the
// queue, if there is one. A holder that wants it again locks it again - at
// once when nobody is waiting, otherwise from the back of the queue.
// Every lock is taken for a work item (the agent's current one; an ad-hoc one
// is made if it has none), so others can see what the lock is for.
//
// Where locks live: this store, mirrored to the hub when the project has one
// (the hub must agree first); or, when the repo has a coordination override
// (the hub's own workspace), only there. Releasing a lock hands it to the
// first request queued on it (see ops/coord.h).
//
// Writing under a lock. Taking a lock gives its key, how long it lasts
// and the text as it is now. A write must present that key and the original
// text it was based on (require_lock_key, require_original_text in ops/edit.h).
// A write that can't: someone else holds the lock, the lease ran out, the key
// is from an earlier hold, or the text changed meanwhile - is refused with a
// WriteRefused that tells the agent what to do next: lock again, take the text
// as it is then, and merge its change into it. An agent that finds a lock
// taken is queued for it and told when to look again (queue_for_lock): soon
// and then at growing intervals when it is next in line, when the lock in the
// way has run its time when it is further back. It waits by running
// "hs delay --retest-in <seconds>", which returns when the time is up, or
// sooner once the lock is handed to the agent - the delay takes it for the
// agent then, so its turn can't pass while it waits - and then tries again.
#include <nlohmann/json.hpp>

#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "ops/coord.h"
#include "ops/repo.h"

namespace hs {

// [locks] of a project's settings, as the times of where its locks are kept.
inline LockTimes lock_times_of(const Config& c) {
  LockTimes t;
  t.minutes = c.lock_minutes, t.claim_seconds = c.lock_claim_seconds;
  t.layout_seconds = c.lock_layout_seconds, t.retry_seconds = c.lock_retry_seconds;
  t.requirements = c.requirements_require, t.requirement_minutes = c.requirements_claim_minutes;
  t.requirement_evaluator = c.requirements_evaluator;
  return t;
}

struct LockInfo {
  std::string target;  // lineage id or fragment id
  std::string name;    // qualified name when taken
  std::string holder;
  std::string work;    // the work item it was taken for
  long long acquired = 0;
  long long expires = 0;
  int waiting = 0;     // other agents queued for it, as the authority last said (see current_locks)
};

// Thrown whenever a definition can't be checked out because someone else
// holds it (locally or on the hub). Callers given a "need" turn it into a
// change request to the holder (ops/work.h) instead of failing; the others
// queue for the lock and wait (queue_for_lock).
struct LockedError : std::runtime_error {
  std::string name;  // what was being checked out
  LockInfo held;     // the lock in the way
  LockedError(const std::string& name, const LockInfo& held);
};

// Throws LockedError if another agent holds an unexpired lock on target.
// Taking a lock the agent already holds changes nothing: the same key, the
// same end (the lock returned says: waiting, expires). Taking one handed over
// from the queue starts its time.
// hub_head, if given, receives the hub's head of the current branch when the
// project has a hub ("" otherwise): a head this store lacks means the text
// here may be behind.
LockInfo acquire_lock(Repo& repo, const std::string& target, const std::string& name,
                      std::string* hub_head = nullptr);
// Returns false if no lock was held. Without force, only the holder may release.
bool release_lock(Repo& repo, const std::string& target, bool force = false);
// Releases several locks: with a hub, in one call to it. Returns how many were held.
int release_locks(Repo& repo, const std::vector<std::string>& targets, bool force = false);
std::optional<LockInfo> lock_on(Repo& repo, const std::string& target);  // unexpired only
std::vector<LockInfo> list_locks(Repo& repo);                             // unexpired only
// Nullopt if the current agent may change target, else the blocking lock.
std::optional<LockInfo> blocking_lock(Repo& repo, const std::string& target);

// Called on every acquire/release so a configured hub takes the lock too
// (set by the sync module). Throws to refuse.
using RemoteLockHook = void (*)(Repo&, const LockInfo&, bool acquire, bool force);
void set_remote_lock_hook(RemoteLockHook hook);
// Releasing several locks on the hub in one call.
using RemoteUnlockHook = void (*)(Repo&, const std::vector<LockInfo>&, bool force);
void set_remote_unlock_hook(RemoteUnlockHook hook);
int release_all(Repo& repo);  // releases every lock the current agent holds
// After a commit. Without a hub the change is in the shared store, so the
// agent's locks are released and go to whoever is queued. With a hub the
// change only lands with the push: handing a lock on before that would give
// the next agent the old text and get the push refused. So there the locks are
// kept, and released by the push that carries the commit (ops/sync.h); a lock
// taken or written under again before the push stays with the agent.
// Only locks that cover work the hub does not have are kept: a definition or
// file that is the same as at the hub's head (as this store last saw it) has
// nothing to land, and its lock is released at once.
// Returns the number released now; kept_for_push, if given, gets the number kept.
int release_after_commit(Repo& repo, int* kept_for_push = nullptr);
// Releases the locks kept for a push that no longer cover anything to push
// (the work was rolled back). Returns the number released.
int release_landed_locks(Repo& repo);
// The mark, in this store's lock table, of a lock to be released by the next push.
inline constexpr const char* kReleaseOnPush = "(push)";

// ---- keys, waiting and refused writes ---------------------------------------

// The key of this hold of a lock. It stays the same for as long as the hold
// lasts and changes when the lock is lost and taken again, so an agent whose
// time ran out can't write with the key it was given. It marks the
// hold; who may hold a lock is still settled by the agent's identity (and its
// access key on a hub with keys).
std::string lock_key(const LockInfo& l);
long long lock_seconds_left(const LockInfo& l);  // 0 once it has run out
// What a lock is called to an agent, and what it gives hs lock / hs_lock to
// name it: "layout:<file>" and "file:<path>" for those, else the definition's name.
std::string lock_shown(const std::string& target, const std::string& name);

// What the holder is told when it gets a lock: how long it lasts, that the
// time is fixed, that the change must be made and written within it, and who
// gets the lock next when others are queued for it.
std::string lock_terms(Repo& repo, const LockInfo& l);

// The locks as the authority has them now: the hub when the project has one
// (this store's copy is brought up to date; if the hub can't be reached, the
// copy is what is returned), otherwise this store. Locks whose time ran out
// are handed to whoever queued for them first. hub_head: as for acquire_lock.
std::vector<LockInfo> current_locks(Repo& repo, std::string* hub_head = nullptr);

// "hs delay --retest-in <seconds>": the command an agent runs to wait, then
// try again. With the repo and the name of what it waits for (a definition,
// or "file:<path>"), the command also names the lock, the agent and the
// project, so the delay can return as soon as the lock is the agent's.
std::string delay_command(long long seconds);
std::string delay_command(Repo& repo, long long seconds, const std::string& lock);

// For "hs delay": whose turn it is on the lock on target (name: what it was
// locked as, for locks on regions that contain it or lie inside it). mine:
// the agent holds it, or it was handed to the agent and waits to be taken.
enum class LockTurn { waiting, mine, free };
LockTurn lock_turn(Repo& repo, const std::string& target, const std::string& name);

// A write was refused and nothing was stored. what() is the whole instruction
// for the agent: why, how long to wait if someone else holds the lock, and how
// to get a key and text it can write with.
struct WriteRefused : std::runtime_error {
  std::string reason;          // locked | not_locked | stale_key | original_changed
  long long wait_seconds = 0;  // locked: how soon to look again (the first step of the queue's schedule)
  WriteRefused(std::string reason, long long wait_seconds, const std::string& message);
};

// The gate every write goes through. Throws WriteRefused unless key is the key
// of a lock the current agent holds on target, or on a definition or file that
// contains it. Returns that lock.
LockInfo require_lock_key(Repo& repo, const std::string& target, const std::string& name, const std::string& key);

// What an agent that found a lock taken is told.
struct LockWait {
  std::string name;                // what it wanted to lock
  LockInfo held;                   // the lock in the way
  long long request = 0;           // its place in the queue: the lock request's id
  int position = 1;                // 1 = next to get the lock
  int ahead = 0;                   // requests in front of it
  int tries = 0;                   // next in line: times it has asked behind this same hold (1 = the first)
  long long held_seconds_left = 0; // on the lock in the way
  long long estimate_seconds = 0;  // held_seconds_left + one lock period for each request ahead
  long long retest_in = 0;         // how long to wait before trying again (see below)
  long long told = 0;              // what the schedule gave, before the longest single delay capped it
  long long claim_seconds = 0;     // how long it has to take the lock once it is handed over
  bool watches = false;            // the delay looks at the lock, and takes it when it is handed over
  std::string command;             // delay_command(repo, retest_in, what it waits for)
  // The instruction for the agent; retry is what to do when the delay returns.
  std::string instructions(const std::string& retry) const;
  nlohmann::json to_json() const;
};
// Queues the current agent for the lock on target (asking again keeps its
// place) and says when to look again. That is not the whole of what is left on
// the lock in the way, since a holder lets go when its change is in:
//   next in line   after [locks] retry_seconds (30; a quarter of the window
//                  for a layout lock), then twice as long each time it asks
//                  again while the same hold is in its way - 30 s, 1 min,
//                  2 min ... - and never past the end of that lock
//   further back   when the lock in the way has run its time, plus a few
//                  seconds picked at random, so waiting agents do not all ask
//                  at the same moment
// The count is kept where the locks are (Coordination::wait_for_lock). Also
// worked out: the longest the wait can be in all - what is left on the lock, a
// lock is never extended, plus one lock period for every request in front and
// the time each has to take it. One delay is never longer than [locks]
// max_delay seconds (default 240: a shell tool call does not run much longer);
// the agent tries again and is given the rest. A lock handed to the agent
// waits for it until the moment it was told to look again, and claim_seconds
// at least; after that it passes on. A delay that watches the lock takes it.
// Throws if the lock was released meanwhile: take it instead.
LockWait queue_for_lock(Repo& repo, const std::string& target, const std::string& name, const LockInfo& held);

}  // namespace hs
