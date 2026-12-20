#include "ops/layout.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#include "core/util.h"
#include "ops/locks.h"
#include "ops/query.h"
#include "ops/reqs.h"
#include "ops/workrows.h"

namespace hs {

using json = nlohmann::json;

namespace {

std::string handle_of(const LayoutRow& r) {
  if (r.type == 't') return "text:" + r.id;
  if (r.type == 'f') return "frag:" + r.id;
  return r.qname;
}

// The row id a name stands for.
std::string row_id(Repo& repo, const std::string& name) {
  std::string n = trim(name);
  if (starts_with(n, "text:") || starts_with(n, "frag:")) return n.substr(5);
  IndexRow row = resolve_name(repo, n);
  return row.lineage.empty() ? "?" + row.qname : row.lineage;
}

// The first line of a text that says something, shortened.
std::string preview(const std::string& text) {
  for (auto& l : split_lines(text)) {
    std::string t = trim(l);
    if (t.empty()) continue;
    return t.size() > 72 ? t.substr(0, 69) + "..." : t;
  }
  return "";
}

bool inside(const std::string& name, const std::string& outer) {
  return name == outer || starts_with(name, outer + ".");
}

}  // namespace

json layout_of(Repo& repo, const std::string& file) {
  std::string path = file;
  std::replace(path.begin(), path.end(), '\\', '/');
  auto rows = work_rows_layout(repo, path);
  std::map<std::string, std::string> names;  // id -> handle
  for (auto& r : rows) names[r.id] = handle_of(r);
  json list = json::array();
  for (auto& r : rows) {
    json j = {{"block", handle_of(r)},
              {"type", r.type == 't' ? "text" : r.type == 'f' ? "fragment" : "definition"},
              {"depth", r.depth},
              {"in", r.container.empty() ? path : names[r.container]}};
    if (r.type == 'd') {
      j["kind"] = r.kind;
      j["name"] = r.name;
      j["holds"] = r.holds;
    }
    if (r.type != 'd' || r.holds == 0) {
      j["lines"] = count_lines(r.text);
      j["bytes"] = r.text.size();
      j["preview"] = preview(r.text);
    }
    list.push_back(std::move(j));
  }
  return {{"file", path}, {"rows", list}};
}

std::string layout_text(const json& layout) {
  std::string out = layout.value("file", "") + "\n";
  for (auto& r : layout["rows"]) {
    std::string line(2 + 2 * (size_t)r.value("depth", 0), ' ');
    line += r.value("block", "");
    std::string type = r.value("type", "");
    if (type == "definition") line += "  [" + r.value("kind", "") + "]";
    if (r.contains("lines")) {
      int n = r.value("lines", 0);
      line += "  " + std::to_string(n) + (n == 1 ? " line" : " lines");
      std::string p = r.value("preview", "");
      if (type != "definition") line += p.empty() ? "  (blank)" : "  | " + p;
    } else {
      size_t n = r.value("holds", (size_t)0);
      line += "  holds " + std::to_string(n) + (n == 1 ? " row" : " rows");
    }
    out += line + "\n";
  }
  return out;
}

std::string layout_path(const std::string& asked) {
  std::string path = trim(asked);
  if (is_layout_lock(path)) path = path.substr(7);
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

namespace {

// The queue answer for a mover or locker that found the layout held.
json layout_wait(Repo& repo, const std::string& file, const LockInfo& in_the_way, const std::string& retry) {
  LockWait wait = queue_for_lock(repo, layout_lock_target(file), layout_lock_name(file), in_the_way);
  json j = wait.to_json();
  j["file"] = file;
  j["next"] = wait.instructions(retry);
  return j;
}

// The current agent's hold on the layout of file: its layout lock, or its
// lock on the whole file (which has the layout too).
std::optional<LockInfo> my_layout_hold(const std::vector<LockInfo>& locks, const std::string& me,
                                       const std::string& file, const std::string& key) {
  std::optional<LockInfo> found;
  for (auto& l : locks) {
    if (l.holder != me || l.acquired == 0) continue;  // one handed over is not held until it is taken
    if (l.target != layout_lock_target(file) && l.target != "file:" + file) continue;
    if (!key.empty() && lock_key(l) == key) return l;
    if (!found || is_layout_lock(l.target)) found = l;
  }
  return found;
}

std::string relock_layout(const std::string& file) {
  return "lock it again (hs_lock {names: [\"" + layout_lock_target(file) + "\"]}, or hs lock " +
         layout_lock_target(file) + ") to get a new key and the layout as it is now, and plan your moves from that";
}

}  // namespace

json lock_layout(Repo& repo, const std::string& asked) {
  std::string file = layout_path(asked);
  json rows = layout_of(repo, file);  // it must be a stored file that is split into blocks
  std::string target = layout_lock_target(file), hub_head;
  LockInfo held;
  for (int attempt = 0;; ++attempt) {
    try {
      held = acquire_lock(repo, target, layout_lock_name(file), &hub_head);
      break;
    } catch (LockedError& e) {
      try {
        json j = layout_wait(repo, file, e.held, "lock " + target + " again");
        j["next"] = "Not locked. " + j["next"].get<std::string>();
        return j;
      } catch (WriteRefused&) {
        throw;
      } catch (std::exception&) {
        if (attempt) throw;  // released between the two calls: take it
      }
    }
  }
  rows = layout_of(repo, file);  // read under the lock: nobody else can change the order now
  json j = {{"locked", target},
            {"file", file},
            {"key", lock_key(held)},
            {"expires_in_seconds", lock_seconds_left(held)},
            {"until", format_time(held.expires)},
            {"waiting", held.waiting},
            {"layout", rows["rows"]}};
  std::string next;
  if (!hub_head.empty() && !repo.store().has(hub_head)) {
    j["hub_ahead"] = true;
    next = "The hub has commits this store has not pulled, so the order given here may be out of date: release "
           "this lock, pull, and lock again. ";
  }
  j["next"] = next + lock_terms(repo, held) + " To move: hs_move {blocks, before | after | up | down, key} (hs move "
              "... --key <key>), naming rows as the layout here does.";
  return j;
}

json move_blocks(Repo& repo, const std::vector<LayoutMove>& moves, const std::string& reason, const MoveLock& lock) {
  if (moves.empty()) throw std::runtime_error("nothing to move was named");
  require_requirement(repo, "to move blocks");  // a change like any other (ops/reqs.h)
  std::vector<WorkMove> list;
  for (auto& m : moves) {
    WorkMove w;
    for (auto& b : m.blocks) w.blocks.push_back(row_id(repo, b));
    int ways = (m.before.empty() ? 0 : 1) + (m.after.empty() ? 0 : 1) + (m.up > 0 ? 1 : 0) + (m.down > 0 ? 1 : 0);
    if (ways != 1) throw std::runtime_error("say where to once: before or after another block, or up or down by a number of rows");
    if (!m.before.empty()) {
      w.where = WorkMove::Before;
      w.anchor = row_id(repo, m.before);
    } else if (!m.after.empty()) {
      w.where = WorkMove::After;
      w.anchor = row_id(repo, m.after);
    } else {
      w.where = m.up > 0 ? WorkMove::Up : WorkMove::Down;
      w.steps = m.up > 0 ? m.up : m.down;
    }
    list.push_back(std::move(w));
  }
  const std::string me = repo.agent();
  const std::string key = trim(lock.key);

  // The files whose order this changes (blocks move within their file). A row
  // that is not there is reported by the move itself.
  std::set<std::string> files;
  for (auto& w : list)
    for (auto& id : w.blocks)
      if (std::string f = work_row_file(repo, id); !f.empty()) files.insert(f);

  // The layout lock of each: the one this agent holds, or taken for this call.
  std::vector<std::string> taken_here;
  std::map<std::string, LockInfo> held;
  auto let_go = [&](const std::vector<std::string>& targets) {
    for (auto& t : targets) {
      try {
        release_lock(repo, t);
      } catch (std::exception&) {
        // it runs out on its own, and soon
      }
    }
  };
  std::vector<LockInfo> locks = current_locks(repo);
  for (auto& file : files) {
    if (auto mine = my_layout_hold(locks, me, file, key)) {
      if (!key.empty() && lock_key(*mine) != key) {
        let_go(taken_here);
        throw WriteRefused("stale_key", 0,
                           "Not moved: the key you sent is not the key of the layout lock you hold on " + file +
                           ". It is from an earlier lock that ran out or was released, and the order may have "
                           "changed in between. Now " + relock_layout(file) + ".");
      }
      held[file] = *mine;
      continue;
    }
    if (!key.empty()) {
      let_go(taken_here);
      throw WriteRefused("not_locked", 0,
                         "Not moved: you do not hold the layout lock on " + file + ". Your lock ran out (it lasts a "
                         "short fixed time from when it is taken, and nothing extends it) or was released, so the "
                         "key you sent is no longer valid and the order may have changed. Now " +
                         relock_layout(file) + ".");
    }
    try {
      held[file] = acquire_lock(repo, layout_lock_target(file), layout_lock_name(file));
      taken_here.push_back(layout_lock_target(file));
    } catch (LockedError& e) {
      let_go(taken_here);
      json j;
      try {
        j = layout_wait(repo, file, e.held, "make the move again (with done, --done on the command line, if it is the "
                                             "last move you want to make in this file: a lock that was handed to "
                                             "you stays yours until you let it go)");
      } catch (WriteRefused&) {
        throw;
      } catch (std::exception&) {
        throw e;  // released meanwhile: trying again takes it
      }
      j["moved"] = false;
      j["next"] = "Not moved. " + j["next"].get<std::string>();
      return j;
    }
  }

  // Other agents' locks on what stands in the file: someone who has a whole
  // definition out has the order of what is in it too.
  std::vector<LockInfo> theirs;
  for (auto& l : list_locks(repo))
    if (l.holder != me && !is_layout_lock(l.target)) theirs.push_back(l);
  MoveGuard guard;
  guard.block = [&](const MoveFacts& f) {
    for (auto& l : theirs) {
      if (l.target == "file:" + f.file) throw LockedError(f.file, l);
      for (const std::string& around : {f.from_name, f.to_name})
        if (around != f.file && inside(around, l.name)) throw LockedError(around, l);
    }
  };
  guard.renamed = [&](const std::string& id, const std::string& was, const std::string& now) {
    (void)now;
    for (auto& l : theirs)
      if (l.target == id || inside(l.name, was) || inside(was, l.name)) throw LockedError(was, l);
  };
  WorkSaved saved;
  try {
    saved = work_rows_move(repo, list, WorkSaveOptions{"move", reason, false}, guard);
  } catch (...) {
    let_go(taken_here);  // a lock taken for this call does not outlive it
    throw;
  }
  json renamed = json::array();
  for (auto& [was, now] : saved.renamed) renamed.push_back({{"from", was}, {"to", now}});
  json out = {{"moved", saved.changed}, {"renamed", renamed}};
  if (!saved.files.empty()) out["file"] = saved.files.size() == 1 ? json(saved.files[0]) : json(saved.files);
  if (saved.step) out["step"] = saved.step;
  if (!saved.changed) out["note"] = "the blocks already stand there";

  // The lock afterwards: one taken for this call goes at once, and so does
  // the agent's own when it says it is done.
  json state = json::array();
  for (auto& [file, l] : held) {
    std::string target = layout_lock_target(file);
    bool mine_for_call = std::find(taken_here.begin(), taken_here.end(), target) != taken_here.end();
    bool whole_file = !is_layout_lock(l.target);  // held through a lock on the file itself: not ours to let go here
    bool release = mine_for_call || (lock.done && !whole_file);
    if (release) let_go({target});
    json row = {{"name", target}, {"file", file}, {"held", !release}, {"released", release}};
    if (mine_for_call) {
      row["note"] = "The layout lock on " + file + " was taken for this move and released. For several moves in a "
                    "row, lock it first (hs_lock {names: [\"" + target + "\"]}, or hs lock " + target + "), move, "
                    "then release it.";
    } else if (release) {
      row["note"] = "The layout lock on " + file + " is released.";
    } else if (whole_file) {
      row["note"] = "You hold " + file + " as a whole file, and its layout with it.";
    } else {
      row["expires_in_seconds"] = lock_seconds_left(l);
      row["waiting"] = l.waiting;
      row["note"] = "You still hold the layout lock on " + file + " for " + std::to_string(lock_seconds_left(l)) +
                    " more seconds" +
                    (l.waiting > 0 ? ", and " + std::to_string(l.waiting) + (l.waiting == 1 ? " agent is" : " agents are") +
                                         " waiting for it"
                                   : "") +
                    ". Release it the moment the order is right: hs_unlock {names: [\"" + target + "\"]} (hs unlock " +
                    target + "), or done with your last move.";
    }
    state.push_back(std::move(row));
  }
  if (state.size() == 1) out["layout_lock"] = state[0];
  else if (!state.empty()) out["layout_lock"] = state;
  return out;
}

}  // namespace hs
