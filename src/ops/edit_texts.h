#pragma once
// hs edit for what is not a definition.
//
// A file that is split has text between its definitions: includes, imports,
// comments, constants, module code, the opening and closing lines of a class.
// Each such text is a row of its own (ops/workrows.h, hs layout shows them).
// A stored file that is not split (a document, a build file, JSON) is one text.
// Neither fits a section of a scratch file: their line breaks and blank lines
// count, and a document has no comment to carry a section header. So hs edit
// gives the agent an exact copy to change in place, and hs update stores it:
//   text:<id>    the text with that id (hs layout <file> lists them)
//   top:<file>   the text at the top of a split file, before its first
//                definition; empty when the file starts with a definition
//   end:<file>   the text at its end, after its last definition; empty when it
//                ends with one
//   <file>       a stored file that is not split, whole
// What a copy was opened from (the hash of that text) and the key of its lock
// are kept beside the copies, in open.json. hs update stores a copy only under
// that lock and only when the stored text is still the one it was opened from,
// as it does a definition (ops/locks.h); the refusal says what to do next.
//
// A text holds no definitions and its change may not make or unmake any: the
// file's language splits the file as it was and as it would be, and the two
// must hold the same definitions, each one outside the text unchanged. New
// definitions go in with hs new (an @hs:new section). Line endings follow the
// stored file.
#include <string>
#include <vector>

#include "lang/lang.h"
#include "ops/edit.h"
#include "ops/locks.h"
#include "ops/repo.h"

namespace hs {

// True when hs edit opens name as a copy: one of the forms above.
bool opens_as_copy(Repo& repo, const std::string& name);
// Locks it and writes its copy under the agent's scratch folder; returns the
// copy's path. A copy already open from the same text is kept as it is, with
// what the agent changed in it, and gets the key of the lock taken now. One
// open from a text that has changed since is put aside as <copy>.mine when the
// agent had changed it, and note (if given) says so.
fs::path open_copy(Repo& repo, const std::string& name, LockInfo* lock = nullptr, std::string* note = nullptr);
// An empty copy for a new stored file that is not code. Nothing is locked or
// stored until hs update finds text in it.
fs::path open_new_file(Repo& repo, const std::string& file);
// The copies that are open.
std::vector<fs::path> open_copies(Repo& repo);
// The lock hs edit takes for name (one of the forms above): its target and
// its name. name may also be a text lock's name as hs locks shows it
// ("<file>:<definition>#text:<id>"). Throws when it names nothing stored.
struct CopyLock {
  std::string target, name;
  std::string handle;  // the form hs edit takes
};
bool names_copy_lock(Repo& repo, const std::string& name);
CopyLock copy_lock(Repo& repo, const std::string& name);

// Stores the open copies into ns (nothing is saved: the caller saves ns, then
// calls close_copies). One result per copy; done receives what to close: the
// copies stored and the ones that were not changed.
std::vector<ScratchResult> apply_copies(Repo& repo, Namespace& ns, const std::string& reason,
                                        std::vector<std::string>* done);
void close_copies(Repo& repo, const std::vector<std::string>& done);

// What a change to the text at bytes [off, off + len) of a split file would do
// to its definitions; "" when nothing. before and after are the whole file.
std::string definitions_changed_by(const Language& lang, const std::string& before, const std::string& after,
                                   size_t off, size_t len);

}  // namespace hs
