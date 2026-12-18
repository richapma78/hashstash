#pragma once
// The working state as rows (docs/WORKING-STATE.md).
//
// A branch's uncommitted state is not one object. It is rows: wfile (a file),
// wblock (a definition's or fragment's content), wplace (where a block is: its
// container, its order key, the text before it), wtest, wattach, wignore. A
// save writes the rows of what it changed and nothing else, so agents changing
// different definitions never wait for, refuse or overwrite each other.
//
// The rest of hashstash works on namespaces and trees (core/model.h), and
// keeps doing so: work_rows_load builds a Namespace from the rows, and a save
// is given two of them, the state the writer read (base) and the state it
// made (result). What differs between the two is applied row by row, each row
// checked to still hold the base's value. Then every touched file's tree is
// rebuilt from its rows and stored, so the file's hash, the names in it and
// the index follow the rows, whoever else wrote to that file meanwhile.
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
};

struct WorkSaved {
  bool changed = false;
  long long gen = 0;
  long long step = 0;              // its history id (0: nothing changed)
  std::vector<std::string> files;  // paths whose rows changed
  // Where the time went, in milliseconds: working out what changed (before
  // the write lock), the row writes, and the index update (both under it).
  long long plan_ms = 0, write_ms = 0, index_ms = 0;
};

// Applies result - base to the rows of the repo's branch, in one transaction,
// and updates the index. base null: the rows become result (a replacement).
// Throws WriteRefused (ops/locks.h, reason original_changed) when a row the
// save changes was changed by someone else since base was read.
WorkSaved work_rows_save(Repo& repo, const Namespace* base, const Namespace& result, const WorkSaveOptions& opt);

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
