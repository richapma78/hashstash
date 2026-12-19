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
// Applies the moves together or not at all. Only the layout is written, so a
// move needs no lock on the blocks it moves and takes none: another agent may
// be editing a block while it is moved. It is refused (LockedError, ops/locks.h)
// when another agent holds the file, or a definition the block leaves or
// enters (they have its whole text out), or when the move would change the
// qualified name of a definition another agent holds.
// Returns {"moved": bool, "file", "renamed": [{"from", "to"}], "step"}.
nlohmann::json move_blocks(Repo& repo, const std::vector<LayoutMove>& moves, const std::string& reason = "");

}  // namespace hs
