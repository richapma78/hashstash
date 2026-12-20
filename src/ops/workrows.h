#pragma once
// The working state as rows (docs/WORKING-STATE.md).
//
// A branch's uncommitted state is not one object. It is rows:
//   wblock  content: one row per block. A block is a definition (whatever the
//           file's language splits it into: a function, a class, a scene
//           node, a resource section), a fragment of a large definition, or a
//           text between blocks (comments, includes, blank lines, the opening
//           and closing lines of a class).
//   wplace  layout: one row per block, saying where it is: its container (a
//           file, or the definition it is inside) and an order key.
//   wfile, wtest, wattach, wignore: files, test links, notes, ignore rules.
// A save writes the rows of what it changed and nothing else, so agents
// changing different blocks never wait for, refuse or overwrite each other.
// Moving a block writes its placement row and no content row.
//
// The rest of hashstash works on namespaces and trees (core/model.h), and
// keeps doing so: work_rows_load builds a Namespace from the rows, and a save
// is given two of them, the state the writer read (base) and the state it
// made (result). What differs between the two is applied row by row, each row
// checked to still hold the base's value. Then every touched file's tree is
// rebuilt from its rows and stored, so the file's hash, the names in it and
// the index follow the rows, whoever else wrote to that file meanwhile.
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/model.h"
#include "core/store.h"

namespace hs {

class Repo;

// ------------------------------------------------------------ order keys
// Lowercase strings compared bytewise. None ends in 'a', so there is always a
// key before any key, and one between any two.

// A key strictly between a and b ("" = no bound on that side). a < b.
std::string okey_between(const std::string& a, const std::string& b);
// n keys in ascending order between a and b, spread evenly.
std::vector<std::string> okey_spread(const std::string& a, const std::string& b, size_t n);

// ------------------------------------------------------------ reading

struct WorkStamp {
  bool exists = false;  // the branch has working rows
  long long gen = 0;    // counts its changes
};
WorkStamp work_rows_stamp(const Store& s, const std::string& branch);
// The namespace the rows amount to. Call inside Store::snapshot (or a
// transaction) when other processes may be writing. base and gen are not set.
Namespace work_rows_load(const Store& s, const std::string& branch);

// ------------------------------------------------------------ saving

struct WorkSaveOptions {
  std::string step;     // lifecycle step: import, update, rollback, pull, ...
  std::string message;
  // The result wins over rows that changed since the base (the hub's state
  // following a push). Without it such a row refuses the save.
  bool force = false;
  // Record who wrote each changed definition. Not when the state is filled
  // from the hub's for the first time (a clone): nobody here wrote any of it,
  // as hs migrate leaves it too, and for a large project it is a good part of
  // the clone.
  bool owners = true;
};

struct WorkSaved {
  bool changed = false;
  long long gen = 0;
  long long step = 0;              // its history id (0: nothing changed)
  std::vector<std::string> files;  // paths whose rows changed
  std::vector<std::pair<std::string, std::string>> renamed;  // a move: qualified names it changed, before and after
  // Where the time went, in milliseconds: working out what changed (before
  // the write lock), the row writes, and the index update (both under it).
  long long plan_ms = 0, write_ms = 0, index_ms = 0;
};

// Applies result - base to the rows of the repo's branch, in one transaction,
// and updates the index. base null: the rows become result (a replacement).
// Throws WriteRefused (ops/locks.h, reason original_changed) when a row the
// save changes was changed by someone else since base was read.
WorkSaved work_rows_save(Repo& repo, const Namespace* base, const Namespace& result, const WorkSaveOptions& opt);

// ------------------------------------------------------------ layout

// One row of a file's layout.
struct LayoutRow {
  std::string id;         // the row's id: what a move names
  char type = 'd';        // d definition, t text, f fragment
  std::string container;  // the id of the definition it is in; "" at the top of the file
  int depth = 0;
  std::string kind, name, qname;  // of a definition
  std::string text;       // a text's or fragment's text; a definition's when nothing is placed in it
  size_t holds = 0;       // rows placed in it
};
// A file's rows in file order, each definition followed by what is in it.
std::vector<LayoutRow> work_rows_layout(Repo& repo, const std::string& file);
// The file a row stands in; "" when the working state has no such row.
std::string work_row_file(Repo& repo, const std::string& id);

// Moves blocks within their file. They end up next to each other, in the
// order given.
struct WorkMove {
  std::vector<std::string> blocks;  // row ids
  enum Where { Before, After, Up, Down } where = Before;
  std::string anchor;  // Before, After: the row they go next to, in whatever container it is
  int steps = 1;       // Up, Down: how many rows to pass. Past the first or last row of a definition the
                       // blocks leave it: they go before or after it, one level up
};
// What a move is about to do with one block, for whoever decides if it may.
struct MoveFacts {
  std::string file, id, name;  // name: a definition's qualified name
  char type = 'd';
  std::string from, to;            // the definitions it leaves and enters (row ids); "": the top of the file
  std::string from_name, to_name;  // their qualified names, or the file's path
};
// Asked inside the move's transaction; either throws to refuse the whole move.
struct MoveGuard {
  std::function<void(const MoveFacts&)> block;  // about every block, before anything is written
  // about every definition whose qualified name the move changes (it left its
  // container, or passed one of the same name): its id, the name before and after
  std::function<void(const std::string& id, const std::string& was, const std::string& now)> renamed;
};
// Applies the moves in one transaction: only placement rows are written (the
// trees, names and index of the file follow from them).
WorkSaved work_rows_move(Repo& repo, const std::vector<WorkMove>& moves, const WorkSaveOptions& opt,
                         const MoveGuard& guard = {});

// ------------------------------------------------------------ history

// A lifecycle step without a change to the working state (a commit, a verify
// record, a publish). Returns its id.
long long work_rows_record(Repo& repo, const std::string& step, const std::string& commit, const std::string& message);
// The working namespace as it was after the given step. Throws if the step is
// unknown, on another branch, or older than the history that is kept.
Namespace work_rows_at(Repo& repo, long long step_id);
// Who last wrote each of these uncommitted targets (ops/scope.h); "" unknown.
std::map<std::string, std::string> work_rows_owners(Repo& repo, const std::vector<std::string>& targets);

// ------------------------------------------------------------ checking

// Rebuilds every file from its rows and compares with what the rows record.
// Returns what is wrong, one line each; empty when the rows are sound.
std::vector<std::string> work_rows_check(Repo& repo);

}  // namespace hs
