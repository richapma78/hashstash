#pragma once
// A project: its .hs/ folder, store, config, current branch and working namespace.
//
// Refs in the store:
//   HEAD            current branch name
//   branch/<name>   commit hash ("" for a branch with no commits yet)
//   work/<name>     working namespace hash for that branch (uncommitted state)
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
  // [import] ignore: paths never stored (see import_ignored in ops/import_render.h)
  std::vector<std::string> ignore;
  std::string cleanup_who;  // [cleanup] who: anyone | key | orchestrator ("" = the authority's default)
  std::string tests_require = "warn";      // off | warn | block
  std::string requests_on_commit = "block";  // [work] requests: open change requests on what you commit: block | warn
  std::vector<std::string> tests_exempt;   // short-name globs that need no tests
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
};

class Repo {
 public:
  static std::optional<fs::path> find_root(fs::path start);
  static std::unique_ptr<Repo> init(const fs::path& root, const std::string& name);
  static std::unique_ptr<Repo> open(const fs::path& start);
  static std::unique_ptr<Repo> open_readonly(const fs::path& root);
  // The settings in hs_dir/config.toml as they are now (defaults where the
  // file says nothing, or is not there).
  static Config read_config(const fs::path& hs_dir);

  const fs::path& root() const { return root_; }
  fs::path hs_dir() const { return root_ / ".hs"; }
  fs::path scratch_dir() const { return hs_dir() / "scratch" / short_hash(hash_bytes("agent", agent())); }
  Store& store() { return *store_; }
  const Config& config() const { return config_; }

  std::string branch() const;
  std::optional<Hash> head_commit() const;  // nullopt before the first commit
  Hash head_ns_hash();                      // namespace of HEAD (empty namespace if none)
  Hash work_ns_hash();
  Namespace work_ns();
  // Replaces the working namespace, refreshes the index, and records the
  // lifecycle step in the history (unless the state didn't change).
  void set_work_ns(const Namespace& ns, const std::string& step, const std::string& message = "");
  void set_work_ns_hash(const Hash& h, const std::string& step, const std::string& message = "");
  // Adds a history entry for the current branch.
  void record(const std::string& step, const Hash& ns, const std::string& commit,
              const std::string& message);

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
  Repo(fs::path root, bool read_only = false);
  void load_config();
  fs::path root_;
  std::unique_ptr<Store> store_;
  Config config_;
  std::string agent_;
  std::optional<Actor> actor_;
  const Authority* authority_ = nullptr;
  Coordination* coord_override_ = nullptr;
};

Hash empty_namespace(Store& s);

}  // namespace hs
