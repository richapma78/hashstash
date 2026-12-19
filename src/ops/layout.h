#pragma once
// A file's layout: where its blocks stand.
//
// A file is rows (ops/workrows.h): definitions, the texts between them
// (comments, includes, blank lines, the opening and closing lines of a
// class), and fragments. What a row holds and where it stands are kept
// apart, so a block can be moved without touching its content: a move writes
// placement rows and nothing else. Agents that added blocks at the same place
// got an order nobody chose; this is how one of them puts it right afterwards.
//
// The layout lock. The order of one file's blocks is locked by itself, apart
// from the blocks: "layout:<file>" (ops/coord.h). Whoever holds it is the only
// one who can move rows in that file; everyone can still edit the blocks and
// add new ones. It works like the locks on blocks - taken with hs lock /
// hs_lock, a key, a fixed time that nothing extends, a queue, handed on when
// it is let go - with two differences: its time is short ([locks]
// layout_seconds, 30 by default), and its holder is expected to release it the
// moment the order is right, not to let it run out. Every move needs it:
//   - an agent that holds it (lock_layout) moves as often as it likes, and
//     then releases it (unlock, or done with the last move)
//   - an agent that does not gets it for that one call: taken, moved, let go
//   - while another agent holds it (or holds the whole file), the mover is put
//     in the queue and told when to look again
// It is per file: arranging one file never holds up another.
//
// Naming a row: a definition by its name, as everywhere ("pkg/mod.py:Server.start",
// "Server.start"); a text by "text:<id>" and a fragment by "frag:<id>", with
// the id hs layout shows.
#include <nlohmann/json.hpp>

#include <string>
#include <vector>

#include "ops/repo.h"

namespace hs {

// The rows of a file in file order: {"file", "rows": [{"block", "type",
// "depth", "in", "kind", "name", "lines", "bytes", "preview"}, ...]}.
nlohmann::json layout_of(Repo& repo, const std::string& file);
// The same as lines of text, one per row, indented by depth.
std::string layout_text(const nlohmann::json& layout);

// One move: blocks (one or more, they end up next to each other in the order
// given) and where to: before or after another row, or up or down by a number
// of rows. Past the first or last row of a definition a block leaves it and
// stands before or after it, one level up; a row inside another definition is
// reached by naming it with before or after.
struct LayoutMove {
  std::vector<std::string> blocks;
  std::string before, after;
  int up = 0, down = 0;
};
// How a move stands to the layout lock of its file.
struct MoveLock {
  // The key of the layout lock the agent took (lock_layout). Given, it must be
  // the key of the hold the agent has now: a move planned under a lock that
  // ran out is refused (WriteRefused), since the order may have changed.
  std::string key;
  bool done = false;  // release the lock after this move: the order is as the agent wants it
};
// Applies the moves together or not at all, under the layout lock of their
// file (above). Only the layout is written, so a move needs no lock on the
// blocks it moves and takes none: another agent may be editing a block while
// it is moved. It is refused (LockedError, ops/locks.h) when another agent
// holds a definition the block leaves or enters (they have its whole text
// out), or when the move would change the qualified name of a definition
// another agent holds.
// Returns {"moved": bool, "file", "renamed": [{"from", "to"}], "step",
// "layout_lock": {"name", "held", "released", ...}}; or, when another agent
// holds the layout, the queue answer of LockWait::to_json with "moved": false
// and "next": what to do.
nlohmann::json move_blocks(Repo& repo, const std::vector<LayoutMove>& moves, const std::string& reason = "",
                           const MoveLock& lock = {});

// Takes the layout lock of file for the current agent. Returns {"locked":
// "layout:<file>", "key", "expires_in_seconds", "until", "waiting", "layout":
// the rows as they are now, "next"}; or the queue answer when another agent
// holds it. file may be given as "layout:<file>".
nlohmann::json lock_layout(Repo& repo, const std::string& file);
// The stored path a layout lock is asked for by: "layout:a\\b.py" -> "a/b.py".
std::string layout_path(const std::string& asked);

}  // namespace hs
