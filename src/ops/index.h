#pragma once
#include <string>
#include <vector>

#include "core/model.h"

namespace hs {

class Repo;

// Rebuilds name_index, name_fts and the resolved call graph (edge) for the
// working namespace. Per-definition analysis is cached by hash, so this only
// re-runs name resolution.
// current: the working namespace, when the caller has it (else it is read).
// changed: with previous, the paths that differ from it, when the caller knows
// them: previous then need only hold those files and the names in them, and a
// large project is not gone through to find them.
void rebuild_index(Repo& repo, const Namespace* previous = nullptr, const Namespace* current = nullptr,
                   const std::vector<std::string>* changed = nullptr);

// Gives every definition in ns a lineage id and drops ids of names that no
// longer exist.
void fix_lineage(const Store& s, Namespace& ns, const Namespace* previous = nullptr);

// The pseudo-definition holding a file's module-level code.
std::string module_node(const std::string& file);

}  // namespace hs
