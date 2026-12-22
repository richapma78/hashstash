#include "mcp/server.h"

#include "core/version.h"
#include "hub/dist.h"
#include "web/ui.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

#include "ops/cleanup.h"
#include "ops/context.h"
#include "ops/diff.h"
#include "ops/edit.h"
#include "ops/history.h"
#include "ops/import_render.h"
#include "ops/layout.h"
#include "ops/locks.h"
#include "ops/known.h"
#include "ops/owed.h"
#include "ops/publish.h"
#include "ops/reqs.h"
#include "ops/sync.h"
#include "ops/query.h"
#include "ops/review.h"
#include "ops/scope.h"
#include "ops/tests.h"
#include "ops/verify.h"
#include "ops/work.h"

#include "ops/editor.h"
#include "core/diagnostics.h"

    #include "ops/program.h"

namespace hs {

using json = nlohmann::json;

static const char* kInstructions =
    "hashstash is a version control system for AI/SI agentic coding. Code is stored per "
    "definition (function, method, class), not per file, and normal source files are generated "
    "with hs_render. Workflow: hs_find / hs_context to understand a definition (code, notes, "
    "context history, tests, callers, callees, change log); hs_lock it: you get the lock's key, how "
    "long the lock lasts before it expires, and the original text. Make your change within that time "
    "and write it with hs_edit_def: the key, that original text, the new code and a reason. A write is "
    "refused unless the key is the key of your lock and the original is still the stored text; the "
    "refusal says what to do (wait, lock again, or merge with a change made without you). Then add or "
    "link test cases (every function and method needs its own tests); "
    "hs_verify (tests must pass in the environments they are for: a test for another operating system, "
    "or one that needs what only some machines have, is flagged with hs_tests_env, is then not performed "
    "on other machines, and the result lists it as not run; a test with no flag must pass everywhere; a "
    "test that should pass here and cannot yet is recorded with its reason by hs_tests_known; the runs a "
    "push left out are owed where the tests are for, hs_verify there performs them, and hs_tests_pending "
    "lists them; a project "
    "new to the hub runs its whole test suite before its first push); hs_commit with a description of what changed, check the diff it returns, then "
    "hs_review your commit. A commit takes only what you wrote: other agents' uncommitted changes "
    "stay out of it, and hs_verify tests that same state. Give hs_verify and hs_commit names to "
    "commit only the definitions or files you consider final; the rest of yours stays uncommitted. "
    "Many agents share this code: hs_work start the feature or bug you are "
    "on first (locks and requests show it). If hs_lock finds a definition locked, you are put in the "
    "queue for it and told when to look again - soon if you are next in line, since a holder lets go as "
    "soon as its change is in (the wait doubles each time you ask and it is still held); when the lock has "
    "run its time if others are ahead of you. Run the command it gives (hs delay --retest-in <seconds> ...) "
    "in your shell; it returns when the time is up, or sooner once the lock is handed to you (it takes "
    "the lock for you then), then lock again immediately. Or pass need to hs_lock (or hs_request) so the "
    "holder makes your change before committing. A lock lasts a fixed time from the moment it is taken "
    "(hs_lock says how many seconds) and is NEVER renewed or extended, whatever you do meanwhile: write, "
    "verify, commit and push before it runs out (with a hub the push passes the lock on together with "
    "your change; without one the commit does). If it runs out first, lock it again - at once while "
    "nobody is waiting, otherwise from the back of the queue - and merge your change into the text you "
    "are given then; never write your old version over it. A lock handed to you from the queue while no "
    "delay is watching for it must be taken (hs_lock) within the time you are told, or it passes to the "
    "next agent. The order of a file's blocks has a lock of its own, 'layout:<path>': hs_move takes it "
    "for one move and releases it; for several moves lock it with hs_lock, move, and release it yourself "
    "(hs_unlock, or done on the last move) the moment the order is right - it lasts about half a minute and "
    "others arranging that file wait for it. Keep locks short: lock only what you are about "
    "to change, write it, verify, commit, push. hs_commit refuses "
    "while others' requests are open on what you changed: hs_request_respond accept (adds their "
    "tests), make the change, hs_verify, then hs_commit with resolves. hs_inbox tells you when "
    "your requests are answered or done. Keep definitions small: responses "
    "warn when one grows past the review limit, so split it into helpers. Names can be "
    "'file.py:Class.method', 'module.Class.method', or a unique short name. "
    "What is not a definition is changed in its own way. With these tools: a stored file that is not code (a "
    "document, a build file) with hs_write_blob under a lock on 'file:<path>', and the text between a file's "
    "definitions (includes, imports, comments, module code) by sending the file with hs_import_file. With the "
    "client program on a machine of your own, hs edit opens either as an exact copy to change in place - "
    "hs edit text:<id> (hs layout <file> lists the ids), top:<file>, end:<file>, or the path of a file that is "
    "not split - under a lock on that text alone, and hs update stores it. "
    "Requirements: what the project was asked to do is kept as entries its code is built from. When a person "
    "asks you for something, record it before you build it: hs_requirements_record takes the prompt as it was "
    "given and the requirements you break it down into - each small enough for one agent, with checks that can "
    "be tested, a brief that is a complete work order, and a difficulty from 1 to 5. When you are here to do "
    "work, ask for it: hs_requirement_claim gives you a requirement and the piece of it that is next, and locks "
    "it for you. A requirement is three pieces of work, each handed out on its own: BUILD it (write the code, "
    "commit), write its TESTS (test definitions that prove each check, named for the check), and EVALUATE it - "
    "an agent that neither built it nor wrote its tests runs those tests and judges every check; it is "
    "implemented when that passes, and goes back with the findings when it does not. The answer says which "
    "piece is yours and what to do. It stays yours while you keep it open - every lock, save, commit and note "
    "under it renews the claim, and a claim nobody kept open lapses to the next agent. Keep its scratch pad "
    "current (hs_requirement_note): plan, findings, what is done, what is next, so that any agent - or you "
    "after a restart - can carry on from the pad alone. Finish your piece with hs_requirement_update done; "
    "release with a handoff note, or block with a question for a person, when you cannot go on. Where the project says so ([requirements] require = \"block\") nothing can "
    "be locked, saved or committed without a requirement you hold open; the refusal says so. "
    "To work on a machine of your own with a local store that pushes back to this hub, call "
    "hs_client_setup: it gives the command that installs the client program (hs) from this hub and "
    "the steps to clone, work and push. hs_version says what version answers you, and "
    "hs_update_check whether the hub hands out a newer client than the one you run; nothing "
    "updates by itself.";

namespace {

json prop(const char* type, const char* desc) { return {{"type", type}, {"description", desc}}; }

json tool(const char* name, const char* desc, json props = json::object(),
          std::vector<std::string> required = {}) {
  return {{"name", name},
          {"description", desc},
          {"inputSchema", {{"type", "object"}, {"properties", props}, {"required", required}}}};
}

json str_array(const char* desc) { return {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", desc}}; }

// hs_cleanup_plan and hs_cleanup take the same selection; hs_cleanup adds the rest.
json cleanup_props(bool apply) {
  json p = {{"paths", str_array("Purge: patterns of stored paths whose old versions to delete, e.g. \"*.npz\", "
                                 "\"artifacts/**\", \"!artifacts/**/*.md\" (.gitignore rules)")},
            {"import_ignore", prop("boolean", "Purge: also everything the [import] ignore patterns name")},
            {"unreachable", prop("boolean", "Include objects nothing retained refers to (default true)")}};
  if (!apply) p["sizes"] = prop("boolean", "Measure the bytes (reads every object it would delete; slow on a large store)");
  if (apply) {
    p["confirm"] = prop("string", "The confirm token of the plan made with the same options");
    p["reason"] = prop("string", "Why: kept with the deletion record");
    p["compact"] = prop("boolean", "Shrink the store file afterwards (VACUUM; holds the store while it runs)");
  }
  return p;
}

json size_and_test_warnings(const EditOutcome& o) {
  json w = json::array();
  for (auto& s : o.size_warnings)
    w.push_back({{"name", s.qname},
                 {"problem", "too long for review: " + std::to_string(s.lines) + " lines (limit " +
                                 std::to_string(s.limit) + ")"},
                 {"suggestion", s.suggestion}});
  for (auto& t : o.test_warnings)
    w.push_back({{"name", t.qname}, {"problem", "no test cases linked"},
                 {"suggestion", "write tests for it and link them with hs_link_tests"}});
  return w;
}

json outcome_json(const EditOutcome& o) {
  if (!o.ok) throw std::runtime_error(o.error);
  return {{"stored", o.changed}, {"removed", o.removed}, {"warnings", size_and_test_warnings(o)}};
}

std::string need_str(const json& a, const char* key) {
  if (!a.contains(key) || !a[key].is_string() || a[key].get<std::string>().empty())
    throw std::runtime_error(std::string("missing argument: ") + key);
  return a[key].get<std::string>();
}

std::vector<std::string> str_list(const json& a, const char* key) {
  if (!a.contains(key)) return {};
  if (a[key].is_string()) return {a[key].get<std::string>()};
  return a[key].get<std::vector<std::string>>();
}

// What a write must carry besides the new text: the key of the lock it is
// made under and the original text it was based on.
std::string write_arg(const json& a, const char* key) {
  if (a.contains(key) && a[key].is_string() && (!a[key].get<std::string>().empty() || std::string(key) == "original"))
    return a[key].get<std::string>();
  throw std::runtime_error(std::string("missing argument: ") + key + ". A write needs the key of your lock and the "
                           "original text you based the change on: lock it first (hs_lock gives both), then send key, "
                           "original and the new text.");
}

Need need_of(const json& a) {
  Need n;
  n.text = a.value("need", "");
  n.test_file = a.value("test_file", "");
  n.test_code = a.value("test_code", "");
  return n;
}

// A checkout found the definition held by another agent, and the caller gave
// a need: it is logged to the holder as a change request and the call succeeds
// with that news.
json blocked(Repo& r, const LockedError& e, const json& a) {
  Need n = need_of(a);
  Request q = request_from_blocked_checkout(r, e, n);
  return {{"checked_out", false},
          {"name", e.name},
          {"locked_by", e.held.holder},
          {"locked_for", e.held.work},
          {"request", q.to_json()},
          {"details", request_details(q)},
          {"next", "Not checked out: " + e.held.holder + " holds it and must implement your need (R-" +
                       std::to_string(q.id) + ") before committing it, or decline with a reason. Carry on with "
                       "other work; hs_inbox tells you when it is done."}};
}

// Takes the lock and tells the agent what it has to write under it: the key,
// how long the lease lasts, and the text as it is now (read once the lock is
// held, so nobody can change it in between). If another agent holds it: with a
// need, the need goes to the holder; without, the agent joins the queue and is
// told how long to wait and the delay command to run.
json lock_for_write(Repo& r, const json& a, const std::string& asked) {
  if (is_layout_lock(asked)) return lock_layout(r, asked);  // the order of a file's blocks (ops/layout.h)
  bool file = starts_with(asked, "file:");
  std::string target, name;
  if (file) {
    name = asked.substr(5);
    target = asked;
    editor_document(r, name);  // it must be a stored file
  } else {
    IndexRow row = resolve_name(r, asked);
    target = row.lineage;
    name = row.qname;
  }
  LockInfo held;
  std::string hub_head;
  for (int attempt = 0;; ++attempt) {
    try {
      held = acquire_lock(r, target, name, &hub_head);
      break;
    } catch (LockedError& e) {
      if (!file && !need_of(a).empty()) return blocked(r, e, a);
      try {
        LockWait wait = queue_for_lock(r, target, name, e.held);
        json j = wait.to_json();
        j["next"] = "Not locked. " + wait.instructions("call hs_lock for " + asked + " again");
        return j;
      } catch (std::exception&) {
        if (attempt) throw;  // released between the two calls: take it
      }
    }
  }
  json j = {{"locked", file ? asked : name},
            {"key", lock_key(held)},
            {"expires_in_seconds", lock_seconds_left(held)},
            {"until", format_time(held.expires)},
            {"waiting", held.waiting}};
  if (file) {
    json doc = editor_document(r, name);
    j["hash"] = doc["hash"];
    if (doc["binary"].get<bool>()) j["binary"] = true;
    else j["original"] = doc["code"];
  } else {
    IndexRow row = resolve_name(r, name);
    j["hash"] = short_hash(row.hash);
    j["original"] = render_def(r.store(), row.hash);
    // How it got to be this text: the last changes and why they were made.
    json changes = json::array();
    Attach notes = attach_of(r.store(), r.work_ns(), row.lineage);
    for (auto it = notes.context.rbegin(); it != notes.context.rend() && changes.size() < 3; ++it)
      if (it->kind == "change")
        changes.push_back({{"by", it->author}, {"when", format_time(it->time)}, {"why", it->text},
                           {"version", short_hash(it->def_hash)}});
    if (!changes.empty()) j["recent_changes"] = changes;
  }
  std::string next;
  // The hub is ahead of this store: the text here may not be the text as it is now.
  if (!hub_head.empty() && !r.store().has(hub_head)) {
    j["hub_ahead"] = true;
    next = "The hub has commits this store has not pulled, so the original given here may be out of date: call "
           "hs_pull now, then hs_lock again, and base your change on the text you are given then. ";
  }
  next += lock_terms(r, held) + " To write: " +
          (file ? "hs_write_blob {file, key, original, code, reason}" : "hs_edit_def {name, key, original, code, reason}") +
          ", with original exactly as given here. If you had this before and lost the lock, or waited in the queue "
          "for it, the original here is the text as it is now: compare it with what you had (recent_changes, hs_log, "
          "hs_diff) and merge your change into it.";
  j["next"] = next;
  return j;
}

json lock_row(const LockInfo& l) {
  return {{"name", lock_shown(l.target, l.name)}, {"holder", l.holder}, {"work", l.work}, {"until", format_time(l.expires)},
          {"expires_in_seconds", lock_seconds_left(l)}, {"waiting", l.waiting}};
}

// After a write under a lock others are queued for: say so, with the time left.
void note_waiting(Repo& r, json& out, const LockInfo& held) {
  if (held.waiting <= 0 || !out.is_object()) return;
  out["lock"] = {{"waiting", held.waiting}, {"expires_in_seconds", lock_seconds_left(held)},
                 {"until", format_time(held.expires)}, {"note", lock_terms(r, held)}};
}
    // hs_build and hs_run: build the project in its build tree, run one of its
    // [run] programs there, or (hs_run with no name) say which programs there are.
    json build_or_run(Repo& r, const std::string& t, const json& a) {
      if (t == "hs_build") return build_project(r);
      if (!a.contains("name")) return {{"programs", run_programs(r)}};
      std::vector<std::string> args;
      for (auto& x : a.value("args", json::array())) args.push_back(x.get<std::string>());
      return run_named(r, a["name"].get<std::string>(), args);
    }

}  // namespace

json McpServer::tool_list() {
  json name = prop("string", "Definition name: 'file.py:Class.method', 'module.Class.method' or a unique short name");
  json reason = prop("string", "Why: the request or design context behind this change (kept in the definition's context history)");
  std::string need_desc = std::string(
      "If another agent has it checked out: the change you need from them, logged to them as a request they must "
      "implement before committing it. ") + kNeedGuide;
  json need_prop = {{"type", "string"}, {"description", need_desc}};
  json need_test_file = prop("string", "With need: the test file your test belongs in (e.g. tests/test_ops.py)");
  json need_test_code = prop("string", "With need: test code proving the change; added and linked when they accept");
  json lock_key_prop = prop("string", "The key of your lock, as hs_lock (or hs_editor_checkout acquire) gave it");
  json original_prop = prop("string", "The original text your change is based on, exactly as it was given to you with the "
                                      "lock. The write is refused if it is no longer the stored text");
  return json::array({
      tool("hs_version",
           "What this is and which version: the program (the local client hs, or the hub hshub when you are "
           "connected to a hub's MCP endpoint), its version and build, the platform it runs on and the store format "
           "it reads. On a hub it also lists the client downloads the hub hands out."),
      tool("hs_update_check",
           "Whether the hub hands out a newer client than the one in use. From a local client: compares this client "
           "with its hub. On a hub's endpoint: say which client you run (platform, version, build, as hs version "
           "--json prints them). Answers update_available and, when there is one, the command that installs it. "
           "Nothing is ever updated by itself.",
           {{"platform", prop("string", "On a hub: the client's platform, e.g. macos-arm64, windows-x64, linux-x64")},
            {"version", prop("string", "On a hub: the client's version")},
            {"build", prop("string", "On a hub: the client's build")},
            {"program", prop("string", "hs (default) or hshub")}}),
      tool("hs_client_setup",
           "How to get the client tools onto a machine and work locally against this hub: the install command for "
           "macOS, Linux or Windows (it downloads hs from the hub and puts it on the PATH), the downloads with "
           "checksums, how to clone the project into a local store, the MCP configuration for the local tools, and "
           "the steps of the work loop ending in a push back to this hub. Ask for this when you are connected to a "
           "hub and want to build, run tests or edit on your own machine.",
           {{"os", prop("string", "The machine's system: macos | linux | windows (all three when left out)")},
            {"project", prop("string", "The project to work on (default: the one this endpoint is for)")}}),
      tool("hs_diagnostics", "Read recent structured operation logs. Source text and credentials are excluded.", {{"limit", prop("integer", "Recent events, up to 500")}}),
      tool("hs_state", "Read the current namespace and commit IDs for efficient editor refresh."),
      tool("hs_files", "List stored file paths and hashes without rendering to disk.", {{"prefix", prop("string", "Path prefix")}}),
      tool("hs_read_file", "Read a virtual file and its stored regions; positions are zero-based UTF-16.", {{"file", prop("string", "Stored file path")},{"ref",prop("string","work | head | head~N | @history | commit")}}, {"file"}),
      tool("hs_queue", "Authoritative holders and ordered waiting lists, highest priority then oldest.", {{"target", prop("string", "Optional lineage or fragment ID")}}),
      tool("hs_editor_checkout", "Acquire, queue for, or release a virtual document region. acquire returns the lock's key, how long it lasts before it expires, and the region's original text: write within that time. queue (when another agent holds it) returns your place and how long to wait: run the hs delay command it gives, then acquire again.", {{"file",prop("string","Stored file path")},{"target",prop("string","Region ID")},{"action",prop("string","acquire | queue | release")}}, {"file","target","action"}),
      tool("hs_editor_save", "Save a region you hold the lock on: the lock's key, the original text you based the change on, and the new text. Refused, with what to do next, if the key is not the key of your lock or the original is no longer the stored text.", {{"file",prop("string","Stored file path")},{"target",prop("string","Region ID")},{"key",lock_key_prop},{"original",original_prop},{"code",prop("string","Updated region text")},{"reason",reason},{"base",prop("string","Optional: the region's full hash before editing, checked as well")}}, {"file","target","key","original","code","reason"}),
      tool("hs_import_files", "Atomically import1-1000 external files with one index update.64MiB aggregate decoded limit; current base hashes and whole-file ownership required; no server filesystem paths read.",
           {{"files",{{"type","array"},{"minItems",1},{"maxItems",1000},{"items",{{"type","object"},
             {"properties",{{"file",prop("string","Project-relative path")},{"base",prop("string","Current hash or empty for creation")},
               {"content",prop("string","UTF8 text or canonical base64")},{"encoding",{{"type","string"},{"enum",{"utf8","base64"}}}}}},
             {"required",{"file","base","content","encoding"}}}}}},{"reason",reason}}, {"files","reason"}),
      tool("hs_import_file", "Import external source or artifact bytes into the store. Parsed languages use the same definition/index pipeline as CLI import. No server filesystem path is read. Updates require the current file hash and whole-file checkout; use region edits for ordinary development.",
           {{"file",prop("string","Project-relative stored path")},{"base",prop("string","Current file hash; empty only for creation")},
            {"content",prop("string","UTF-8 text or canonical base64, maximum 256 MiB decoded")},
            {"encoding",{{"type","string"},{"enum",{"utf8","base64"}}}},{"reason",reason}},
           {"file","base","content","encoding","reason"}),
      tool("hs_write_blob", "Store UTF-8 text for unparsed files, including docs and editor metadata, without importing disk files. To change a stored file, lock it first (hs_lock with 'file:<path>') and send the lock's key and the original text; to create one, send an empty original (no key needed: the answer carries the key of the lock you get on it).", {{"file",prop("string","Stored file path")},{"key",lock_key_prop},{"original",prop("string","The file's text as you read it with the lock; empty to create a file")},{"code",prop("string","Contents")},{"reason",reason}}, {"file","original","code","reason"}),
      tool("hs_status", "Branch, uncommitted changes, locks, verification state."),
      tool("hs_find", "Search definitions by words in names, signatures and docstrings.",
           {{"query", prop("string", "Search words")}}, {"query"}),
      tool("hs_list", "List definitions, optionally under a file or name prefix.",
           {{"prefix", prop("string", "e.g. 'pkg/mod.py' or 'pkg/mod.py:Server'")}}),
      tool("hs_view", "Source code of one definition.", {{"name", name}}, {"name"}),
      tool("hs_context",
           "Everything about a definition: code, signature, comment regions, context history "
           "(original request, design notes, change reasons), linked tests and suite hash, callers, "
           "callees, commit history, lock. Start here before changing code.",
           {{"name", name}}, {"name"}),
      tool("hs_graph",
           "Query the call graph. callers/callees: direct; reach: everything it calls to depth; "
           "impact: everything that depends on it; path: call chain from name to 'to'; "
           "unused, cycles, entry: project-wide.",
           {{"query", {{"type", "string"}, {"enum", {"callers", "callees", "reach", "impact", "path", "unused", "cycles", "entry"}}}},
            {"name", name}, {"to", prop("string", "Target for 'path'")},
            {"depth", prop("integer", "Depth for reach/impact (default 3)")}},
           {"query"}),
      tool("hs_lock",
           "Lock (check out) definitions so no other agent can change them, and get what a write needs: the "
           "lock's key, how long the lock lasts before it expires, and the original text as it is now. Make your "
           "change and write it within that time (hs_edit_def with that key and original). The time is fixed "
           "from the moment the lock is taken: nothing renews or extends it, and locking it again while you hold "
           "it gives the same key and the same end. So write, verify, commit and (with a hub) push before then. "
           "After that you lock it again - at once while nobody is waiting, otherwise (waiting > 0) from the back "
           "of the queue, since the lock went to the next agent - and merge your change into "
           "the original you are given then (recent_changes says how it got there). A whole file is locked as "
           "'file:<path>'. The order of a file's blocks is locked as 'layout:<path>': you get its key and the "
           "layout as it is, only you can move rows in that file (hs_move) while you hold it, it lasts a much "
           "shorter time, and you release it yourself (hs_unlock, or done on the last move) the moment the order "
           "is right. If another agent holds what you ask for, you are put in the queue for the lock and told "
           "when to look again: soon when you are next in line (the holder lets go as soon as its change is in; "
           "the wait doubles each time you ask and it is still held), when the lock has run its time when others "
           "are ahead of you. Run the command given (hs delay --retest-in <seconds> ...) in your shell; it returns "
           "when the time is up, or sooner once the lock is handed to you (the delay takes it for you, and its "
           "time starts then), then call hs_lock again immediately for its key and the text. Or pass need: it is "
           "logged to the holder as a change request they must implement before committing it, and you carry on "
           "with other work.",
           {{"names", str_array("Definitions to lock ('file:<path>' for a whole file, 'layout:<path>' for the order of its blocks)")},
            {"need", need_prop},
            {"test_file", need_test_file}, {"test_code", need_test_code}},
           {"names"}),
      tool("hs_unlock", "Release locks. A layout lock ('layout:<path>') is released this way as soon as the order is right.", {{"names", str_array("Definitions to unlock ('file:<path>', 'layout:<path>')")}, {"all", prop("boolean", "Release all checkouts held by this agent")}, {"force", prop("boolean", "Break another agent's lock")}}),
      tool("hs_locks", "List active locks, with the seconds left on each (a lock's end is fixed when it is taken) and how many agents are waiting for it."),
      tool("hs_edit_def",
           "Replace a definition's code. You must hold its lock: send the lock's key, the original text you based "
           "the change on (both from hs_lock) and the new code. Refused, with what to do next, if another agent "
           "holds the lock (wait with hs delay for what is left on it, then lock again), if your lock ran out or "
           "the key is from an earlier lock (lock again), or if original is no longer the stored text (it changed "
           "without you: lock again to fetch the new text, find out why, and merge). The code may contain several "
           "definitions (e.g. split into helpers): the one keeping the name keeps its identity, history and tests.",
           {{"name", name}, {"key", lock_key_prop}, {"original", original_prop},
            {"code", prop("string", "New source code for the definition")}, {"reason", reason}},
           {"name", "key", "original", "code", "reason"}),
      tool("hs_add_def", "Add new definitions to a file (created if missing), optionally inside a class and after a member.",
           {{"file", prop("string", "File path, e.g. 'pkg/mod.py'")}, {"container", prop("string", "Class path inside the file, e.g. 'Server'")},
            {"after", prop("string", "Member to insert after")}, {"code", prop("string", "Source code")}, {"reason", reason}},
           {"file", "code", "reason"}),
      tool("hs_delete_def",
           "Delete a definition you hold the lock on: send the lock's key and the original text (both from "
           "hs_lock). Refused like hs_edit_def if the key or the original no longer holds.",
           {{"name", name}, {"key", lock_key_prop}, {"original", original_prop}, {"reason", reason}},
           {"name", "key", "original"}),
      tool("hs_layout",
           "The rows of a file in order: its definitions and the texts between them (comments, includes, blank "
           "lines, the opening and closing lines of a class), each with the name hs_move takes: a definition's "
           "name, or text:<id>.",
           {{"file", prop("string", "File path")}}, {"file"}),
      tool("hs_move",
           "Move blocks within their file: definitions or texts, to before or after another row, or up or down by "
           "a number of rows. Only where they stand is written, not their content, so you need no lock on the "
           "blocks. Blocks added by several agents at one place stand in an order nobody chose: this puts it "
           "right. Several blocks end up next to each other in the order given. Past the first or last row of a "
           "class a block leaves it. Every move is made under the layout lock of its file, so two agents never "
           "rearrange one file at once. One move: just call this - the lock is taken for the call and released. "
           "Several moves: hs_lock 'layout:<path>' first, pass its key with each move and done: true with the last "
           "(or hs_unlock it) - release it yourself, do not let it run out. If another agent holds the layout (or "
           "the whole file) you are queued and told when to look again; nothing is moved. Refused while another "
           "agent holds the class around the place.",
           {{"blocks", str_array("Rows to move: definition names or text:<id> (from hs_layout)")},
            {"before", prop("string", "Put them before this row")}, {"after", prop("string", "Put them after this row")},
            {"up", prop("integer", "Move them up by this many rows")}, {"down", prop("integer", "Move them down by this many rows")},
            {"key", prop("string", "The key of your layout lock on the file (hs_lock 'layout:<path>'), when you hold one")},
            {"done", prop("boolean", "Release your layout lock after this move: the order is as you want it")},
            {"reason", reason}},
           {"blocks"}),
      tool("hs_tests", "Linked test cases of a definition, its suite hash, and suggested tests.", {{"name", name}}, {"name"}),
      tool("hs_link_tests", "Link test cases to a definition (many tests per definition).",
           {{"name", name}, {"tests", str_array("Test definitions")}}, {"name", "tests"}),
      tool("hs_unlink_tests", "Unlink test cases from a definition.", {{"name", name}, {"tests", str_array("Test definitions")}}, {"name", "tests"}),
      tool("hs_missing_tests", "Functions and methods that have no test cases."),
      tool("hs_note", "Add a comment about a line region of a definition (stored beside the code; regions may overlap).",
           {{"name", name}, {"from", prop("integer", "First line (1-based)")}, {"to", prop("integer", "Last line")}, {"text", prop("string", "The comment")}},
           {"name", "from", "to", "text"}),
      tool("hs_why", "Record context for a definition: the original request, a design snippet, or a change reason.",
           {{"name", name}, {"text", prop("string", "Context text")},
            {"kind", {{"type", "string"}, {"enum", {"origin", "design", "change", "note"}}}},
            {"source", prop("string", "Where it came from, e.g. 'docs/DESIGN.md#locks'")}},
           {"name", "text"}),
      tool("hs_diff", "Per-definition diff (line-by-line inside each). Default: last commit to working state.",
           {{"name", name}, {"from", prop("string", "work | head | head~N | @<history id> | <commit>")}, {"to", prop("string", "Same forms")}}),
      tool("hs_verify", "Check policy and run the linked tests of changed definitions. Required before push. A project "
           "new to the hub has everything changed, so its whole test suite runs: that can take long, and tests that "
           "cannot pass on this machine for a reason that is not your change are recorded with hs_tests_known. "
           "It tests the state your commit will take: the last commit plus your own changes (or the named ones), "
           "without other agents' uncommitted changes; left_uncommitted lists what is not part of it.",
           {{"all", prop("boolean", "Check every definition")},
            {"names", {{"type", "array"}, {"items", {{"type", "string"}}},
                       {"description", "Only these changes of yours: the same names you will give hs_commit"}}}}),
      tool("hs_commit",
           "Commit what you wrote: your own uncommitted changes, never another agent's (those stay in the "
           "working state, listed in left_uncommitted). With names, only the named ones: commit what you "
           "consider final and leave the rest of yours uncommitted. To take over a change another agent "
           "left behind, lock it and name it. The message must describe what changed and why. Returns the "
           "line-by-line diff it committed (capped; hs_show for the rest) so you can confirm it. "
           "Refused while other agents' change requests are open on definitions you changed, unless "
           "resolves lists them (make their change first) or you decline them.",
           {{"message", prop("string", "Description of the change")},
            {"names", {{"type", "array"}, {"items", {{"type", "string"}}},
                       {"description", "Only these of your changes: qualified definition names, or a file path for "
                                       "everything of yours in that file. Omit to commit all of yours."}}},
            {"keep_locks", prop("boolean", "Keep server checkouts through local testing and push; release explicitly when finished")},
            {"resolves", {{"type", "array"}, {"items", {{"type", "integer"}}},
                          {"description", "Ids of requests this commit makes the change for"}}}},
           {"message"}),
      tool("hs_work",
           "Your work item: the feature, bug fix or chore your locks, requests and commits are for. "
           "action start (id, title for a new one, kind, priority, link), status (default: your item, "
           "locks, requests to and from you), list, done, abandon.",
           {{"action", {{"type", "string"}, {"enum", {"status", "start", "list", "done", "abandon"}}}},
            {"id", prop("string", "Work item id, e.g. FEAT-12 or BUG-7")},
            {"title", prop("string", "What it is for")},
            {"kind", {{"type", "string"}, {"enum", {"feature", "bug", "chore"}}}},
            {"priority", prop("integer", "Higher goes first in lock queues (default bug 2, feature 1, chore 0)")},
            {"link", prop("string", "Ticket URL")},
            {"all", prop("boolean", "list: include closed items")}}),
      tool("hs_requirements_record",
           (std::string("Record what was asked, and break it down into requirements the code is built from. Call "
                        "this when a person asks for a feature, a fix or a change, before building it. prompt: their "
                        "words as given, in full. requirements: the pieces of work, each one something a single "
                        "agent can finish and prove. They are served to whichever agent asks for work next, which "
                        "may be an agent that never saw this conversation and has only what you write here. ") +
            kRequirementGuide + " Difficulty: " + kDifficultyScale).c_str(),
           {{"prompt", prop("string", "The request as the person gave it, word for word (or 'P-<n>' to add "
                                      "requirements to a prompt recorded before)")},
            {"author", prop("string", "Who asked: the person's name")},
            {"source", prop("string", "Where it was asked: 'chat', a ticket URL, a document")},
            {"requirements",
             {{"type", "array"}, {"minItems", 1},
              {"items",
               {{"type", "object"},
                {"properties",
                 {{"title", prop("string", "What it is, in a few words")},
                  {"statement", prop("string", "What must be true when it is met, and why it is wanted")},
                  {"checks",
                   {{"type", "array"}, {"minItems", 1},
                    {"description", "How to tell it is met: each something that can be tested"},
                    {"items",
                     {{"type", "object"},
                      {"properties",
                       {{"text", prop("string", "What to do and what must be seen: an input and its output, an "
                                                "error for a bad case, a state after a command")},
                        {"tests", str_array("Test definitions that prove it, when they exist already (e.g. "
                                            "tests/test_ops.py:test_mul_negative). Usually left out: writing "
                                            "them is a piece of the work, handed out with the requirement")}}},
                      {"required", {"text"}}}}}},
                  {"brief", prop("string", "The work order for the agent that takes it: where the code is (files, "
                                           "definitions), what exists already, what to add or change, what must "
                                           "not change, how to test it")},
                  {"difficulty", {{"type", "integer"}, {"minimum", 1}, {"maximum", 5}, {"description", kDifficultyScale}}},
                  {"difficulty_why", prop("string", "What makes it that hard, or that easy")},
                  {"kind", {{"type", "string"}, {"enum", {"feature", "bug", "chore"}}}},
                  {"priority", prop("integer", "Higher is served first (default bug 2, feature 1, chore 0)")},
                  {"depends", str_array("Requirements that must be implemented and on the shared branch first: ids, "
                                        "or '#<n>' for the n-th requirement of this call")},
                  {"scope", str_array("Files and definitions it is expected to touch")},
                  {"id", prop("string", "Its id, if it has one elsewhere (default REQ-<n>)")}}},
                {"required", {"title", "statement", "checks", "brief", "difficulty", "difficulty_why"}}}}}}},
           {"prompt", "requirements"}),
      tool("hs_requirements",
           "The requirements of the project: id, title, state (open, claimed and by whom, implemented with date and "
           "commit, blocked with its question), difficulty, checks met, what each waits for, and whether changes "
           "need a requirement here (policy). Without arguments: everything not finished.",
           {{"status", {{"type", "string"}, {"enum", {"open", "claimed", "implemented", "blocked", "dropped"}}}},
            {"all", prop("boolean", "Include the finished ones (implemented and landed, dropped)")},
            {"prompt", prop("integer", "Only those recorded from this prompt")}}),
      tool("hs_requirement",
           "One requirement in full: the prompt it came from, statement, checks with their evidence, the brief, "
           "difficulty, what it depends on, the commits made for it, and its scratch pad. Without id: the one you hold.",
           {{"id", prop("string", "Requirement id (default: the one you hold open)")}}),
      tool("hs_requirement_claim",
           "Ask for work: take a requirement and lock it for you, for the piece of work it needs next. A requirement "
           "is three pieces, each handed out on its own: build (write the code), tests (write test definitions that "
           "prove each check; by the builder or anyone else), evaluate (an agent that did neither runs the tests and "
           "judges every check: passed, it is implemented; not passed, it goes back with the findings). Without id "
           "you are given the next piece that can be worked on: highest priority, then what is nearest to done, then "
           "oldest; everything it depends on implemented and on the shared branch; within the difficulty and the "
           "kinds of work you ask for. The answer's work says which piece is yours, and next what to do; with it "
           "comes the whole work order: prompt, statement, checks and their tests, brief, the scratch pad and "
           "commits of whoever worked on it before. It is yours while you keep it open: the claim runs for the "
           "project's claim time and every lock, save, commit and note under it renews it; one nobody kept open "
           "lapses and goes to the next agent. An agent holds one requirement at a time; calling this again while "
           "you hold one gives you that one back (so a restarted agent carries on). It becomes your work item.",
           {{"id", prop("string", "A requirement to take (default: the next piece of work that can be done)")},
            {"work", {{"type", "array"}, {"items", {{"type", "string"}, {"enum", {"build", "tests", "evaluate"}}}},
                      {"description", "The kinds of work you take (default: any). An agent that only evaluates "
                                      "asks for [\"evaluate\"]; one that only writes tests is given tests even "
                                      "before the code is there"}}},
            {"max_difficulty", {{"type", "integer"}, {"minimum", 1}, {"maximum", 5},
                                {"description", "Take nothing harder than this"}}},
            {"min_difficulty", {{"type", "integer"}, {"minimum", 1}, {"maximum", 5},
                                {"description", "Take nothing easier than this"}}},
            {"wait", prop("integer", "Seconds to wait for one to become available when none is (max 50)")}}),
      tool("hs_requirement_note",
           "Write on a requirement's scratch pad. Notes are kept with the requirement in order and given to whoever "
           "works on it next. Write what an agent starting with an empty context needs: the plan, what you found in "
           "the code, decisions and why, what is done, what is half done and where, what to do next. Write as you "
           "go, not at the end: a claim can lapse at any time. A note on the one you hold renews your claim.",
           {{"text", prop("string", "The note")},
            {"id", prop("string", "Requirement id (default: the one you hold open)")}},
           {"text"}),
      tool("hs_requirement_update",
           "Act on a requirement (default: the one you hold). done: your piece of the work is finished - building: "
           "the code is committed (no_change with a summary if nothing had to change); writing tests: every check "
           "names tests that are committed; evaluating: every check passed, and the requirement is implemented. "
           "tests: these test definitions prove check n (when building or writing tests). run: evaluating - run "
           "the tests of every check now, in your store; only your own run counts. check: evaluating - your "
           "verdict on check n: met true (its tests passed in your run and really show it) or met false with "
           "evidence of what failed. reject: evaluating - it does not pass; to says what must be done again "
           "(build, tests or both) and note what you found; it is handed out again. keep: renew your claim when "
           "you only read or run tests for a long time. release: give it up unfinished, with a handoff note. "
           "block: nobody can go on until a person answers question. unblock: the answer; it is open again. "
           "change: record a commit as made for it (commits made while you hold it are recorded by themselves). "
           "amend: change its fields. drop: not wanted any more. reopen: it was implemented or dropped and is "
           "wrong or wanted again.",
           {{"action", {{"type", "string"},
                        {"enum", {"done", "tests", "run", "check", "reject", "keep", "release", "block", "unblock",
                                  "change", "amend", "drop", "reopen"}}}},
            {"id", prop("string", "Requirement id (default: the one you hold open)")},
            {"check", prop("integer", "tests / check: which check, from 1")},
            {"tests", str_array("tests: the test definitions that prove that check")},
            {"met", prop("boolean", "check: passed (default true) or failed")},
            {"evidence", prop("string", "check: what you saw - required when it failed")},
            {"to", {{"type", "string"}, {"enum", {"build", "tests", "both"}},
                    {"description", "reject: what must be done again"}}},
            {"summary", prop("string", "done: what was done, in a line or two")},
            {"no_change", prop("boolean", "done (building): nothing had to change (say why in summary)")},
            {"note", prop("string", "release: the handoff. reject: what you found - what failed, with which "
                                    "input, what was expected")},
            {"force", prop("boolean", "release: take it from the agent that holds it")},
            {"question", prop("string", "block: what a person must answer, what you tried, what the choices are")},
            {"answer", prop("string", "unblock: the answer")},
            {"reason", prop("string", "drop / reopen: why")},
            {"commit", prop("string", "change: the commit (head, head~N or a hash prefix)")},
            {"fields", {{"type", "object"},
                        {"description", "amend: any of title, statement, brief, checks, difficulty, difficulty_why, "
                                        "kind, priority, depends, scope"}}}},
           {"action"}),
      tool("hs_request",
           "A definition you need is locked by another agent: log what you need instead of waiting. "
           "kind change (default): the holder must make your change (or decline) before committing it; "
           "give test code and its file and they become tests of the definition, so both agents' "
           "tests must pass. kind lock: queue for the lock; it is yours when released. hs_inbox "
           "tells you when it is done.",
           {{"name", name}, {"need", prop("string", "The change you need, precisely")},
            {"kind", {{"type", "string"}, {"enum", {"change", "lock"}}}},
            {"test_file", prop("string", "File for the test code, e.g. tests/test_ops.py")},
            {"test_code", prop("string", "Test functions that must pass after the change")}},
           {"name"}),
      tool("hs_requests", "Open requests to and from you (all: everyone's; closed: include finished ones).",
           {{"all", prop("boolean", "Everyone's")}, {"closed", prop("boolean", "Include finished")}}),
      tool("hs_request_respond",
           "Answer a request: accept (adds the requester's tests and links them; then make the change and "
           "hs_commit with resolves), decline (with a reason; the requester is queued for the lock), "
           "or cancel one of your own.",
           {{"id", prop("integer", "Request id")},
            {"action", {{"type", "string"}, {"enum", {"accept", "decline", "cancel"}}}},
            {"reason", prop("string", "Why (needed to decline)")}},
           {"id", "action"}),
      tool("hs_use_key",
           "Present the access key your orchestrator gave you for your work item. On a project with keys, "
           "locking, editing, requests and pushing need it. You then act as that work item, so you carry on "
           "with its locks and requests even if another agent started the work.",
           {{"key", prop("string", "The key, hsk_...")}}, {"key"}),
      tool("hs_inbox",
           "Your events since you last looked: requests on what you hold, answers to yours, locks handed "
           "to you, requests done (pull to get the change). wait: seconds to wait for one.",
           {{"wait", prop("integer", "Seconds to wait if there is nothing yet (max 60)")},
            {"peek", prop("boolean", "Don't mark them as seen")}}),
      tool("hs_show",
           "Review one commit: message, author, verification, review flag (unreviewed / AI / human), "
           "line-by-line diff of every changed function and module code, per-function test summary "
           "(e.g. '18/20 passed'), and its reviews.",
           {{"commit", prop("string", "head (default), head~N, or a commit hash prefix")},
            {"max_lines", prop("integer", "Cap on diff lines returned (default 600, 0 = all)")}}),
      tool("hs_review",
           "Record your review of a commit (recorded as an AI review). Read it with hs_show first. "
           "Human approval is separate and never required; this records that an AI looked.",
           {{"commit", prop("string", "head (default), head~N, or a commit hash prefix")},
            {"verdict", {{"type", "string"}, {"enum", {"approved", "changes_requested", "comment"}}}},
            {"summary", prop("string", "What you checked and found (needed unless approving)")},
            {"comments", {{"type", "array"},
                          {"description", "Line comments: [{name, line, text}] (line within the definition)"},
                          {"items", {{"type", "object"}}}}}},
           {"verdict"}),
      tool("hs_reviews",
           "Review flags of recent commits on this branch (unreviewed, AI reviewed, human reviewed or "
           "approved), or the reviews of one commit.",
           {{"commit", prop("string", "One commit (optional)")}, {"limit", prop("integer", "Commits to list (default 20)")}}),
      tool("hs_test_summary",
           "Test results per function: '20/100 passed, 3 failed' for each, failing ones first, without "
           "listing individual tests.",
           {{"prefix", prop("string", "Only definitions under this file or name prefix")},
            {"only_problems", prop("boolean", "Only functions with failing, unrun or missing tests")}}),
      tool("hs_log", "Commit log, or the commits that changed one definition.",
           {{"name", name}, {"limit", prop("integer", "Max entries (default 20)")}}),
      tool("hs_history", "Lifecycle steps (import, update, commit, verify, rollback) with ids for rollback.",
           {{"limit", prop("integer", "Max entries (default 30)")}}),
      tool("hs_rollback", "Restore the working state of a history step. The current state stays in history.",
           {{"id", prop("integer", "History id")}}, {"id"}),
      tool("hs_render", "Generate normal source files into a folder (for building, running, or git).",
           {{"out", prop("string", "Output folder (default 'out')")}}),
      tool("hs_build", "Build the project: writes the working state as source files into .hs/build/tree (only "
           "changed files are rewritten) and runs the [build] command of .hs/config.toml there. Answers status "
           "(passed | failed), exit_code, seconds and the last part of the output. One build at a time; a build "
           "waits until the programs started with hs_run have ended."),
      tool("hs_run", "Run a program named in [run] of .hs/config.toml in the build tree, as the last hs_build left "
           "it, and wait for it to end. Answers status, exit_code, seconds and the last part of its output. With no "
           "name: the programs there are. A run of many minutes is better started from a shell (hs run <name>), "
           "which prints the output as it comes.",
           {{"name", prop("string", "The program's name in [run]")},
            {"args", {{"type", "array"}, {"items", {{"type", "string"}}},
                      {"description", "Arguments added to the program's command, in order"}}}}),
      tool("hs_pull", "Fetch from the hub and fast-forward; also receives the hub's locks. Do this before starting work.",
           {{"remote", prop("string", "Remote name (default 'origin')")}}),
      tool("hs_push", "Send verified commits to the hub (run hs_verify and hs_commit first). Your locks travel with it.",
           {{"remote", prop("string", "Remote name (default 'origin')")}}),
      tool("hs_remotes", "Configured hubs (remotes)."),
      tool("hs_tests_pending",
           "The test runs pushes left out, by the environment the tests are for. A change is verified on one "
           "machine; the tests it called for that are for other environments (hs_tests_env) were not performed "
           "there, so each is owed a run where it is for. For every one: since when, whose push left it out and from "
           "what machine, whether it was run since and failed (with what it said), and can_run_here. hs_verify on a "
           "machine a test is for, once it has that push (hs_pull), runs it and reports the result: passed on "
           "committed code settles it; failed marks it and tells the agent that pushed. An owed test that fails does "
           "not fail your verification unless your own change reaches it.",
           json::object()),
      tool("hs_tests_env",
           "The environments tests should pass in. A test can be flagged with operating systems (macos, windows, "
           "linux) and with names of your own for what only some machines have (private-data, gpu; a machine "
           "declares those in [tests] environments of its .hs/config.toml). A flagged test must pass on a machine "
           "that runs one of the systems it names (any, if it names none) and has every other name; anywhere else "
           "hs_verify does not perform it and lists it in other_environments with why (\"for windows; this "
           "machine is macos\"), so the result of a push says which tests were not run. A test with no flag must "
           "pass everywhere, and no flag excuses a test on a machine it is for. list (default): this machine's "
           "environments and the rules; set: tests (names or globs such as \"pipeline/tests/test_win.py:*\"), or "
           "failing: true for the tests that failed in the last hs_verify (with tests: those of them they match), "
           "and env; clear: tests (the rules as listed). The rules are one stored file (hs-test-environments.txt), "
           "committed and pushed like code. Where a test run was already made of this state it counts for the "
           "changed rules: the answer says whether verification passes now.",
           {{"action", prop("string", "list (default) | set | clear")},
            {"tests", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Test names or globs (set); rules as listed (clear)"}}},
            {"failing", prop("boolean", "set: the tests that failed in the last hs_verify of this state")},
            {"env", prop("string", "set: where the tests should pass, with commas: macos, windows, linux, and other names")},
            {"reason", prop("string", "set: why, when it is not plain from the environment")}}),
      tool("hs_tests_known",
           "Tests this project knows to fail, and why. For a test that should pass where you work and cannot, for a "
           "reason that is not your change and that you cannot fix there (a test for another operating system, or "
           "one that needs what only some machines have, is flagged with hs_tests_env instead). hs_verify still runs it; where its rule applies its "
           "failure is reported as known and does not fail verification, and when it passes again you are told to "
           "take the rule off. Not for a test your change broke, a package you can install or a wrong [tests] "
           "command: fix those. list (default); add: tests (names or globs such as \"pipeline/tests/test_win.py:*\") "
           "or failing: true for every test that failed in the last hs_verify of this state (with tests: only the "
           "failing ones they match, so each cause gets its own reason), with a reason, and on "
           "(macos, windows, linux) when it fails only there; remove: tests (the rules as listed) or passing: true "
           "for rules whose tests passed in the last hs_verify. The rules are one stored file (hs-known-failures.txt), "
           "committed and pushed like code. Where a test run was already made of this state it counts for the "
           "changed rules, so the tests need not all run again: the answer says whether verification passes now.",
           {{"action", prop("string", "list (default) | add | remove")},
            {"tests", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Test names or globs (add); rules as listed (remove)"}}},
            {"failing", prop("boolean", "add: every test that failed in the last hs_verify of this state")},
            {"passing", prop("boolean", "remove: every rule whose tests passed here in the last hs_verify")},
            {"reason", prop("string", "add: why the test cannot pass, in a sentence someone else can check")},
            {"on", prop("string", "add: where it is known to fail: macos, windows, linux (commas for several); omit for everywhere")}}),
      tool("hs_git_ignore",
           "Keep paths in hashstash but out of git: list the rules, add one (a path, folder or glob such as "
           "secrets/, *.env, config/local.toml; a reason is required) or remove one. Rules are committed and "
           "synced like code; publishing to git leaves matching files out.",
           {{"action", prop("string", "list (default) | add | remove")},
            {"pattern", prop("string", "Path, folder or glob")},
            {"reason", prop("string", "Why it stays out of git (add)")}}),
      tool("hs_publish", "Render the branch into the configured git working copy, commit and push it to git.",
           {{"branch", prop("string", "Branch (default: current)")}}),
      tool("hs_cleanup_plan",
           "What a cleanup would delete from stored history, without deleting anything: old versions of files "
           "matching path patterns (purge; .gitignore rules, a later \"!pattern\" exempts) and objects nothing "
           "retained refers to any more (unreachable). Files in a current state (branch head, working state) keep "
           "their current version. Returns a confirm token for hs_cleanup.",
           cleanup_props(false)),
      tool("hs_cleanup",
           "Delete what hs_cleanup_plan reported, on the record. Needs that plan's confirm token (refused if "
           "anything changed since, or the options differ) and a reason. Who ran it, how that identity was "
           "established (declared name or checked access key), when and why are recorded, with a tombstone for "
           "every deleted object (hs_deletions). On a hub it needs an orchestrator key unless the hub project's "
           "[cleanup] who says otherwise.",
           cleanup_props(true), {"confirm", "reason"}),
      tool("hs_deletions",
           "Deletion records: what was deleted from stored history, by whom (and whether that identity was "
           "verified), when and why.",
           {{"after", prop("integer", "Only records with a higher id")},
            {"limit", prop("integer", "How many, newest first (default 50, at most 1000)")}}),
  });
}

json McpServer::call_tool(const std::string& t, const json& a) {
  Repo& r = repo_;
  if (t == "hs_version" || t == "hs_update_check" || t == "hs_client_setup") {
    if (dist_) {  // on a hub
      if (t == "hs_version") {
        json j = dist_->version(hub_url_);
        j["project"] = hub_project_;
        return j;
      }
      if (t == "hs_update_check")
        return dist_->update_check(hub_url_, a.value("program", "hs"), a.value("platform", ""), a.value("version", ""),
                                   a.value("build", ""));
      return dist_->client_setup(hub_url_, a.value("project", hub_project_), a.value("os", ""));
    }
    // A local client: what it is itself, and what its hub says.
    const BuildInfo& me = build_info();
    auto origin = remote_url(r, "origin");
    if (t == "hs_version") {
      json j = version_json("hs");
      j["executable"] = own_executable();
      j["project"] = r.config().project;
      j["store"] = to_generic(r.hs_dir() / "store.db");
      if (origin) j["hub"] = *origin;
      j["next"] = origin ? "hs_update_check asks the hub whether it hands out a newer client"
                         : "this store has no hub (no remote named origin), so there is nowhere to ask for updates";
      return j;
    }
    if (!origin)
      throw std::runtime_error("this store has no hub (no remote named origin): clients are handed out by a hub. "
                               "This client is " + version_line("hs"));
    auto [hub, project] = split_remote(*origin);
    auto q = [](const std::string& s) { return url_encode(s); };
    if (t == "hs_update_check") {
      json j = hub_get_json(hub, "/api/update?program=" + q(a.value("program", "hs")) + "&platform=" + q(me.platform) +
                                     "&version=" + q(me.version) + "&build=" + q(me.build));
      j["executable"] = own_executable();
      return j;
    }
    return hub_get_json(hub, "/api/client-setup?project=" + q(a.value("project", project)) + "&os=" +
                                 q(a.value("os", me.os)));
  }
  if (t == "hs_cleanup_plan" || t == "hs_cleanup") {
    CleanupRequest q;
    if (a.contains("paths")) {
      if (a["paths"].is_string()) q.paths.push_back(a["paths"]);
      else
        for (auto& p : a["paths"]) q.paths.push_back(p.get<std::string>());
    }
    q.import_ignore = a.value("import_ignore", false);
    q.unreachable = a.value("unreachable", true);
    q.sizes = a.value("sizes", false);
    q.compact = a.value("compact", false);
    q.reason = a.value("reason", "");
    if (t == "hs_cleanup_plan") return cleanup_plan(r, q);
    return cleanup_apply(r, q, need_str(a, "confirm"));
  }
  if (t == "hs_deletions") return {{"deletions", deletion_records(r.store(), a.value("after", 0LL), a.value("limit", 50))}};
  auto qn = [&](const char* key = "name") { return resolve_name(r, need_str(a, key)).qname; };
  if (t == "hs_diagnostics") return {{"directory",to_generic(r.hs_dir()/"logs")},{"events",recent_logs(r.hs_dir()/"logs",a.value("limit",50))}};
  if (t == "hs_state") return {{"namespace",r.work_ns_hash()},{"head",r.head_commit().value_or("")},{"branch",r.branch()},{"agent",r.agent()}};
  if (t == "hs_files") return editor_files(r, a.value("prefix", ""));
  if (t == "hs_read_file") return editor_document(r, need_str(a,"file"), a.value("ref","work"));
  if (t == "hs_queue") return checkout_queues(r, a.value("target",""));
  if (t == "hs_editor_checkout") return editor_checkout(r,need_str(a,"file"),need_str(a,"target"),need_str(a,"action"));
  if (t == "hs_editor_save") return editor_save(r,need_str(a,"file"),need_str(a,"target"),write_arg(a,"key"),write_arg(a,"original"),a.value("code",""),need_str(a,"reason"),a.value("base",""));
  if (t == "hs_import_files") return import_files_payload(r, a.at("files"), need_str(a,"reason"));
  if (t == "hs_import_file") return import_file_payload(r,need_str(a,"file"),a.value("base",""),a.value("content",""),need_str(a,"encoding"),need_str(a,"reason"));
  if (t == "hs_write_blob") return put_blob_text(r,need_str(a,"file"),a.value("key",""),write_arg(a,"original"),a.value("code",""),need_str(a,"reason"));
  if (t == "hs_status") {
    Store& s = r.store();
    auto d = diff_namespaces(s, load_namespace(s, r.head_ns_hash()), r.work_ns());
    json locks = json::array();
    for (auto& l : list_locks(r)) locks.push_back(lock_row(l));
    json j = {{"branch", r.branch()}, {"agent", r.agent()}, {"changes", diff_to_json(s, d, false)},
              {"locks", locks}, {"verified", verification_status(r, r.work_ns_hash())}};
    {
      // Whose each uncommitted change is: hs_commit takes only yours.
      json mine = json::array(), others = json::array();
      for (auto& w : work_changes(r))
        (w.by == r.agent() ? mine : others).push_back({{"name", w.name}, {"change", w.kind}, {"by", w.by}});
      j["yours"] = mine;
      if (!others.empty()) j["not_yours"] = others;
    }
    try {
      json w = work_status(r);
      j["work"] = w["work"];
      j["requests_for_you"] = w["requests_for_you"];
      j["your_requests"] = w["your_requests"];
      j["inbox"] = w["inbox"];
    } catch (std::exception& e) {
      j["work"] = std::string("unavailable: ") + e.what();
    }
    return j;
  }
  if (t == "hs_find") return find(r, need_str(a, "query"));
  if (t == "hs_list") {
    json out = json::array();
    for (auto& row : list_defs(r, a.value("prefix", "")))
      out.push_back({{"name", row.qname}, {"kind", row.kind}, {"hash", short_hash(row.hash)}});
    return out;
  }
  if (t == "hs_view") {
    IndexRow row = resolve_name(r, need_str(a, "name"));
    return {{"name", row.qname}, {"hash", short_hash(row.hash)}, {"code", render_def(r.store(), row.hash)}};
  }
  if (t == "hs_context") return context_of(r, need_str(a, "name"));
  if (t == "hs_graph") {
    std::string q = need_str(a, "query");
    int depth = a.value("depth", 3);
    if (q == "unused") return unused(r);
    if (q == "cycles") return cycles(r);
    if (q == "entry") return entry_points(r);
    if (q == "path") return call_path(r, qn(), qn("to"));
    std::string n = qn();
    if (q == "callers") return callers(r, n);
    if (q == "callees") return callees(r, n);
    if (q == "reach") return reach(r, n, depth, false);
    if (q == "impact") return reach(r, n, depth, true);
    throw std::runtime_error("unknown graph query " + q);
  }
  if (t == "hs_unlock" && a.value("all",false)) return {{"released",release_all(r)}};
  if (t == "hs_lock" || t == "hs_unlock") {
    json out = json::array();
    if (t == "hs_lock") {
      for (auto& n : str_list(a, "names")) out.push_back(lock_for_write(r, a, n));
      return out;
    }
    // Released together: with a hub that is one call to it, however many.
    std::vector<std::string> targets;
    for (auto& n : str_list(a, "names")) {
      std::string target = n, shown = n;
      if (is_layout_lock(n)) {
        target = shown = layout_lock_target(layout_path(n));
      } else if (!starts_with(n, "file:")) {
        IndexRow row = resolve_name(r, n);
        target = row.lineage, shown = row.qname;
      }
      out.push_back({{"unlocked", shown}, {"was_locked", lock_on(r, target).has_value()}});
      targets.push_back(target);
    }
    release_locks(r, targets, a.value("force", false));
    return out;
  }
  if (t == "hs_locks") {
    json out = json::array();
    for (auto& l : current_locks(r)) out.push_back(lock_row(l));
    return out;
  }
  if (t == "hs_work") {
    std::string action = a.value("action", "status");
    if (action == "status") return work_status(r);
    if (action == "start") {
      WorkItem w;
      w.id = need_str(a, "id");
      w.title = a.value("title", "");
      w.kind = a.value("kind", "");
      w.link = a.value("link", "");
      if (a.contains("priority")) w.priority = a["priority"].get<int>();
      return start_work(r, w).to_json();
    }
    if (action == "list") {
      json out = json::array();
      for (auto& w : coordination(r)->works(a.value("all", false))) out.push_back(w.to_json());
      return out;
    }
    if (action == "done" || action == "abandon")
      return finish_work(r, a.value("id", ""), action == "done" ? "done" : "abandoned").to_json();
    throw std::runtime_error("unknown hs_work action " + action);
  }
  if (t == "hs_requirements_record")
    return record_requirements(r, need_str(a, "prompt"), a.value("author", ""), a.value("source", ""),
                               a.value("requirements", json::array()));
  if (t == "hs_requirements") {
    json q = {{"op", "list"}, {"all", a.value("all", false)}, {"status", a.value("status", "")}};
    if (a.contains("prompt") && a["prompt"].is_number_integer()) q["prompt"] = a["prompt"];
    return requirements(r, q);
  }
  if (t == "hs_requirement") return requirement_view(r, a.value("id", ""));
  if (t == "hs_requirement_claim") {
    // With wait: looks again every few seconds until one can be started.
    long long until = now_seconds() + std::clamp(a.value("wait", 0), 0, 50);
    for (;;) {
      json j = claim_requirement(r, a.value("id", ""), a.value("min_difficulty", 0), a.value("max_difficulty", 0),
                                 a.contains("work") ? str_list(a, "work") : std::vector<std::string>{});
      if (!j.value("none", false) || now_seconds() >= until) return j;
      std::this_thread::sleep_for(std::chrono::seconds(3));
    }
  }
  if (t == "hs_requirement_note") {
    json q = {{"op", "note"}, {"text", need_str(a, "text")}, {"id", a.value("id", "")}};
    return requirements(r, q);
  }
  if (t == "hs_requirement_update") {
    std::string action = need_str(a, "action"), id = a.value("id", "");
    if (action == "keep") return requirements(r, {{"op", "keep"}, {"id", id}});
    if (action == "check" || action == "tests") {
      if (!a.contains("check") || !a["check"].is_number_integer())
        throw std::runtime_error("missing argument: check (which one, from 1)");
      if (action == "tests") return set_requirement_tests(r, id, a["check"].get<int>(), str_list(a, "tests"));
      return check_requirement(r, id, a["check"].get<int>(), a.value("met", true), a.value("evidence", ""));
    }
    if (action == "run") return run_requirement_tests(r, id);
    if (action == "reject") return reject_requirement(r, id, a.value("to", ""), a.value("note", ""));
    if (action == "done" || action == "implemented")
      return finish_requirement(r, id, a.value("summary", ""), a.value("no_change", false));
    if (action == "release") return release_requirement(r, id, a.value("note", ""), a.value("force", false));
    if (action == "block") {
      json j = requirements(r, {{"op", "block"}, {"id", id}, {"question", a.value("question", "")}});
      forget_requirement_gate();
      leave_work(r, j["requirement"].value("id", id));
      return j;
    }
    if (action == "change")
      return requirements(r, {{"op", "change"}, {"id", id}, {"summary", a.value("summary", "")},
                              {"commit", resolve_commit(r, a.value("commit", "head"))}});
    if (action == "unblock" || action == "drop" || action == "reopen" || action == "amend") {
      json q = {{"op", action}, {"id", requirement_id(r, id)}, {"answer", a.value("answer", "")},
                {"reason", a.value("reason", "")}, {"fields", a.value("fields", json::object())}};
      json j = requirements(r, q);
      forget_requirement_gate();
      return j;
    }
    throw std::runtime_error("unknown hs_requirement_update action " + action);
  }
  if (t == "hs_request") {
    Request q = make_request(r, need_str(a, "name"), a.value("kind", "change"), a.value("need", ""),
                             a.value("test_file", ""), a.value("test_code", ""));
    json j = q.to_json();
    j["summary"] = describe_request(q);
    j["next"] = q.kind == "lock" ? "you get the lock when it is released; hs_inbox tells you"
                                 : q.holder + " is told and must deal with it before committing " + q.name +
                                       "; hs_inbox tells you when it is done";
    return j;
  }
  if (t == "hs_requests") {
    RequestFilter f;
    if (!a.value("all", false)) f.agent = r.agent();
    f.open_only = !a.value("closed", false);
    json out = json::array();
    for (auto& q : coordination(r)->requests(f)) {
      json j = q.to_json();
      j["summary"] = describe_request(q);
      out.push_back(j);
    }
    return out;
  }
  if (t == "hs_request_respond") {
    long long id = a.value("id", 0LL);
    std::string action = need_str(a, "action");
    Request q = action == "accept"    ? accept_request(r, id)
                : action == "decline" ? decline_request(r, id, a.value("reason", ""))
                : action == "cancel"  ? cancel_request(r, id)
                                      : throw std::runtime_error("action must be accept, decline or cancel");
    json j = q.to_json();
    j["summary"] = describe_request(q);
    if (action == "accept") j["next"] = "make the change, hs_verify, then hs_commit with resolves [" + std::to_string(id) + "]";
    return j;
  }
  if (t == "hs_use_key") {
    std::string before = access_key();
    set_access_key(need_str(a, "key"));
    try {
      json who = apply_access_key(r);
      if (who.value("role", "").empty()) throw std::runtime_error("this project has no hub, so keys don't apply");
      return {{"role", who.value("role", "")}, {"work", who.value("work", "")}, {"scope", who.value("scope", "")},
              {"valid_until", format_time(who.value("expires", 0LL))}, {"agent", r.agent()}};
    } catch (...) {
      set_access_key(before);
      throw;
    }
  }
  if (t == "hs_inbox") {
    json out = json::array();
    for (auto& e : inbox(r, !a.value("peek", false), std::min(a.value("wait", 0), 60))) {
      json j = e.to_json();
      j["text"] = describe_event(e);
      out.push_back(j);
    }
    return out;
  }
  if (t == "hs_edit_def") {
    // A write under a lock: the key must be the key of this agent's lock and
    // the original the text stored now, or it is refused with what to do next.
    IndexRow row = resolve_name(r, need_str(a, "name"));
    LockInfo held = require_lock_key(r, row.lineage, row.qname, write_arg(a, "key"));
    require_original_text(row.qname, write_arg(a, "original"), render_def(r.store(), row.hash));
    Namespace ns = r.work_ns();
    EditOutcome o = replace_def(r, ns, row.qname, need_str(a, "code"), row.hash, need_str(a, "reason"));
    if (o.ok) commit_edits(r, ns, {&o}, need_str(a, "reason"));
    json out = outcome_json(o);
    note_waiting(r, out, held);
    return out;
  }
  if (t == "hs_add_def") {
    Namespace ns = r.work_ns();
    EditOutcome o = add_def(r, ns, need_str(a, "file"), a.value("container", ""), a.value("after", ""),
                            need_str(a, "code"), need_str(a, "reason"));
    if (o.ok) commit_edits(r, ns, {&o}, need_str(a, "reason"));
    return outcome_json(o);
  }
  if (t == "hs_delete_def") {
    IndexRow row = resolve_name(r, need_str(a, "name"));
    LockInfo held = require_lock_key(r, row.lineage, row.qname, write_arg(a, "key"));
    require_original_text(row.qname, write_arg(a, "original"), render_def(r.store(), row.hash));
    Namespace ns = r.work_ns();
    EditOutcome o = delete_def(r, ns, row.qname);
    if (o.ok) commit_edits(r, ns, {&o}, a.value("reason", ""));
    json out = outcome_json(o);
    note_waiting(r, out, held);
    return out;
  }
  if (t == "hs_layout") return layout_of(r, need_str(a, "file"));
  if (t == "hs_move") {
    LayoutMove m;
    if (a.contains("blocks") && a["blocks"].is_array())
      for (auto& b : a["blocks"]) m.blocks.push_back(b.get<std::string>());
    m.before = a.value("before", "");
    m.after = a.value("after", "");
    m.up = a.value("up", 0);
    m.down = a.value("down", 0);
    return move_blocks(r, {m}, a.value("reason", ""), MoveLock{a.value("key", ""), a.value("done", false)});
  }
  if (t == "hs_tests") return tests_info(r, need_str(a, "name"));
  if (t == "hs_link_tests" || t == "hs_unlink_tests") {
    std::string n = qn();
    if (t == "hs_link_tests") link_tests(r, n, str_list(a, "tests"));
    else unlink_tests(r, n, str_list(a, "tests"));
    return tests_info(r, n);
  }
  if (t == "hs_missing_tests") {
    json out = json::array();
    for (auto& w : missing_tests(r, r.work_ns())) out.push_back(w.qname);
    return out;
  }
  if (t == "hs_note") {
    Namespace ns = r.work_ns();
    std::string n = qn();
    std::string id = add_note(r, ns, n, a.value("from", 0), a.value("to", 0), need_str(a, "text"));
    r.set_work_ns(ns, "note", "note on " + n);
    return {{"note", id}, {"name", n}};
  }
  if (t == "hs_why") {
    Namespace ns = r.work_ns();
    std::string n = qn();
    std::string kind = a.value("kind", "note");
    add_context(r, ns, n, kind, need_str(a, "text"), a.value("source", ""));
    r.set_work_ns(ns, "context", kind + " context for " + n);
    return {{"recorded", kind}, {"name", n}};
  }
  if (t == "hs_diff") {
    Store& s = r.store();
    auto d = diff_namespaces(s, load_namespace(s, resolve_ns(r, a.value("from", "head"))),
                             load_namespace(s, resolve_ns(r, a.value("to", "work"))));
    if (a.contains("name")) {
      IndexRow row = resolve_name(r, need_str(a, "name"));
      std::erase_if(d.defs, [&](const DefChange& c) { return c.lineage != row.lineage; });
      d.files_added.clear();
      d.files_removed.clear();
      d.files_glue_changed.clear();
      d.module_changes.clear();
      d.tests_changed = false;
    }
    return diff_to_json(s, d, true);
  }
  if (t == "hs_verify") {
    std::vector<std::string> names;
    for (auto& n : a.value("names", json::array())) names.push_back(n.get<std::string>());
    json v = verify(r, a.value("all", false), names);
    bool test_failed = false;
    for (auto& f : v["failures"]) test_failed = test_failed || f.value("problem", "") == "test failed";
    if (test_failed)
      v["next"] = "Fix what your change broke; install a missing package or correct the [tests] command if that is "
                  "why tests fail. A test that is for another operating system, or needs what only some machines "
                  "have, is flagged with the environments it should pass in (hs_tests_env set): here it is then not "
                  "performed, and the result says so. A test that should pass here and cannot yet is recorded with "
                  "the reason and then not counted (hs_tests_known add).";
    return v;
  }
  if (t == "hs_tests_pending") return pending_runs(r);
  if (t == "hs_tests_env") {
    std::string act = a.value("action", "list");
    std::vector<std::string> tests;
    for (auto& n : a.value("tests", json::array())) tests.push_back(n.get<std::string>());
    if (act == "list") return env_list(r);
    if (act == "set") return env_set(r, tests, a.value("env", ""), a.value("reason", ""), a.value("failing", false));
    if (act == "clear") return env_clear(r, tests);
    throw std::runtime_error("unknown action: " + act);
  }
  if (t == "hs_tests_known") {
    std::string act = a.value("action", "list");
    std::vector<std::string> tests;
    for (auto& n : a.value("tests", json::array())) tests.push_back(n.get<std::string>());
    if (act == "list") return known_list(r);
    if (act == "add")
      return a.value("failing", false) ? known_add_failing(r, a.value("reason", ""), a.value("on", ""), tests)
                                       : known_add(r, tests, a.value("reason", ""), a.value("on", ""));
    if (act == "remove") return a.value("passing", false) ? known_remove_passing(r) : known_remove(r, tests);
    throw std::runtime_error("unknown action: " + act);
  }
  if (t == "hs_commit") {
    std::vector<long long> resolves;
    for (auto& id : a.value("resolves", json::array())) resolves.push_back(id.get<long long>());
    std::vector<std::string> names;
    for (auto& n : a.value("names", json::array())) names.push_back(n.get<std::string>());
    auto wc = commit_work(r, need_str(a, "message"), resolves, a.value("keep_locks", false), names);
    auto& c = wc.result;
    json j = {{"commit", short_hash(c.commit)}, {"changes", diff_to_json(r.store(), c.diff, true, 300)}};
    if (!wc.resolved.empty()) {
      json res = json::array();
      for (auto& q : wc.resolved) res.push_back(describe_request(q));
      j["resolved"] = res;
      j["requests"] = wc.landed ? "done: the requesters are told" : "done when you push: the requesters are told then";
    }
    if (!wc.warning.empty()) j["warning"] = wc.warning;
    if (!wc.requirement.empty()) j["requirement"] = wc.requirement + ": this commit is recorded as a change made for it";
    if (!wc.left_open.empty()) {
      json open = json::array();
      for (auto& q : wc.left_open) open.push_back(describe_request(q));
      j["still_open"] = open;
    }
    if (!c.left.empty()) {
      json left = json::array();
      for (auto& w : c.left) left.push_back({{"name", w.name}, {"change", w.kind}, {"by", w.by}});
      j["left_uncommitted"] = left;
    }
    if (verification_status(r, load_commit(r.store(), c.commit).ns) != "passed")
      j["note"] = "not verified: run hs_verify (with the same names) before pushing";
    if (c.locks_released) j["locks_released"] = c.locks_released;
    if (c.locks_kept_for_push) {
      j["locks_kept_until_push"] = c.locks_kept_for_push;
      j["locks"] = "your locks are kept until this commit is on the hub: hs_push now passes them on with your change "
                   "(others may be waiting for them)";
    }
    j["review"] = "check the diff above is what you intended; hs_review records your review";
    return j;
  }
  if (t == "hs_show") return show_commit(r, resolve_commit(r, a.value("commit", "head")), a.value("max_lines", 600));
  if (t == "hs_review") {
    Review rv = add_review(r, a.value("commit", "head"), need_str(a, "verdict"), a.value("summary", ""), "ai",
                           a.value("comments", json::array()));
    json j = {{"recorded", review_to_json(rv)}, {"flag", review_status(r.store(), rv.commit).to_json()}};
    std::string note = share_reviews(r);
    if (!note.empty()) j["note"] = note;
    return j;
  }
  if (t == "hs_reviews") {
    if (a.contains("commit")) {
      Hash h = resolve_commit(r, a["commit"]);
      json rs = json::array();
      for (auto& rv : reviews_of(r.store(), h)) rs.push_back(review_to_json(rv));
      return {{"commit", h}, {"flag", review_status(r.store(), h).to_json()}, {"reviews", rs}};
    }
    json out = json::array();
    for (auto& h : branch_commits(r, r.branch(), a.value("limit", 20))) {
      json row = commit_row(r, h);
      out.push_back({{"commit", row["short"]}, {"message", row["message"]}, {"author", row["author"]},
                     {"when", row["when"]}, {"verification", row["verification"]}, {"review", row["review"]["label"]}});
    }
    return out;
  }
  if (t == "hs_test_summary") {
    std::string prefix = a.value("prefix", "");
    bool problems = a.value("only_problems", false);
    json out = json::array();
    int funcs = 0, total = 0, passed = 0, failed = 0;
    std::vector<json> rows;
    for (auto& [q, ts] : test_summaries(r, r.work_ns())) {
      if (!prefix.empty() && !starts_with(q, prefix)) continue;
      if (ts.total == 0 && !ts.needs_tests) continue;
      ++funcs, total += ts.total, passed += ts.passed, failed += ts.failed;
      bool ok = ts.total > 0 && ts.passed == ts.total;
      if (problems && ok) continue;
      json j = ts.to_json();
      j["name"] = q;
      rows.push_back(j);
    }
    // Failing first, then not run / missing, then passing.
    auto rank = [](const json& j) { return j["failed"] > 0 ? 0 : j["total"] == 0 ? 1 : j["not_run"] > 0 ? 2 : 3; };
    std::stable_sort(rows.begin(), rows.end(), [&](auto& x, auto& y) { return rank(x) < rank(y); });
    for (auto& j : rows) out.push_back(j);
    return {{"functions", funcs}, {"tests", total}, {"passed", passed}, {"failed", failed}, {"rows", out}};
  }
  if (t == "hs_log") return log(r, a.value("limit", 20), a.contains("name") ? qn() : "");
  if (t == "hs_history") {
    json out = json::array();
    for (auto& e : history(r, a.value("limit", 30)))
      out.push_back({{"id", e.id}, {"time", format_time(e.time)}, {"step", e.step}, {"agent", e.agent}, {"message", e.message}});
    return out;
  }
  if (t == "hs_rollback") {
    auto e = rollback(r, a.value("id", 0LL));
    return {{"restored", e.id}, {"step", e.step}, {"note", "the previous state is still in hs_history"}};
  }
  if (t == "hs_build" || t == "hs_run") return build_or_run(r, t, a);
  if (t == "hs_render") {
    auto res = render_to(r, r.root() / from_utf8(a.value("out", "out")));
    return {{"written", res.written}, {"unchanged", res.unchanged}, {"deleted", res.deleted}};
  }
  if (t == "hs_pull" || t == "hs_push") {
    std::string remote = a.value("remote", "origin");
    auto hub = open_remote(r, remote);
    return t == "hs_pull" ? pull(r, *hub, remote) : push(r, *hub, remote);
  }
  if (t == "hs_remotes") {
    json out = json::object();
    for (auto& [k, v] : r.store().refs_with_prefix("remote/"))
      if (std::count(k.begin(), k.end(), '/') == 1) out[k.substr(7)] = v;
    return out;
  }
  if (t == "hs_publish") return publish(r, a.value("branch", ""));
  if (t == "hs_git_ignore") {
    std::string act = a.value("action", "list");
    if (act == "list") return {{"rules", git_ignore_list(r)}};
    if (act == "add") {
      json res = git_ignore_add(r, need_str(a, "pattern"), a.value("reason", ""));
      res["next"] = "commit to keep the rule (hs_commit)";
      return res;
    }
    if (act == "remove") {
      git_ignore_remove(r, need_str(a, "pattern"));
      return {{"removed", normalize_git_ignore(need_str(a, "pattern"))}, {"next", "commit to keep the change"}};
    }
    throw std::runtime_error("action is list, add or remove");
  }
  throw std::runtime_error("unknown tool " + t);
}

json McpServer::handle(const json& msg) {
  json id = msg.contains("id") ? msg["id"] : json();
  std::string method = msg.value("method", "");
  auto reply = [&](json result) { return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}; };
  auto fail = [&](int code, const std::string& m) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", m}}}};
  };
  if (!msg.contains("id")) return nullptr;  // notification
  if (method == "initialize") {
    // Each MCP client session acts as its own agent unless HS_AGENT is set.
    const char* env = std::getenv("HS_AGENT");
    if (!(env && *env) && access_key().empty()) {  // a worker key names the agent itself
      std::string client = msg.value("/params/clientInfo/name"_json_pointer, std::string("agent"));
      repo_.set_agent(client + "-" + new_uuid().substr(0, 6));
    }
    std::string ver = msg.value("/params/protocolVersion"_json_pointer, std::string("2025-06-18"));
    json caps = {{"tools", json::object()}};
    if (channel_) caps["experimental"] = {{"claude/channel", json::object()}};
    return reply({{"protocolVersion", ver},
                  {"capabilities", caps},
                  {"serverInfo", {{"name", "hashstash"}, {"version", HS_VERSION}}},
                  {"instructions", kInstructions}});
  }
  if (method == "ping") return reply(json::object());
  if (method == "tools/list") return reply({{"tools", tool_list()}});
  if (method == "tools/call") {
    std::string name = msg.value("/params/name"_json_pointer, std::string());
    json args = msg.contains("params") && msg["params"].contains("arguments") ? msg["params"]["arguments"] : json::object();
    json fields={{"request_id",id},{"tool",name},{"agent",repo_.agent()},{"branch",repo_.branch()}};
    for(const char* key:{"name","file","target"}) if(args.contains(key)&&args[key].is_string()) fields[key]=args[key];
    OperationLog audit(repo_.hs_dir()/"logs","mcp.call",fields, msg.value("/params/_meta/hashstash~1trace"_json_pointer,std::string()));
    try {
      json result = call_tool(name, args);
      audit.annotate({{"namespace",repo_.work_ns_hash()}});
      return reply({{"content", json::array({{{"type", "text"}, {"text", result.dump(2)}}})}, {"isError", false}});
    } catch (std::exception& e) {
      audit.error(e.what());
      return reply({{"content", json::array({{{"type", "text"}, {"text", e.what()}}})}, {"isError", true}});
    }
  }
  return fail(-32601, "method not found: " + method);
}

void McpServer::serve(std::istream& in, std::ostream& out) {
  std::mutex out_mu;
  auto write = [&](const json& j) {
    std::lock_guard<std::mutex> g(out_mu);
    out << j.dump() << "\n";
    out.flush();
  };
  // Channel: a watcher with its own connection (the hub, or its own handle on
  // this store) waits for the agent's events and pushes each one.
  auto stop = std::make_shared<std::atomic<bool>>(false);
  bool watching = false;
  auto start_watch = [&] {
    if (!channel_ || watching) return;
    watching = true;
    std::string agent = repo_.agent();
    std::shared_ptr<Coordination> c;
    std::shared_ptr<Store> own_store;
    if (coordinated_by_hub(repo_)) {
      c = coordination(repo_);
    } else {
      own_store = std::make_shared<Store>(to_generic(repo_.hs_dir() / "store.db"));
      c = sql_coordination(*own_store);
    }
    long long after = c->last_event();
    std::thread([c, own_store, agent, after, stop, write]() mutable {
      while (!*stop) {
        std::vector<Event> events;
        try {
          events = c->events_wait(agent, after, 50, 25);
        } catch (...) {
          std::this_thread::sleep_for(std::chrono::seconds(5));
          continue;
        }
        for (auto& e : events) {
          if (*stop) return;
          after = e.seq;
          Request q = Request::from_json(e.data.value("request", json::object()));
          write({{"jsonrpc", "2.0"},
                 {"method", "notifications/claude/channel"},
                 {"params", {{"content", "hashstash: " + describe_event(e)},
                             {"meta", {{"kind", e.kind}, {"request", std::to_string(q.id)}, {"seq", std::to_string(e.seq)}}}}}});
        }
      }
    }).detach();
  };
  std::string line;
  while (std::getline(in, line)) {
    if (trim(line).empty()) continue;
    json resp;
    bool init = false;
    try {
      json msg = json::parse(line);
      init = msg.value("method", "") == "initialize";
      resp = handle(msg);
    } catch (std::exception& e) {
      resp = {{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32700}, {"message", e.what()}}}};
    }
    if (!resp.is_null()) write(resp);
    if (init) start_watch();  // the agent's name is known from here on
  }
  *stop = true;
}

}  // namespace hs
