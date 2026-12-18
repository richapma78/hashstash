#pragma once
// What a commit takes.
//
// The working state of a store can hold several agents' uncommitted changes
// at once. A commit takes only what its own agent wrote, or the changes of
// those it names; everything else stays in the working state, uncommitted.
// The committed state is HEAD plus the taken changes, put together per
// definition, so it never holds another agent's unfinished work.
//
// Who wrote a change is noted when it is written (the wowner rows,
// ops/workrows.h): the agent of the last save that changed that target.
#include <set>
#include <string>
#include <vector>

#include "core/model.h"
#include "ops/repo.h"

namespace hs {

// One uncommitted change. Its target is what a commit takes or leaves:
//   <lineage id>      a definition's own text (and its place)
//   module:<file>     a file's module-level code
//   file:<path>       a whole file: a new or deleted one, or a file that is not split
//   tests:<lineage>   the test cases linked to a definition
//   notes:<lineage>   a definition's notes and context
//   ignore:<pattern>  a git-ignore rule
struct WorkChange {
  std::string target;
  std::string kind;  // added | removed | changed | renamed | moved | module code | new file | deleted file | file | test links | notes | git-ignore rule
  std::string name;  // qualified name, file path or pattern
  std::string file;
  std::string by;    // the agent that last wrote it; "" when the history no longer tells
};

struct CommitScope {
  Hash base, work, ns;            // HEAD's namespace, the working one, and the one a commit takes
  std::vector<WorkChange> taken;  // the changes in ns
  std::vector<WorkChange> left;   // stay uncommitted
};

// Every difference between two namespaces, by target (by is left empty).
std::vector<WorkChange> changes_between(const Store& s, const Namespace& a, const Namespace& b);

// The uncommitted changes of the working state and who wrote each. Reads only.
// Notes and test links changed along with a definition's code by the same
// agent are not listed apart (nor in CommitScope's lists).
std::vector<WorkChange> work_changes(Repo& repo);

// base with the changes of work whose target is in take.
Namespace compose_namespace(Store& s, const Namespace& base, const Namespace& work, const std::set<std::string>& take);

// What a commit by this agent takes: its own changes, or with names only the
// named ones (a definition's qualified name, or a file path for everything of
// the agent's in that file). A named change another agent wrote is taken only
// when this agent now holds the lock on it; one nobody is known to have
// written is taken when named. Throws when a name matches no uncommitted
// change or names another agent's work. Stores the composed namespace.
CommitScope commit_scope(Repo& repo, const std::vector<std::string>& names = {});

// "nothing of yours to commit: ..." for a scope that takes nothing.
std::string nothing_taken_message(Repo& repo, const CommitScope& scope);
// One line per agent: "2 of other-agent: a.py:f, a.py:g".
std::string left_summary(const std::vector<WorkChange>& left, size_t max_names = 6);

}  // namespace hs
