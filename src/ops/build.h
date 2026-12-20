#pragma once
// Turns source text into stored objects, and records each new definition's
// analysis (signature, doc, calls, imports) in the index tables.
#include <string>
#include <string_view>
#include <vector>

#include "core/model.h"
#include "lang/lang.h"

namespace hs {

// Parts covering src[begin, end): glue text with the given chunks stored as defs.
std::vector<Part> build_parts(Store& s, const Language& lang, std::string_view src,
                              const std::vector<Chunk>& chunks, size_t begin, size_t end);
Hash build_def(Store& s, const Language& lang, std::string_view src, const Chunk& c);

// Stores a whole file: split into a crumbtrail if a language handles it and it
// is valid UTF-8, otherwise kept as a raw blob.
FileEntry store_file(Store& s, const std::string& path, const std::string& bytes);

// store_file for a file the working state may already hold (current): when that
// entry renders to exactly these bytes it is kept as it is. Unchanged text is
// never a change, whichever version of a splitter made the stored entry (a
// re-split would list definitions nobody touched, and credit them to whoever
// imported). resplit: split it anew all the same.
FileEntry store_file_unless_same(Store& s, const std::string& path, const std::string& bytes,
                                 const FileEntry* current, bool resplit = false);

// Recomputes a definition's norm/lines from its parts, stores and analyzes it.
Hash finish_def(Store& s, const Language& lang, Def d);

// A definition's own text, with child definitions left out.
std::string own_text(const Def& d);
std::string own_text(const Store& s, const Def& d);

// Records analysis for a definition that arrived without it (pull, push).
void ensure_analyzed(Store& s, const Hash& def_hash, const Def& d);

// Records analysis for a file's glue (module-level code), keyed by the file hash.
void analyze_file(Store& s, const Hash& file_hash, const FileTrail& f);

// One definition (def) or one file's glue (file) to analyze, by its hash.
struct AnalysisWork {
  Hash hash;
  const Def* def = nullptr;
  const FileTrail* file = nullptr;
};

// ensure_analyzed and analyze_file for many at once, with the same records:
// the parsing runs on every core, the store's reads and writes on this thread.
void analyze_all(Store& s, const std::vector<AnalysisWork>& work);

}  // namespace hs
