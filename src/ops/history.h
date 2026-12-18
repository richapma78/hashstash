#pragma once
// Commits, the commit log, and the lifecycle history with rollback.
#include <nlohmann/json.hpp>

#include <string>
#include <vector>

#include "ops/diff.h"
#include "ops/repo.h"
#include "ops/scope.h"

namespace hs {

struct CommitResult {
  Hash commit;
  NamespaceDiff diff;
  int locks_released = 0;
  int locks_kept_for_push = 0;  // with a hub: released when the push lands (release_after_commit)
  std::vector<WorkChange> left;  // uncommitted changes it did not take: other agents', or not named
};

// Commits what this agent wrote in the working state (ops/scope.h): all of
// it, or with names only the named changes, the ones it considers final.
// Other agents' uncommitted changes are never taken; they and the unnamed
// ones stay in the working state. message is required: what changed and why.
CommitResult commit(Repo& repo, const std::string& message, bool keep_locks = false,
                    const std::vector<std::string>& names = {});

// Commit log of the current branch (first parents), newest first. With a name,
// only commits that changed that definition (followed through renames).
nlohmann::json log(Repo& repo, int limit, const std::string& name = "");

struct HistoryEntry {
  long long id = 0;
  long long time = 0;
  std::string step, commit, agent, message;
  long long gen = 0;  // the working state's change count after it: equal counts, the same state
};
std::vector<HistoryEntry> history(Repo& repo, int limit);
std::optional<HistoryEntry> history_entry(Repo& repo, long long id);
// Restores the working state of a history entry. The current state stays in
// the history, so it can be compared or restored again.
HistoryEntry rollback(Repo& repo, long long id);

// Resolves a namespace reference: "work", "head", "@<history id>",
// "<commit hash prefix>", "head~N".
Hash resolve_ns(Repo& repo, const std::string& ref);

}  // namespace hs
