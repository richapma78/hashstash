#pragma once
// Changing code in the store (the store is the source of truth).
//
// Edits work on an in-memory Namespace; commit_edits() saves it as the working
// namespace and fills in the review warnings (size, missing tests).
//
// Scratch files (.hs/scratch/edit.<ext>) are the human/CLI route: `hs edit`
// writes locked definitions into one, `hs update` applies it. Sections:
//   # @hs:edit <qname> base=<hash prefix> key=<lock key>   replace a definition
//   # @hs:new <file>[:<Container>] [after=<name>]   add definitions
//   # @hs:delete <qname>                      delete a definition
// What is not a definition - a text between definitions, a stored file that
// is not split - is opened as an exact copy instead (ops/edit_texts.h).
#include <string>
#include <vector>

#include "ops/import_render.h"
#include "ops/locks.h"
#include "ops/repo.h"
#include "ops/tests.h"

namespace hs {

struct EditOutcome {
  bool ok = false;
  std::string error;
  std::vector<std::string> changed;  // qualified names stored by this edit
  std::vector<std::string> removed;
  std::vector<std::string> texts;    // texts between definitions and whole files stored by this edit
  std::string note;                  // something to tell whoever ran it (a copy closed unchanged)
  std::vector<SizeWarning> size_warnings;
  std::vector<TestWarning> test_warnings;
};

// Replaces a definition with new source text. The text may hold several
// definitions (e.g. a function split into helpers): the one with the original
// name (or the only one) keeps the lineage, the rest are new. base is the hash
// (or prefix) the editor started from; "" skips the conflict check.
EditOutcome replace_def(Repo& repo, Namespace& ns, const std::string& qname,
                        const std::string& text, const std::string& base,
                        const std::string& reason = "");
// Adds definitions to a file (created if missing), at top level or inside a
// container, after the named member or after the last one.
EditOutcome add_def(Repo& repo, Namespace& ns, const std::string& file,
                    const std::string& container, const std::string& after,
                    const std::string& text, const std::string& reason = "");
EditOutcome delete_def(Repo& repo, Namespace& ns, const std::string& qname);

// A write must be based on the text that is stored now. Throws WriteRefused
// (ops/locks.h, reason original_changed) unless original is the stored text,
// apart from line endings, common indentation and blank lines at either end.
void require_original_text(const std::string& name, const std::string& original, const std::string& current);
// What the writer is told then: its change is no longer valid, lock again to
// fetch the new text, find out why it changed, and merge.
std::string original_changed_message(const std::string& name);

// Saves ns as the working namespace and adds size/test warnings to outcomes.
void commit_edits(Repo& repo, const Namespace& ns, std::vector<EditOutcome*> outcomes,
                  const std::string& reason = "");

// Locks the definitions and writes them into scratch files, each section with
// the hash it was opened at and the key of its lock. Returns the files.
// A name that is not a definition's (text:<id>, top:<file>, end:<file>, a
// stored file that is not split) is locked and opened as an exact copy
// (ops/edit_texts.h); its path is among the files returned.
// locks, if given, receives the lock taken for each name; notes, what the
// agent should be told (a copy put aside because the stored text changed).
std::vector<fs::path> open_for_edit(Repo& repo, const std::vector<std::string>& names,
                                    std::vector<LockInfo>* locks = nullptr,
                                    std::vector<std::string>* notes = nullptr);
// Adds an empty "new" section for a file/container to the scratch file. For a
// file that is not code (no language splits it): an empty copy to write the
// new file in.
fs::path open_new(Repo& repo, const std::string& where, const std::string& after);

struct ScratchResult {
  std::string header;  // the section's header line
  EditOutcome outcome;
};
// reason is recorded as the change context of every definition it touches.
// An edit section is stored only under the lock it was opened with: its key
// must still be the key of the agent's lock, and its base the stored version.
// The open copies (ops/edit_texts.h) are stored by the same call, under the
// same two conditions.
std::vector<ScratchResult> apply_scratch(Repo& repo, const std::string& reason = "");
std::vector<fs::path> scratch_files(Repo& repo);

}  // namespace hs
