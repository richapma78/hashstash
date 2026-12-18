#pragma once
// Converting a store to the current format (docs/WORKING-STATE.md, R4).
//
// Format 7 keeps the working state as rows. A store from before it keeps one
// namespace object per branch (ref work/<branch>) and a lifecycle history of
// whole-project states. Migration writes the rows of each branch's working
// state and records the format. It keeps the current state: objects, commits,
// branches, the working state, locks, work items, requests, reviews,
// verification records. It does not carry over the lifecycle history or
// rollback points; the old states they referred to become unreferenced and
// hs cleanup removes them.
//
// It is explicit: a build never converts a store by opening it. The store is
// copied first, and the rows are rebuilt and compared with the original
// working state before the new format is recorded: a difference leaves the
// store as it was.
#include <nlohmann/json.hpp>

#include "core/util.h"

namespace hs {

struct MigrateOptions {
  bool backup = true;  // keep a copy as .hs/store.format<N>-backup-<date>.db
};

// The store format recorded in a database file (0: none, or not a store).
int stored_format(const fs::path& db);

// Converts the project at root (the folder holding .hs). Returns what it did:
// {project, from, to, migrated, backup, branches: [{branch, files, blocks,
// uncommitted}], history_steps_dropped, note}. A store already in the current
// format is left alone (migrated: false).
nlohmann::json migrate_project(const fs::path& root, const MigrateOptions& opt = {});

// Converts a database that holds no project (a hub's hub.db): only the format
// is recorded.
nlohmann::json migrate_plain_store(const fs::path& db, const MigrateOptions& opt = {});

}  // namespace hs
