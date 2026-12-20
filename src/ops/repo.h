#pragma once
// A project: its .hs/ folder, store, config, current branch and working state.
//
// Refs in the store:
//   HEAD            current branch name
//   branch/<name>   commit hash ("" for a branch with no commits yet)
// The uncommitted state of a branch is rows, not a ref (ops/workrows.h).
#include <memory>
#include <optional>
#include <string>

#include "core/model.h"
#include "core/store.h"
#include "core/util.h"
#include "ops/identity.h"

namespace hs {

class Coordination;

struct Config {
  std::string project;
  std::string author;
  int warn_lines = 60;
  int max_lines = 0;
  // How long a lock lasts once taken: a fixed time, never renewed. The
  // setting that counts is the one where the locks are kept: the hub's copy
  // of the project when it has a hub, otherwise this store's.
  int lock_minutes = 5;
  int lock_max_delay = 240;  // seconds: the longest one "hs delay" a waiting agent is told to run (0 = one lock period)
  int lock_claim_seconds = 120;  // a lock handed to a queued agent passes on unless the agent takes it within this time
  int lock_layout_seconds = 30;  // how long a lock on the order of a file's blocks lasts (hs lock layout:<file>)
  int lock_retry_seconds = 30;   // how soon the agent next in line for a lock looks again; doubles each time it asks
  // [import] ignore: paths never stored (see import_ignored in ops/import_render.h)
  std::vector<std::string> ignore;
  std::string cleanup_who;  // [cleanup] who: anyone | key | orchestrator ("" = the authority's default)
  std::string tests_require = "warn";      // off | warn | block
  std::string requests_on_commit = "block";  // [work] requests: open change requests on what you commit: block | warn
  // [requirements] (ops/reqs.h). require: whether a change needs a requirement
  // its agent holds open: off | warn | block. claim_minutes: how long a claim
  // stays open without a sign of work. As for locks, the settings that count
  // are the ones where coordination lives: the hub's copy when there is a hub.
  std::string requirements_require = "off";
  int requirements_claim_minutes = 30;
  std::string requirements_evaluator = "other";  // who may evaluate: other (not who built it or wrote its tests) | any
  std::vector<std::string> tests_exempt;   // short-name globs that need no tests
  // What this machine has besides its operating system, by name ("private-data",
  // "gpu"): tests flagged with a name run only where it is declared (ops/known.h).
  std::vector<std::string> tests_environments;
  std::string test_command_python = "python -m pytest -q {tests}";
  // GDScript tests (GUT, gdUnit4): {file} = res:// path of the test script,
  // {tests} = the test function when run one at a time ("" for the whole file).
  // e.g. godot --headless -s addons/gut/gut_cmdln.gd -gtest={file} -gunit_test_name={tests} -gexit
  std::string test_command_gdscript;
  // C and C++ tests: cpp_build runs once per verify, in the generated tree,
  // before any C++ test (e.g. a CMake configure + build); cpp runs a test binary
  // with {tests} = the test names, joined by cpp_join and quoted. Names are what
  // the framework filters by: GoogleTest "Suite.Name", Catch2 / doctest the
  // TEST_CASE string, a plain test function its name.
  // e.g. cpp = "..\build\unit_tests.exe --gtest_filter={tests}"
  std::string test_command_cpp, test_build_cpp;
  std::string test_join_cpp;  // "" = ":" when the command mentions gtest, else ","
  std::vector<std::string> cpp_tests;  // short-name globs for tests beside C/C++ production code
  // A C/C++ test build of its own for one folder: [tests.path."<folder>"] with
  // the keys cpp, cpp_build and cpp_join. The tests of a file under that folder
  // use it (the longest matching folder wins); every other C/C++ test uses the
  // commands of [tests]. Both run in the top of the generated tree.
  struct CppSuite {
    std::string path;                  // folder in the project: forward slashes, no slash at its end
    std::string command, build, join;  // as test_command_cpp, test_build_cpp, test_join_cpp
  };
  std::vector<CppSuite> cpp_suites;
  // [build] command: what "hs build" runs in its generated tree (.hs/build/tree).
  std::string build_command;
  // [run]: the programs "hs run <name>" starts in that tree, name = "command".
  std::map<std::string, std::string> run_commands;
  int tests_impact_depth = 3;              // verify also runs tests of callers this deep (0 = off)
  int history_keep = 500;                  // lifecycle entries kept per branch (0 = all)
  std::string review_approval = "both";    // where unreviewed commits are queued: local | hub | both | off
  // [publish]: render into a git working copy, commit and push.
  std::string publish_git_dir;             // relative to the project root, or absolute
  std::string publish_remote;              // git remote name or URL ("" = commit only)
  std::string publish_branch = "main";     // git branch to publish to
  std::string publish_mirror_remote;        // optional second repository: same verified source commit
  std::vector<std::string> publish_alias_branches; // additional fast-forward branches, e.g. main
  bool publish_on_push = false;            // hub: publish after every accepted push
  std::string publish_nightly;             // hub: publish every day at this local time, "HH:MM" ("" = off)
};

class Repo {
 public:
  static std::optional<fs::path> find_root(fs::path start);
  static std::unique_ptr<Repo> init(const fs::path& root, const std::string& name);
  static std::unique_ptr<Repo> open(const fs::path& start);
  static std::unique_ptr<Repo> open_readonly(const fs::path& root);
  // Read-only, a store that stands alone as one file (*.hashstash, or any
  // store.db named directly): there is no project folder around it, so the
  // settings are the defaults unless a .hs/config.toml lies beside it.
  static std::unique_ptr<Repo> open_store_file(const fs::path& db);
  // For ops/migrate.h only: opens a store in an older format as it is.
  static std::unique_ptr<Repo> open_migrating(const fs::path& root);
  // The settings in hs_dir/config.toml as they are now (defaults where the
  // file says nothing, or is not there).
  static Config read_config(const fs::path& hs_dir);
  // The same, from the file's text.
  static Config parse_config(const std::string& text);

  const fs::path& root() const { return root_; }
  fs::path hs_dir() const { return root_ / ".hs"; }
  fs::path scratch_dir() const { return hs_dir() / "scratch" / short_hash(hash_bytes("agent", agent())); }
  Store& store() { return *store_; }
  const Config& config() const { return config_; }

  std::string branch() const;
  std::optional<Hash> head_commit() const;  // nullopt before the first commit
  Hash head_ns_hash();                      // namespace of HEAD (empty namespace if none)
  // The working state is rows in the store (ops/workrows.h), not an object.
  // work_ns builds the namespace they amount to; work_ns_hash is the hash
  // that namespace would have as an object, and makes it loadable by that
  // hash in this process (Store::stage), so nothing is written for a read.
  Hash work_ns_hash();
  Namespace work_ns();
  // Saves a namespace as the working state, refreshes the index, and records
  // the lifecycle step (unless nothing changed). One that came from work_ns
  // is saved as its difference from the state it was read as: only the rows of
  // what it changed are written, each checked to be what was read, so other
  // agents' changes made meanwhile stay (a WriteRefused, ops/locks.h, says
  // which row someone else changed). Any other namespace replaces the state.
  void set_work_ns(const Namespace& ns, const std::string& step, const std::string& message = "");
  // The working state becomes this stored namespace (a pull, a rollback).
  // owners: see WorkSaveOptions::owners.
  void set_work_ns_hash(const Hash& h, const std::string& step, const std::string& message = "", bool owners = true);
  // Follows a branch head that moved from one namespace to another: applies
  // what differs between the two to the rows, the new head winning where an
  // uncommitted change is in its way; other uncommitted changes stay.
  void follow_work_ns(const Hash& from, const Hash& to, const std::string& step, const std::string& message = "");
  // Adds a history entry for the current branch (ns is not used: a step
  // records the state the working rows have).
  void record(const std::string& step, const Hash& ns, const std::string& commit,
              const std::string& message);
  // The namespace the rows were last read or saved as, for the next read
  // (null: none). It is used only while the rows' change count is the one it
  // was read at. A very large one is not kept: reading the rows again costs
  // less than holding it in every process that has the store open.
  void adopt_work(std::shared_ptr<const Namespace> ns);
  std::shared_ptr<const Namespace> work_cached() const { return work_; }

  // Who is acting: --as flag, HS_AGENT, config author, or user@host.
  std::string agent() const;
  void set_agent(const std::string& a) { agent_ = a; }

  // Who is acting and how that was established (ops/identity.h): the agent
  // name, declared, unless whoever runs this store says more (the hub, from the
  // request's access key; a client, after the hub checked its key).
  Actor actor() const;
  void set_actor(const std::optional<Actor>& a) { actor_ = a; }
  // Who may run sensitive steps here (cleanup). A hub sets hub_authority().
  const Authority& authority() const { return authority_ ? *authority_ : local_authority(); }
  void set_authority(const Authority* a) { authority_ = a; }

  // Where locks, work items and requests live when not the usual place (this
  // project's hub, or its own store): the hub's workspace sets its backend.
  Coordination* coordination_override() const { return coord_override_; }
  void set_coordination_override(Coordination* c) { coord_override_ = c; }

 private:
  Repo(fs::path root, bool read_only = false, bool migrating = false, const fs::path& db = fs::path());
  void load_config();
  std::shared_ptr<const Namespace> work_snapshot();
  fs::path root_;
  bool read_only_ = false;
  std::unique_ptr<Store> store_;
  std::shared_ptr<const Namespace> work_;  // the rows as last read, while their count (gen) is unchanged
  std::string work_branch_;
  long long work_rollbacks_ = 0;  // the store's rollbacks when it was read: one since, and it may never have been stored
  std::shared_ptr<const Namespace> work_hashed_;  // the state work_hash_ is the hash of
  Hash work_hash_;
  Config config_;
  std::string agent_;
  std::optional<Actor> actor_;
  const Authority* authority_ = nullptr;
  Coordination* coord_override_ = nullptr;
};

Hash empty_namespace(Store& s);

}  // namespace hs
