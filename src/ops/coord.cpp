#include "ops/coord.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <random>
#include <set>
#include <stdexcept>
#include <thread>

#include "core/util.h"
#include "ops/owed.h"
#include "ops/reqs.h"
#include "ops/sync.h"

namespace hs {

using json = nlohmann::json;

long long LockTimes::window(const std::string& target) const {
  if (is_layout_lock(target)) return std::max(5, layout_seconds);
  return 60LL * std::max(1, minutes);
}

long long LockTimes::first_retry(const std::string& target) const {
  long long usual = std::max(1, retry_seconds);
  // A layout lock is held for moments: a quarter of its window, at least 5 seconds.
  if (is_layout_lock(target)) return std::min(usual, std::max(5LL, window(target) / 4));
  return usual;
}

long long LockTimes::claim(const std::string& target) const {
  long long usual = std::max(1, claim_seconds);
  return is_layout_lock(target) ? std::min(usual, window(target)) : usual;
}

long long LockTimes::offer_grace(const std::string& target) const {
  return is_layout_lock(target) ? first_retry(target) : 30;
}

long long lock_retest_seconds(const LockTimes& t, const LockRec& held, int ahead, int tries, long long jitter) {
  long long left = std::max(1LL, held.expires - now_seconds());
  if (ahead > 0) return left + std::max(0LL, jitter);
  long long step = t.first_retry(held.target) << std::clamp(tries - 1, 0, 20);
  return std::max(1LL, std::min(step, left));
}

long long lock_retest_jitter(const LockTimes& t, const LockRec& held) {
  static thread_local std::mt19937 rng{std::random_device{}()};
  long long most = std::clamp(t.window(held.target) / 10, 5LL, 30LL);
  return 1 + (long long)(rng() % (unsigned long long)most);
}

json LockQueue::to_json() const {
  return {{"request", request.to_json()}, {"ahead", ahead}, {"tries", tries}, {"held", held.to_json()},
          {"retest_in", retest_in},
          {"times", {{"minutes", times.minutes}, {"claim_seconds", times.claim_seconds},
                     {"layout_seconds", times.layout_seconds}, {"retry_seconds", times.retry_seconds}}}};
}

LockQueue LockQueue::from_json(const json& j) {
  LockQueue q;
  q.request = Request::from_json(j.at("request"));
  q.ahead = j.value("ahead", 0);
  q.tries = j.value("tries", 0);
  q.held = LockRec::from_json(j.at("held"));
  q.retest_in = j.value("retest_in", 0LL);
  json t = j.value("times", json::object());
  q.times.minutes = t.value("minutes", q.times.minutes);
  q.times.claim_seconds = t.value("claim_seconds", q.times.claim_seconds);
  q.times.layout_seconds = t.value("layout_seconds", q.times.layout_seconds);
  q.times.retry_seconds = t.value("retry_seconds", q.times.retry_seconds);
  return q;
}

// The requests in front of mine for the same region, or one that overlaps it:
// the queue is served highest priority first, then oldest, the order of all.
static int requests_ahead(const std::vector<Request>& all, const Request& mine) {
  int ahead = 0;
  for (auto& o : all) {
    if (o.id == mine.id) break;
    if (!o.is_open() || o.requester == mine.requester) continue;
    if (o.target == mine.target || checkout_names_overlap(o.name, mine.name)) ++ahead;
  }
  return ahead;
}

LockQueue Coordination::wait_for_lock(const Request& in) {
  LockQueue q;
  Request r = in;
  r.kind = "lock";
  q.request = add_request(r);
  q.ahead = requests_ahead(requests(RequestFilter{}), q.request);
  bool found = false;
  for (auto& l : locks())
    if (l.holder != r.requester && (l.target == r.target || checkout_names_overlap(l.name, r.name))) {
      q.held = l, found = true;
      break;
    }
  if (!found) throw std::runtime_error(r.name + " is not locked: lock it and make the change yourself");
  q.times = lock_times();
  q.tries = q.ahead == 0 ? 1 : 0;
  q.retest_in = lock_retest_seconds(q.times, q.held, q.ahead, q.tries, lock_retest_jitter(q.times, q.held));
  return q;
}

std::vector<Event> Coordination::events_wait(const std::string& agent, long long after, int limit, int wait_seconds) {
  auto until = std::chrono::steady_clock::now() + std::chrono::seconds(wait_seconds);
  for (;;) {
    auto out = events(agent, after, limit);
    if (!out.empty() || std::chrono::steady_clock::now() >= until) return out;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
}

json Coordination::requirements(const json&) { throw std::runtime_error("unknown coordination call req"); }
json Coordination::owed(const json&) { throw std::runtime_error("unknown coordination call owed"); }

int default_priority(const std::string& kind) {
  if (kind == "bug") return 2;
  if (kind == "chore") return 0;
  return 1;
}

// ---- JSON forms (the hub protocol) -------------------------------------------

json LockRec::to_json() const {
  return {{"target", target}, {"name", name}, {"holder", holder}, {"work", work}, {"acquired", acquired},
          {"expires", expires}, {"waiting", waiting}};
}
LockRec LockRec::from_json(const json& j) {
  return {j.value("target", ""), j.value("name", ""), j.value("holder", ""), j.value("work", ""),
          j.value("acquired", 0LL), j.value("expires", 0LL), j.value("waiting", 0)};
}

json WorkItem::to_json() const {
  return {{"id", id}, {"kind", kind}, {"title", title}, {"owner", owner}, {"link", link}, {"status", status},
          {"priority", priority}, {"created", created}, {"closed", closed}};
}
WorkItem WorkItem::from_json(const json& j) {
  WorkItem w;
  w.id = j.value("id", "");
  w.kind = j.value("kind", "");
  w.title = j.value("title", "");
  w.owner = j.value("owner", "");
  w.link = j.value("link", "");
  w.status = j.value("status", "");
  w.priority = j.value("priority", -1);
  w.created = j.value("created", 0LL);
  w.closed = j.value("closed", 0LL);
  return w;
}

json Request::to_json() const {
  return {{"id", id}, {"kind", kind}, {"target", target}, {"name", name}, {"requester", requester},
          {"requester_work", requester_work}, {"holder", holder}, {"holder_work", holder_work}, {"text", text},
          {"test_file", test_file}, {"test_code", test_code}, {"status", status}, {"commit", commit}, {"note", note},
          {"priority", priority}, {"created", created}, {"updated", updated}, {"context", context}};
}
Request Request::from_json(const json& j) {
  Request r;
  r.id = j.value("id", 0LL);
  r.kind = j.value("kind", "change");
  r.target = j.value("target", "");
  r.name = j.value("name", "");
  r.requester = j.value("requester", "");
  r.requester_work = j.value("requester_work", "");
  r.holder = j.value("holder", "");
  r.holder_work = j.value("holder_work", "");
  r.text = j.value("text", "");
  r.test_file = j.value("test_file", "");
  r.test_code = j.value("test_code", "");
  r.status = j.value("status", "open");
  r.commit = j.value("commit", "");
  r.note = j.value("note", "");
  r.priority = j.value("priority", -1);
  if (j.contains("context") && j["context"].is_object()) r.context = j["context"];
  r.created = j.value("created", 0LL);
  r.updated = j.value("updated", 0LL);
  return r;
}

json Event::to_json() const {
  return {{"seq", seq}, {"agent", agent}, {"work", work}, {"kind", kind}, {"data", data}, {"time", time}};
}
Event Event::from_json(const json& j) {
  return {j.value("seq", 0LL), j.value("agent", ""), j.value("work", ""), j.value("kind", ""),
          j.value("data", json::object()), j.value("time", 0LL)};
}

json Subscription::to_json() const { return {{"id", id}, {"agent", agent}, {"url", url}, {"after", after}}; }
Subscription Subscription::from_json(const json& j) {
  return {j.value("id", 0LL), j.value("agent", ""), j.value("url", ""), j.value("after", 0LL)};
}

json RequestFilter::to_json() const {
  return {{"agent", agent}, {"role", role}, {"target", target}, {"open_only", open_only}};
}
RequestFilter RequestFilter::from_json(const json& j) {
  return {j.value("agent", ""), j.value("role", ""), j.value("target", ""), j.value("open_only", true)};
}

namespace {

// ---- SQL implementation --------------------------------------------------------

const char* kRequestCols =
    "id, kind, target, name, requester, requester_work, holder, holder_work, text, test_file, test_code, "
    "status, commit_hash, note, priority, created, updated, context";

Request read_request(Stmt& st) {
  Request r;
  r.id = st.integer(0);
  r.kind = st.text(1);
  r.target = st.text(2);
  r.name = st.text(3);
  r.requester = st.text(4);
  r.requester_work = st.text(5);
  r.holder = st.text(6);
  r.holder_work = st.text(7);
  r.text = st.text(8);
  r.test_file = st.text(9);
  r.test_code = st.text(10);
  r.status = st.text(11);
  r.commit = st.text(12);
  r.note = st.text(13);
  r.priority = (int)st.integer(14);
  r.created = st.integer(15);
  r.updated = st.integer(16);
  try {
    r.context = json::parse(st.text(17));
  } catch (...) {
  }
  if (!r.context.is_object()) r.context = json::object();
  return r;
}

WorkItem read_work(Stmt& st) {
  WorkItem w;
  w.id = st.text(0);
  w.kind = st.text(1);
  w.title = st.text(2);
  w.owner = st.text(3);
  w.priority = (int)st.integer(4);
  w.link = st.text(5);
  w.status = st.text(6);
  w.created = st.integer(7);
  w.closed = st.integer(8);
  return w;
}

class SqlCoordination : public Coordination {
 public:
  SqlCoordination(Store& s, std::function<LockTimes()> times) : s_(s), times_(std::move(times)) {}

  LockTimes lock_times() override {
    LockTimes t = times_ ? times_() : LockTimes{};
    if (t.minutes <= 0) t.minutes = LockTimes{}.minutes;
    if (t.claim_seconds <= 0) t.claim_seconds = LockTimes{}.claim_seconds;
    if (t.layout_seconds <= 0) t.layout_seconds = LockTimes{}.layout_seconds;
    if (t.retry_seconds <= 0) t.retry_seconds = LockTimes{}.retry_seconds;
    return t;
  }

  std::vector<LockRec> locks() override {
    sweep();
    Stmt st(s_.db(), "SELECT target, name, holder, work, acquired, expires FROM lock WHERE expires > ? ORDER BY name");
    st.bind(1, now_seconds());
    std::vector<LockRec> out;
    while (st.step()) out.push_back({st.text(0), st.text(1), st.text(2), st.text(3), st.integer(4), st.integer(5)});
    for (auto& l : out) l.waiting = waiting_for(l.target, l.name, l.holder);
    return out;
  }

  std::optional<LockRec> acquire(const LockRec& l) override {
    std::optional<LockRec> blocked;
    s_.transaction([&] {
      sweep();
      if (auto cur = conflicting_lock(l.target,l.name,l.holder); cur) {
        blocked = cur;
        return;
      }
      long long now = now_seconds();
      // One window from the moment it is taken, by this store's clock. A lock
      // its holder already has keeps the end it was given: nothing extends
      // it. One handed over from the queue and not yet taken (acquired = 0)
      // is taken by this, and its window starts now.
      // The window is that of what is locked: a file's layout has a short one.
      long long until = now + lock_times().window(l.target);
      if (auto cur = lock_on(l.target); cur && cur->holder == l.holder && cur->acquired != 0) until = cur->expires;
      Stmt up(s_.db(),
              "INSERT INTO lock(target, name, holder, acquired, expires, work) VALUES (?, ?, ?, ?, ?, ?) "
              "ON CONFLICT(target) DO UPDATE SET name = excluded.name, holder = excluded.holder, "
              "acquired = CASE WHEN lock.acquired = 0 THEN excluded.acquired ELSE lock.acquired END, "
              "expires = excluded.expires, work = excluded.work, origin = ''");
      up.bind(1, l.target).bind(2, l.name).bind(3, l.holder).bind(4, now).bind(5, until).bind(6, l.work).run();
    });
    return blocked;
  }

  bool release(const std::string& target, const std::string& holder, bool force) override {
    bool done = false;
    s_.transaction([&] {
      Stmt st(s_.db(), force ? "DELETE FROM lock WHERE target = ?" : "DELETE FROM lock WHERE target = ? AND holder = ?");
      st.bind(1, target);
      if (!force) st.bind(2, holder);
      st.run();
      done = changes() > 0;
      if (done) hand_over(target);
    });
    return done;
  }

  void sync_locks(const std::string& holder, const std::vector<LockRec>& keep) override {
    s_.transaction([&] {
      std::set<std::string> kept;
      for (auto& l : keep) kept.insert(l.target);
      for (auto& l : locks())
        if (l.holder == holder && !kept.count(l.target)) release(l.target, holder, false);
      for (auto& l : keep) {
        LockRec r = l;
        r.holder = holder;
        // One this holder no longer has here (it ran out, or was never taken
        // here) is a new hold: a new window, and a new key. One it still has
        // keeps its end. One handed to it from the queue is taken only by
        // asking for it.
        auto cur = lock_on(r.target);
        if (cur && cur->holder == holder && cur->acquired == 0) continue;
        acquire(r);  // a lock someone else took meanwhile stays theirs
      }
    });
  }

  WorkItem put_work(const WorkItem& in) override {
    if (in.id.empty()) throw std::runtime_error("a work item needs an id (e.g. FEAT-12 or BUG-7)");
    WorkItem w;
    s_.transaction([&] {
      auto cur = work(in.id);
      long long now = now_seconds();
      if (!cur) {
        w = in;
        if (w.kind.empty()) w.kind = "feature";
        if (w.kind != "feature" && w.kind != "bug" && w.kind != "chore")
          throw std::runtime_error("work item kind must be feature, bug or chore");
        if (w.priority < 0) w.priority = default_priority(w.kind);
        if (w.status.empty()) w.status = "open";
        w.created = now;
        Stmt st(s_.db(),
                "INSERT INTO work_item(id, kind, title, owner, priority, link, status, created, closed) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 0)");
        st.bind(1, w.id).bind(2, w.kind).bind(3, w.title).bind(4, w.owner).bind(5, (long long)w.priority)
            .bind(6, w.link).bind(7, w.status).bind(8, now).run();
        return;
      }
      w = *cur;
      if (!in.kind.empty()) w.kind = in.kind;
      if (!in.title.empty()) w.title = in.title;
      if (!in.owner.empty()) w.owner = in.owner;
      if (!in.link.empty()) w.link = in.link;
      if (in.priority >= 0) w.priority = in.priority;
      if (!in.status.empty() && in.status != w.status) {
        w.status = in.status;
        w.closed = w.status == "open" ? 0 : now;
      }
      Stmt st(s_.db(),
              "UPDATE work_item SET kind = ?, title = ?, owner = ?, priority = ?, link = ?, status = ?, closed = ? "
              "WHERE id = ?");
      st.bind(1, w.kind).bind(2, w.title).bind(3, w.owner).bind(4, (long long)w.priority).bind(5, w.link)
          .bind(6, w.status).bind(7, w.closed).bind(8, w.id).run();
    });
    return w;
  }

  std::optional<WorkItem> work(const std::string& id) override {
    Stmt st(s_.db(), "SELECT id, kind, title, owner, priority, link, status, created, closed FROM work_item WHERE id = ?");
    st.bind(1, id);
    if (!st.step()) return std::nullopt;
    return read_work(st);
  }

  std::vector<WorkItem> works(bool include_closed) override {
    Stmt st(s_.db(), include_closed
                         ? "SELECT id, kind, title, owner, priority, link, status, created, closed FROM work_item "
                           "ORDER BY status = 'open' DESC, priority DESC, created"
                         : "SELECT id, kind, title, owner, priority, link, status, created, closed FROM work_item "
                           "WHERE status = 'open' ORDER BY priority DESC, created");
    std::vector<WorkItem> out;
    while (st.step()) out.push_back(read_work(st));
    return out;
  }

  Request add_request(const Request& in) override {
    if (in.kind != "change" && in.kind != "lock") throw std::runtime_error("request kind must be change or lock");
    if (in.requester.empty() || in.target.empty()) throw std::runtime_error("request needs a requester and a target");
    if (in.kind == "change" && trim(in.text).empty())
      throw std::runtime_error("a change request needs a description of the change you need");
    Request r = in;
    s_.transaction([&] {
      sweep();
      auto l = conflicting_lock(r.target,r.name,r.requester);
      if (!l) throw std::runtime_error(r.name + " is not locked: lock it and make the change yourself");
      if (l->holder == r.requester) throw std::runtime_error("you hold the lock on " + r.name + " yourself");
      // One open request per requester, definition and kind: a repeat updates it.
      {
        Stmt st(s_.db(), (std::string("SELECT ") + kRequestCols +
                          " FROM request WHERE target = ? AND requester = ? AND kind = ? AND status IN ('open','accepted')")
                             .c_str());
        st.bind(1, r.target).bind(2, r.requester).bind(3, r.kind);
        if (st.step()) {
          Request cur = read_request(st);
          if (r.text.empty() && r.test_code.empty() && r.context.empty()) {
            r = cur;  // asked again with nothing new (a queued agent trying again): it keeps its place
            return;
          }
          if (!r.text.empty()) cur.text = r.text;
          if (!r.test_code.empty()) cur.test_code = r.test_code, cur.test_file = r.test_file;
          if (!r.context.empty()) cur.context = r.context;
          cur.updated = now_seconds();
          Stmt up(s_.db(),
                  "UPDATE request SET text = ?, test_file = ?, test_code = ?, context = ?, updated = ? WHERE id = ?");
          up.bind(1, cur.text).bind(2, cur.test_file).bind(3, cur.test_code).bind(4, cur.context.dump())
              .bind(5, cur.updated).bind(6, cur.id).run();
          r = cur;
          emit(cur.holder, cur.holder_work, "request_updated", {{"request", cur.to_json()}});
          return;
        }
      }
      r.holder = l->holder;
      r.holder_work = l->work;
      if (r.priority < 0) {
        auto w = r.requester_work.empty() ? std::nullopt : work(r.requester_work);
        r.priority = w ? w->priority : 1;
      }
      r.status = "open";
      r.commit.clear();
      r.created = r.updated = now_seconds();
      insert_request(r);
      json news = {{"request", r.to_json()}};
      if (r.kind == "lock") news["lock_expires"] = l->expires;  // when the lock passes on, at the latest
      emit(r.holder, r.holder_work, "request_new", news);
    });
    return r;
  }

  LockQueue wait_for_lock(const Request& in) override {
    LockQueue q;
    s_.transaction([&] {
      Request r = in;
      r.kind = "lock";
      q.request = add_request(r);  // throws when nothing is in the way
      auto held = conflicting_lock(q.request.target, q.request.name, q.request.requester);
      if (!held) throw std::runtime_error(q.request.name + " is not locked: lock it and make the change yourself");
      q.held = *held;
      q.ahead = requests_ahead(requests(RequestFilter{}), q.request);
      q.times = lock_times();
      long long now = now_seconds();
      // The hold in the way: a lock taken again later, or by someone else, is another.
      std::string hold = held->target + "\n" + held->holder + "\n" + std::to_string(held->acquired);
      {
        Stmt gone(s_.db(), "DELETE FROM lock_wait WHERE request NOT IN "
                           "(SELECT id FROM request WHERE status IN ('open','accepted'))");
        gone.run();
      }
      if (q.ahead == 0) {
        q.tries = 1;
        Stmt was(s_.db(), "SELECT hold, tries FROM lock_wait WHERE request = ?");
        was.bind(1, q.request.id);
        if (was.step() && was.text(0) == hold && was.integer(1) > 0)
          q.tries = (int)std::min(was.integer(1) + 1, 30LL);
      }
      q.retest_in = lock_retest_seconds(q.times, q.held, q.ahead, q.tries, lock_retest_jitter(q.times, q.held));
      Stmt up(s_.db(), "INSERT INTO lock_wait(request, hold, tries, asked, until) VALUES (?, ?, ?, ?, ?) "
                       "ON CONFLICT(request) DO UPDATE SET hold = excluded.hold, tries = excluded.tries, "
                       "asked = excluded.asked, until = excluded.until");
      up.bind(1, q.request.id).bind(2, hold).bind(3, (long long)q.tries).bind(4, now).bind(5, now + q.retest_in).run();
    });
    return q;
  }

  std::optional<Request> request(long long id) override {
    Stmt st(s_.db(), (std::string("SELECT ") + kRequestCols + " FROM request WHERE id = ?").c_str());
    st.bind(1, id);
    if (!st.step()) return std::nullopt;
    return read_request(st);
  }

  std::vector<Request> requests(const RequestFilter& f) override {
    sweep();
    std::string sql = std::string("SELECT ") + kRequestCols + " FROM request WHERE 1";
    if (f.open_only) sql += " AND status IN ('open','accepted','resolved')";
    if (!f.target.empty()) sql += " AND target = ?1";
    if (!f.agent.empty()) {
      if (f.role == "holder") sql += " AND holder = ?2";
      else if (f.role == "requester") sql += " AND requester = ?2";
      else sql += " AND (holder = ?2 OR requester = ?2)";
    }
    sql += " ORDER BY priority DESC, id LIMIT 500";
    Stmt st(s_.db(), sql.c_str());
    if (!f.target.empty()) st.bind(1, f.target);
    if (!f.agent.empty()) st.bind(2, f.agent);
    std::vector<Request> out;
    while (st.step()) out.push_back(read_request(st));
    return out;
  }

  Request update_request(long long id, const std::string& action, const std::string& actor, const std::string& note,
                         const std::string& commit) override {
    Request r;
    s_.transaction([&] {
      auto cur = request(id);
      if (!cur) throw std::runtime_error("no request R-" + std::to_string(id));
      r = *cur;
      auto need_open = [&] {
        if (!r.is_open()) throw std::runtime_error("request R-" + std::to_string(id) + " is already " + r.status);
      };
      auto need_holder = [&] {
        if (actor != r.holder)
          throw std::runtime_error("request R-" + std::to_string(id) + " is for " + r.holder + ", not " + actor);
      };
      if (action == "accept") {
        need_open(), need_holder();
        set_status(r, "accepted", note, "");
        emit(r.requester, r.requester_work, "request_accepted", {{"request", r.to_json()}});
      } else if (action == "decline") {
        need_open(), need_holder();
        set_status(r, "declined", note, "");
        // The requester still needs the definition: queue it for the lock.
        Request q = r;
        q.kind = "lock";
        q.status = "open";
        q.note.clear();
        q.created = q.updated = now_seconds();
        bool queued = false;
        if (lock_on(r.target)) {
          insert_request(q);
          queued = true;
        }
        emit(r.requester, r.requester_work, "request_declined",
             {{"request", r.to_json()}, {"queued_for_lock", queued ? json(q.id) : json(nullptr)}});
        if (!queued) hand_over(r.target);
      } else if (action == "resolve") {
        need_open(), need_holder();
        if (commit.empty()) throw std::runtime_error("resolving a request needs the commit that made the change");
        set_status(r, "resolved", note, commit);
      } else if (action == "cancel") {
        need_open();
        if (actor != r.requester)
          throw std::runtime_error("only " + r.requester + " can cancel request R-" + std::to_string(id));
        set_status(r, "cancelled", note, "");
        emit(r.holder, r.holder_work, "request_cancelled", {{"request", r.to_json()}});
      } else {
        throw std::runtime_error("unknown request action " + action + " (accept, decline, resolve, cancel)");
      }
    });
    return r;
  }

  int land(const std::vector<std::string>& commits, const std::string& verified = "") override {
    int n = 0;
    if (commits.empty()) return 0;
    s_.transaction([&] {
      std::set<std::string> set(commits.begin(), commits.end());
      std::vector<Request> resolved;
      {
        Stmt st(s_.db(), (std::string("SELECT ") + kRequestCols + " FROM request WHERE status = 'resolved'").c_str());
        while (st.step()) resolved.push_back(read_request(st));
      }
      for (auto& r : resolved) {
        if (!set.count(r.commit)) continue;
        std::string resolved_in = r.commit, done_in = verified.empty() ? r.commit : verified;
        set_status(r, "done", r.note, done_in);
        emit(r.requester, r.requester_work, "request_done",
             {{"request", r.to_json()}, {"commit", done_in}, {"resolved_in", resolved_in}});
        ++n;
      }
      // Requirements whose commits these are have landed.
      json list = json::array();
      for (auto& c : commits) list.push_back(c);
      requirements({{"op", "land"}, {"commits", list}});
    });
    return n;
  }

  json requirements(const json& call) override {
    LockTimes t = lock_times();
    return requirements_call(s_, ReqSettings{t.requirements, t.requirement_minutes, t.requirement_evaluator}, call);
  }

  json owed(const json& call) override { return owed_call(s_, call); }

  std::vector<Event> events(const std::string& agent, long long after, int limit) override {
    sweep();
    Stmt st(s_.db(),
            "SELECT seq, agent, work, kind, data, time FROM event WHERE seq > ? AND (agent = ? OR "
            "(work <> '' AND work IN (SELECT id FROM work_item WHERE owner = ?))) ORDER BY seq LIMIT ?");
    st.bind(1, after).bind(2, agent).bind(3, agent).bind(4, (long long)(limit > 0 ? limit : 100));
    std::vector<Event> out;
    while (st.step()) {
      Event e{st.integer(0), st.text(1), st.text(2), st.text(3), json::object(), st.integer(5)};
      try {
        e.data = json::parse(st.text(4));
      } catch (...) {
      }
      out.push_back(e);
    }
    return out;
  }

  long long last_event() override {
    Stmt st(s_.db(), "SELECT COALESCE(MAX(seq), 0) FROM event");
    return st.step() ? st.integer(0) : 0;
  }

  Subscription subscribe(const std::string& agent, const std::string& url) override {
    if (!starts_with(url, "http://") && !starts_with(url, "https://"))
      throw std::runtime_error("a subscription URL must start with http:// or https://");
    Subscription sub;
    s_.transaction([&] {
      long long last = last_event();
      Stmt st(s_.db(), "INSERT OR IGNORE INTO subscription(agent, url, after, created) VALUES (?, ?, ?, ?)");
      st.bind(1, agent).bind(2, url).bind(3, last).bind(4, now_seconds()).run();
      Stmt q(s_.db(), "SELECT id, agent, url, after FROM subscription WHERE agent = ? AND url = ?");
      q.bind(1, agent).bind(2, url);
      if (q.step()) sub = {q.integer(0), q.text(1), q.text(2), q.integer(3)};
    });
    return sub;
  }

  bool unsubscribe(const std::string& agent, const std::string& url) override {
    Stmt st(s_.db(), "DELETE FROM subscription WHERE agent = ? AND url = ?");
    st.bind(1, agent).bind(2, url).run();
    return changes() > 0;
  }

  std::vector<Subscription> subscriptions() override {
    Stmt st(s_.db(), "SELECT id, agent, url, after FROM subscription ORDER BY id");
    std::vector<Subscription> out;
    while (st.step()) out.push_back({st.integer(0), st.text(1), st.text(2), st.integer(3)});
    return out;
  }

  void set_subscription_cursor(long long id, long long after) override {
    Stmt st(s_.db(), "UPDATE subscription SET after = ? WHERE id = ? AND after < ?");
    st.bind(1, after).bind(2, id).bind(3, after).run();
  }

 private:
  int changes() { return sqlite3_changes(s_.db()); }

  std::optional<LockRec> lock_on(const std::string& target) {
    Stmt st(s_.db(), "SELECT target, name, holder, work, acquired, expires FROM lock WHERE target = ? AND expires > ?");
    st.bind(1, target).bind(2, now_seconds());
    if (!st.step()) return std::nullopt;
    return LockRec{st.text(0), st.text(1), st.text(2), st.text(3), st.integer(4), st.integer(5)};
  }

  // Other agents queued for the lock on target: a lock request on it, or on a
  // region that overlaps it.
  int waiting_for(const std::string& target, const std::string& name, const std::string& holder) {
    Stmt st(s_.db(), "SELECT target, name FROM request WHERE kind = 'lock' AND status IN ('open','accepted') "
                     "AND requester != ?");
    st.bind(1, holder);
    int n = 0;
    while (st.step())
      if (st.text(0) == target || checkout_names_overlap(st.text(1), name)) ++n;
    return n;
  }

  std::optional<LockRec> conflicting_lock(const std::string& target,const std::string& name,const std::string& holder) {
    Stmt st(s_.db(),"SELECT target,name,holder,work,acquired,expires FROM lock WHERE expires > ? AND holder != ?");
    st.bind(1,now_seconds()).bind(2,holder);
    while(st.step()) {
      LockRec l{st.text(0),st.text(1),st.text(2),st.text(3),st.integer(4),st.integer(5)};
      if(l.target==target || checkout_names_overlap(l.name,name))return l;
    }
    return std::nullopt;
  }

  void insert_request(Request& r) {
    Stmt st(s_.db(),
            "INSERT INTO request(kind, target, name, requester, requester_work, holder, holder_work, text, test_file, "
            "test_code, status, commit_hash, note, priority, created, updated, context) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    st.bind(1, r.kind).bind(2, r.target).bind(3, r.name).bind(4, r.requester).bind(5, r.requester_work)
        .bind(6, r.holder).bind(7, r.holder_work).bind(8, r.text).bind(9, r.test_file).bind(10, r.test_code)
        .bind(11, r.status).bind(12, r.commit).bind(13, r.note).bind(14, (long long)r.priority).bind(15, r.created)
        .bind(16, r.updated).bind(17, r.context.dump()).run();
    Stmt id(s_.db(), "SELECT last_insert_rowid()");
    if (id.step()) r.id = id.integer(0);
  }

  void set_status(Request& r, const std::string& status, const std::string& note, const std::string& commit) {
    r.status = status;
    if (!note.empty()) r.note = note;
    if (!commit.empty()) r.commit = commit;
    r.updated = now_seconds();
    Stmt st(s_.db(), "UPDATE request SET status = ?, note = ?, commit_hash = ?, updated = ? WHERE id = ?");
    st.bind(1, r.status).bind(2, r.note).bind(3, r.commit).bind(4, r.updated).bind(5, r.id).run();
  }

  void emit(const std::string& agent, const std::string& work, const std::string& kind, const json& data) {
    Stmt st(s_.db(), "INSERT INTO event(agent, work, kind, data, time) VALUES (?, ?, ?, ?, ?)");
    st.bind(1, agent).bind(2, work).bind(3, kind).bind(4, data.dump()).bind(5, now_seconds()).run();
  }

  void hand_over(const std::string& target) {
    (void)target;
    std::vector<Request> waiting;
    {
      Stmt st(s_.db(),(std::string("SELECT ")+kRequestCols+
        " FROM request WHERE status IN ('open','accepted') ORDER BY priority DESC,id").c_str());
      while(st.step())waiting.push_back(read_request(st));
    }
    for(auto& next:waiting) {
      if(!next.is_open()||lock_on(next.target)||conflicting_lock(next.target,next.name,next.requester))continue;
      long long now=now_seconds();
      LockTimes times=lock_times();
      long long claim=times.claim(next.target);
      // It waits for the agent at least until the moment the agent was told to
      // look again (wait_for_lock), and a little longer for the call to arrive.
      {
        Stmt told(s_.db(),"SELECT until FROM lock_wait WHERE request = ?");
        told.bind(1,next.id);
        if(told.step())claim=std::max(claim,told.integer(0)+times.offer_grace(next.target)-now);
      }
      Stmt up(s_.db(),"INSERT INTO lock(target,name,holder,acquired,expires,work) VALUES (?,?,?,?,?,?) "
        "ON CONFLICT(target) DO UPDATE SET name=excluded.name,holder=excluded.holder,"
        "acquired=excluded.acquired,expires=excluded.expires,work=excluded.work,origin=''");
      // An offer, not taken yet (acquired 0): the requester has the claim time
      // to take it, which starts its window; if it does not, the next in the
      // queue gets it.
      up.bind(1,next.target).bind(2,next.name).bind(3,next.requester).bind(4,0LL)
        .bind(5,now+claim).bind(6,next.requester_work).run();
      std::string previous=next.holder;
      set_status(next,next.kind=="lock"?"granted":"returned",
        next.kind=="lock"?"":previous+" released the lock without making the change","");
      emit(next.requester,next.requester_work,"lock_granted",
        {{"request",next.to_json()},
         {"lock",LockRec{next.target,next.name,next.requester,next.requester_work,0,now+claim}.to_json()},
         {"note","your turn: lock it now (hs_lock, or hs lock) to take it; its time starts when you do. If you "
                 "do not within "+std::to_string(claim)+" seconds it passes to the next in the queue"}});
      for(auto& r:waiting) {
        if(!r.is_open()||!(r.target==next.target||checkout_names_overlap(r.name,next.name)))continue;
        r.holder=next.requester;r.holder_work=next.requester_work;r.status="open";r.updated=now;
        Stmt st(s_.db(),"UPDATE request SET holder=?,holder_work=?,status='open',updated=? WHERE id=?");
        st.bind(1,r.holder).bind(2,r.holder_work).bind(3,now).bind(4,r.id).run();
        emit(r.holder,r.holder_work,"request_new",{{"request",r.to_json()},{"note","passed on from "+previous}});
      }
    }
  }

  void sweep() {
    Stmt expired(s_.db(),"SELECT 1 FROM lock WHERE expires <= ? LIMIT 1");
    expired.bind(1,now_seconds());
    if(!expired.step())return;
    s_.transaction([&] {
      Stmt del(s_.db(),"DELETE FROM lock WHERE expires <= ?");
      del.bind(1,now_seconds()).run();
      hand_over("");
    });
  }

  Store& s_;
  std::function<LockTimes()> times_;  // see lock_times
};

// ---- Hub implementation: every call is one hub request -----------------------

class HubCoordination : public Coordination {
 public:
  HubCoordination(HubTransport& t, std::unique_ptr<HubTransport> owned) : t_(t), owned_(std::move(owned)) {}

  std::vector<LockRec> locks() override {
    std::vector<LockRec> out;
    json res = call("locks", {});
    for (auto& l : res["locks"]) out.push_back(LockRec::from_json(l));
    return out;
  }
  std::optional<LockRec> acquire(const LockRec& l) override {
    json r = call("acquire", {{"lock", l.to_json()}});
    if (r.contains("blocked") && !r["blocked"].is_null()) return LockRec::from_json(r["blocked"]);
    return std::nullopt;
  }
  bool release(const std::string& target, const std::string& holder, bool force) override {
    return call("release", {{"target", target}, {"holder", holder}, {"force", force}}).value("released", false);
  }
  void sync_locks(const std::string& holder, const std::vector<LockRec>& keep) override {
    json k = json::array();
    for (auto& l : keep) k.push_back(l.to_json());
    call("sync_locks", {{"holder", holder}, {"keep", k}});
  }
  LockTimes lock_times() override {
    LockTimes t;
    try {
      json r = call("lock_times", {});
      t.minutes = r.value("minutes", t.minutes);
      t.claim_seconds = r.value("claim_seconds", t.claim_seconds);
      t.layout_seconds = r.value("layout_seconds", t.layout_seconds);
      t.retry_seconds = r.value("retry_seconds", t.retry_seconds);
    } catch (std::exception&) {
      // a hub that does not say (an older one), or one that can't be reached: the usual times
    }
    return t;
  }
  WorkItem put_work(const WorkItem& w) override { return WorkItem::from_json(call("put_work", {{"work", w.to_json()}})["work"]); }
  std::optional<WorkItem> work(const std::string& id) override {
    json r = call("work", {{"id", id}});
    if (r["work"].is_null()) return std::nullopt;
    return WorkItem::from_json(r["work"]);
  }
  std::vector<WorkItem> works(bool include_closed) override {
    std::vector<WorkItem> out;
    json res = call("works", {{"include_closed", include_closed}});
    for (auto& w : res["works"]) out.push_back(WorkItem::from_json(w));
    return out;
  }
  Request add_request(const Request& r) override {
    return Request::from_json(call("add_request", {{"request", r.to_json()}})["request"]);
  }
  LockQueue wait_for_lock(const Request& r) override {
    json res;
    try {
      res = call("wait_for_lock", {{"request", r.to_json()}});
    } catch (std::exception& e) {
      // A hub from before this call: the queue as it keeps it, and the first step.
      if (std::string(e.what()).find("unknown coordination call") == std::string::npos) throw;
      return Coordination::wait_for_lock(r);
    }
    return LockQueue::from_json(res);
  }
  std::optional<Request> request(long long id) override {
    json r = call("request", {{"id", id}});
    if (r["request"].is_null()) return std::nullopt;
    return Request::from_json(r["request"]);
  }
  std::vector<Request> requests(const RequestFilter& f) override {
    std::vector<Request> out;
    json res = call("requests", {{"filter", f.to_json()}});
    for (auto& r : res["requests"]) out.push_back(Request::from_json(r));
    return out;
  }
  Request update_request(long long id, const std::string& action, const std::string& actor, const std::string& note,
                         const std::string& commit) override {
    return Request::from_json(call("update_request", {{"id", id}, {"action", action}, {"actor", actor},
                                                      {"note", note}, {"commit", commit}})["request"]);
  }
  int land(const std::vector<std::string>&, const std::string& = "") override {
    // Only the hub decides what reached its branches (on push).
    return 0;
  }
  std::vector<Event> events(const std::string& agent, long long after, int limit) override {
    return events_wait(agent, after, limit, 0);
  }
  // The hub holds the request open until an event arrives or wait runs out.
  std::vector<Event> events_wait(const std::string& agent, long long after, int limit, int wait) override {
    std::vector<Event> out;
    json res = call("events", {{"agent", agent}, {"after", after}, {"limit", limit}, {"wait", wait}});
    for (auto& e : res["events"])
      out.push_back(Event::from_json(e));
    return out;
  }
  long long last_event() override { return call("last_event", {}).value("last", 0LL); }
  Subscription subscribe(const std::string& agent, const std::string& url) override {
    return Subscription::from_json(call("subscribe", {{"agent", agent}, {"url", url}})["subscription"]);
  }
  bool unsubscribe(const std::string& agent, const std::string& url) override {
    return call("unsubscribe", {{"agent", agent}, {"url", url}}).value("removed", false);
  }
  std::vector<Subscription> subscriptions() override {
    std::vector<Subscription> out;
    json res = call("subscriptions", {});
    for (auto& s : res["subscriptions"]) out.push_back(Subscription::from_json(s));
    return out;
  }
  void set_subscription_cursor(long long, long long) override {
    throw std::runtime_error("subscription cursors are kept by the hub");
  }
  json requirements(const json& q) override { return call("req", q); }
  json owed(const json& q) override { return call("owed", q); }

 private:
  json call(const std::string& method, json args) {
    args["method"] = method;
    return t_.call("coord", args);
  }
  HubTransport& t_;
  std::unique_ptr<HubTransport> owned_;
};

}  // namespace

std::unique_ptr<Coordination> sql_coordination(Store& s, int lock_minutes, int claim_seconds) {
  return std::make_unique<SqlCoordination>(s, [=] {
    LockTimes t;
    t.minutes = lock_minutes, t.claim_seconds = claim_seconds;
    return t;
  });
}

std::unique_ptr<Coordination> sql_coordination(Store& s, const LockTimes& times) {
  return std::make_unique<SqlCoordination>(s, [=] { return times; });
}

std::unique_ptr<Coordination> sql_coordination(Store& s, std::function<LockTimes()> times) {
  return std::make_unique<SqlCoordination>(s, std::move(times));
}

std::unique_ptr<Coordination> hub_coordination(HubTransport& t, std::unique_ptr<HubTransport> owned) {
  return std::make_unique<HubCoordination>(t, std::move(owned));
}

json coord_dispatch(Coordination& c, const json& q) {
  std::string m = q.value("method", "");
  if (m == "renew") {
    // From clients that still ask: a lock is not renewed. The holder's locks
    // as they are, so its own copy matches.
    std::string holder = q.at("holder");
    json mine = json::array();
    for (auto& l : c.locks()) if (l.holder == holder) mine.push_back(l.to_json());
    return {{"renewed",0},{"locks",mine}};
  }
  if (m == "lock_times") {
    LockTimes t = c.lock_times();
    return {{"minutes", t.minutes}, {"claim_seconds", t.claim_seconds}, {"layout_seconds", t.layout_seconds},
            {"retry_seconds", t.retry_seconds}};
  }
  if (m == "req") return c.requirements(q);
  if (m == "owed") return c.owed(q);
  if (m == "wait_for_lock") return c.wait_for_lock(Request::from_json(q.at("request"))).to_json();
  if (m == "locks") {
    json out = json::array();
    for (auto& l : c.locks()) out.push_back(l.to_json());
    return {{"locks", out}};
  }
  if (m == "acquire") {
    auto b = c.acquire(LockRec::from_json(q.at("lock")));
    return {{"blocked", b ? b->to_json() : json(nullptr)}};
  }
  if (m == "release") return {{"released", c.release(q.at("target"), q.value("holder", ""), q.value("force", false))}};
  if (m == "sync_locks") {
    std::vector<LockRec> keep;
    for (auto& l : q.value("keep", json::array())) keep.push_back(LockRec::from_json(l));
    c.sync_locks(q.at("holder"), keep);
    return {{"ok", true}};
  }
  if (m == "put_work") return {{"work", c.put_work(WorkItem::from_json(q.at("work"))).to_json()}};
  if (m == "work") {
    auto w = c.work(q.at("id"));
    return {{"work", w ? w->to_json() : json(nullptr)}};
  }
  if (m == "works") {
    json out = json::array();
    for (auto& w : c.works(q.value("include_closed", false))) out.push_back(w.to_json());
    return {{"works", out}};
  }
  if (m == "add_request") return {{"request", c.add_request(Request::from_json(q.at("request"))).to_json()}};
  if (m == "request") {
    auto r = c.request(q.at("id"));
    return {{"request", r ? r->to_json() : json(nullptr)}};
  }
  if (m == "requests") {
    json out = json::array();
    for (auto& r : c.requests(RequestFilter::from_json(q.value("filter", json::object())))) out.push_back(r.to_json());
    return {{"requests", out}};
  }
  if (m == "update_request")
    return {{"request", c.update_request(q.at("id"), q.at("action"), q.value("actor", ""), q.value("note", ""),
                                         q.value("commit", ""))
                            .to_json()}};
  if (m == "events") {
    json out = json::array();
    for (auto& e : c.events(q.at("agent"), q.value("after", 0LL), q.value("limit", 100))) out.push_back(e.to_json());
    return {{"events", out}};
  }
  if (m == "last_event") return {{"last", c.last_event()}};
  if (m == "subscribe") return {{"subscription", c.subscribe(q.at("agent"), q.at("url")).to_json()}};
  if (m == "unsubscribe") return {{"removed", c.unsubscribe(q.at("agent"), q.at("url"))}};
  if (m == "subscriptions") {
    json out = json::array();
    for (auto& s : c.subscriptions()) out.push_back(s.to_json());
    return {{"subscriptions", out}};
  }
  throw std::runtime_error("unknown coordination call " + m);
}

}  // namespace hs
