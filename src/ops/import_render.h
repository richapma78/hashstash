#pragma once
#include <functional>
#include <string>
#include <vector>

#include "ops/repo.h"

namespace hs {

struct SizeWarning {
  std::string qname;
  int lines = 0;
  int limit = 0;
  std::string suggestion;
};

struct ImportResult {
  int files = 0;       // source files split into definitions
  int blobs = 0;       // other files kept whole
  int defs = 0;
  int skipped = 0;     // ignored paths
  std::vector<std::string> skipped_paths;
  std::vector<std::string> changed_files;
  std::vector<std::string> changed_defs;
  std::vector<SizeWarning> warnings;
};

// The [import] ignore pattern that keeps a stored path out of the store, or ""
// if none does. Patterns are matched against the project-relative path and work
// like .gitignore: no slash matches a name at any depth, a folder matches
// everything in it, a leading / anchors at the project root, and a later
// "!pattern" brings matching paths back (the last pattern that matches decides).
std::string import_ignored(const Config& config, const std::string& path);
// The same rules for any list of patterns: the pattern that decides path is
// ignored, or "" (none matches, or a later "!pattern" brought it back).
std::string deciding_pattern(const std::vector<std::string>& patterns, const std::string& path);
// Throws, naming the pattern, when path is ignored: nothing writes an ignored
// path into the store (MCP imports, hs_write_blob, new files from hs_add_def).
void check_import_allowed(const Repo& repo, const std::string& path);

// Imports a folder (or single file) into the working namespace under prefix.
// Skips VCS/build/cache folders, .gitignore / .hsignore patterns (relative to
// the imported folder) and [import] ignore from the config (against the stored
// path, prefix included). A single file that [import] ignore names is refused.
// A file whose text the working state already holds keeps its stored entry
// (store_file_unless_same): re-importing an unchanged tree changes nothing.
// resplit: split every file anew (after a splitter upgrade, to take its splits
// for unchanged files too).
ImportResult import_path(Repo& repo, const fs::path& src, const std::string& prefix = "", bool resplit = false);

// Deletes whole files from the working namespace: each path is a file, or a folder
// (every file under it). Their definitions, lineage and test links go with them.
// Throws if a path matches nothing. Returns the removed file paths.
std::vector<std::string> remove_files(Repo& repo, const std::vector<std::string>& paths,
                                      const std::string& message = "");

struct RenderResult {
  int written = 0;
  int unchanged = 0;
  int deleted = 0;
  int ignored = 0;   // files left out by skip
  int reused = 0;    // of unchanged: not regenerated at all (same content hash, file untouched since)
  int purged = 0;    // files whose stored content was deleted (hs cleanup): not written, left as they are
  std::vector<std::string> purged_paths;
};

// Generates source files for the working namespace (or a given namespace) into
// out_dir. Only changed files are rewritten, so a build sees new modification
// times only on files an update touched; files from the previous render that no
// longer exist (or are now skipped) are deleted.
// Delta render: a file whose content hash matches what the last render wrote
// there, and whose size and mtime on disk are still what that render left, is
// not regenerated at all (an edited, replaced or missing file always is).
// full = true regenerates and compares every file.
RenderResult render_to(Repo& repo, const fs::path& out_dir, const Hash& ns_hash = "",
                       const std::function<bool(const std::string& path)>& skip = {}, bool full = false);

std::vector<SizeWarning> size_warnings(const Repo& repo, const std::vector<FlatDef>& defs);

}  // namespace hs
