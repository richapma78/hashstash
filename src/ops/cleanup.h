#pragma once
// Deleting stored history on purpose, on the record.
//
// Objects are immutable and normally kept for good. Cleanup removes two kinds:
//
//   purge        old versions of files matching path patterns (the same rules as
//                [import] ignore; optionally those patterns themselves): every
//                version kept by earlier commits and lifecycle steps. A file in
//                a current state (a branch head, the working state, a remote
//                head) keeps its current version: remove it the ordinary way
//                first (hs rm --file, commit, push) and plan again.
//   unreachable  objects nothing retained refers to any more: left behind by
//                history steps pruned under [history] keep, abandoned imports,
//                and the definitions of purged files.
//
// Retained means reachable from any ref (branches, working states, remote
// heads) or from a lifecycle step still in the history table, through commits,
// namespaces, files and definitions.
//
// It runs in two steps. cleanup_plan reads only and reports what would go,
// with a confirm token that names exactly that set. cleanup_apply needs the
// token: if anything changed in between, or the options differ, it refuses and
// says to review again. Before deleting it checks the actor against the store's
// authority (ops/identity.h), and records the deletion: who (and how that
// identity was established), when, why, with what options, and every object it
// removed (a tombstone each). Reading a deleted object then says who deleted it
// and why, instead of reporting it lost. The record is append-only.
//
// Deletion runs in small transactions; before each one it checks whether the
// retained set moved (another agent stored something) and keeps anything that
// is retained again. Space goes back to the store's free pages; compact also
// shrinks the file (SQLite VACUUM: needs free disk space about the size of
// what remains, and holds the store for its whole run).
//
// On a hub the same tools run on the hub's project store (MCP hs_cleanup, or
// hshub cleanup on the hub machine). A pull then learns which objects the hub
// deleted, and by whom, and records the same tombstones; a push never needs an
// object the hub deleted.
#include <nlohmann/json.hpp>

#include <string>
#include <unordered_set>
#include <vector>

#include "ops/repo.h"

namespace hs {

struct CleanupRequest {
  // purge: .gitignore-style patterns over stored paths ("!pattern" exempts).
  std::vector<std::string> paths;
  bool import_ignore = false;  // purge: also everything [import] ignore names
  bool unreachable = true;     // delete objects nothing retained refers to
  bool sizes = false;          // plan: measure bytes (reads every object it would delete)
  bool compact = false;        // apply: shrink the file afterwards (VACUUM)
  std::string reason;          // apply: why; kept with the record
  nlohmann::json scope() const;  // what decides the set: paths, import_ignore, unreachable
};

// What a cleanup with req would delete. Reads only.
nlohmann::json cleanup_plan(Repo& repo, const CleanupRequest& req);

// Deletes what cleanup_plan(req) reports, if its token is still confirm and
// repo.authority() lets repo.actor() do it. Returns the deletion record.
nlohmann::json cleanup_apply(Repo& repo, const CleanupRequest& req, const std::string& confirm);

// Every object the store's refs, branches' working rows and kept lifecycle
// steps lead to: what a cleanup of unreachable objects keeps. A hash in it
// need not be in the store (an object deleted earlier, or never fetched).
std::unordered_set<Hash> retained_objects(Store& s);

// Deletion records, newest first (after: only ids above it).
nlohmann::json deletion_records(const Store& s, long long after = 0, int limit = 50);

// A pull learned that the hub deleted these objects ({h, k, deletion: {...}}
// from the hub's "reachable"): records the hub's deletions here, and a
// tombstone for each object this store doesn't have. Returns how many.
int record_hub_tombstones(Repo& repo, const std::string& remote, const nlohmann::json& purged);

// The tombstone as the hub sends it.
nlohmann::json tombstone_json(const Tombstone& t);

}  // namespace hs
