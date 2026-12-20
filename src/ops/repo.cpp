#include "ops/repo.h"
#include "ops/workrows.h"

#include <cstdlib>
#include <stdexcept>

#include "ops/index.h"
#include "ops/reqs.h"

#include "core/diagnostics.h"
namespace hs {

Hash empty_namespace(Store& s) { return put_namespace(s, Namespace{}); }

Repo::Repo(fs::path root, bool read_only, bool migrating, const fs::path& db) : root_(std::move(root)), read_only_(read_only) {
  store_ = std::make_unique<Store>(to_generic(db.empty() ? hs_dir() / "store.db" : db), read_only, migrating);
  load_config();
}

std::optional<fs::path> Repo::find_root(fs::path start) {
  std::error_code ec;
  fs::path p = fs::absolute(start, ec);
  while (true) {
    if (fs::is_directory(p / ".hs", ec)) return p;
    if (!p.has_parent_path() || p.parent_path() == p) return std::nullopt;
    p = p.parent_path();
  }
}

static const char* kDefaultConfig = R"(# hashstash project settings
[project]
name = "%NAME%"

[user]
# author = "Your Name"

[size]
warn_lines = 60   # warn when a definition is longer than this
max_lines  = 0    # refuse longer definitions (0 = never refuse)

[locks]
minutes = 5       # how long a lock lasts once taken: a fixed time, never renewed. With a hub, the hub's setting for the project is the one that counts
# max_delay = 240 # seconds: the longest single "hs delay" a waiting agent is told to run
# claim_seconds = 120 # a lock handed to a queued agent passes on unless the agent takes it within this time
layout_seconds = 30 # how long a lock on the order of a file's blocks lasts (hs lock layout:<file>, hs move). Release it when the order is right
# retry_seconds = 30 # how soon the agent next in line for a lock looks again: this, then twice as long each time it asks, never past the end of the lock

[tests]
require = "warn"  # every function/method needs linked test cases: off | warn | block
# exempt = ["__repr__", "_*"]   # short names that need no tests
python = "python -m pytest -q {tests}"   # how hs verify runs Python tests
# C/C++: build once in the generated tree (.hs/verify/tree), then run the test
# binary with {tests} = the tests to run (GoogleTest "Suite.Name", Catch2/doctest
# the TEST_CASE name, a plain function its name), joined by cpp_join and quoted.
# cpp_build = "cmake -S . -B ../build -G Ninja && cmake --build ../build"
# cpp       = "..\build\unit_tests.exe --gtest_filter={tests}"
# cpp_join  = ":"   # default ":" if cpp mentions gtest, else ","
# cpp_tests = ["test_*"]  # plain C/C++ test functions, including those beside production code
impact_depth = 3  # verify also runs the tests of callers up to this many levels away (0 = off)
# Tests can be flagged for the environments they should pass in (hs tests env). The operating
# system (macos, windows, linux) is known; anything else this machine has is named here.
# environments = ["private-data"]
# A folder with a C/C++ test build of its own (its tests use these, not the above):
# [tests.path."tools/sim"]
# cpp_build = "make -C tools/sim BUILD=../../../build-sim tests"
# cpp       = "../build-sim/unit_tests {tests}"

# hs build: generates the source tree in .hs/build/tree and runs this command there.
# [build]
# command = "cmake -S . -B ../out && cmake --build ../out"
# hs run <name> [args...]: starts a program in that tree, as the last build left it.
# [run]
# app = "../out/app"

[history]
keep = 500        # lifecycle steps kept per branch for rollback (0 = keep all)

[requirements]
# What the project was asked to do, as entries its code is built from (hs req).
# require: whether a change needs a requirement its agent holds open.
#   off    requirements are recorded and tracked, and nothing is refused
#   warn   a commit made without one says so
#   block  no lock, save, move or commit without one, and a hub refuses a push
#          that brings a commit not recorded under a requirement
# With a hub, the hub's setting for the project is the one that counts.
require = "off"
claim_minutes = 30  # a claimed requirement is open again unless its agent keeps it open: every
                    # lock, save, commit and note under it renews the claim
# A requirement is three pieces of work, each handed out on its own: build it,
# write the tests of its checks, and evaluate it (run those tests and judge
# every check). evaluator: who may evaluate.
#   other  an agent that neither built it nor wrote its tests
#   any    whoever is given it (a project worked on by one agent)
evaluator = "other"

[review]
# Every commit carries a review flag: unreviewed, AI reviewed, or human reviewed.
# Human approval is never required to commit, push or pull; this only says where
# commits waiting for a person are listed for approval (hs ui, the hub's pages).
approval = "both" # local | hub | both | off

[import]
# Paths never stored: imports skip them and MCP imports and writes refuse them.
# Patterns work like .gitignore (no slash: any depth; a folder: everything in it);
# a later "!pattern" brings matching paths back. A list may span lines.
# ignore = ["*.min.js", "data/**", "!data/README.md"]

[cleanup]
# Who may delete stored history (hs cleanup): anyone | key | orchestrator.
# A local store has no referee, so the default here is anyone and the deletion
# record says the name was only declared; a hub defaults to orchestrator.
# who = "anyone"

[publish]
# Render each published branch into a git working copy, commit, and push.
# git_dir = "../myproject-git"   # created (git init / clone) if missing
# remote  = "origin"             # remote name or URL; empty = commit only
# branch  = "main"
# on_push = false                # hub: publish after every accepted push
# nightly = "02:00"              # hub: publish every day at this time (the hub's clock); a run
#                                # missed while the hub was off is made up after it starts
)";

std::unique_ptr<Repo> Repo::init(const fs::path& root, const std::string& name) {
  if (fs::exists(root / ".hs")) throw std::runtime_error("already a hashstash project: " + to_generic(root));
  fs::create_directories(root / ".hs" / "scratch");
  std::string cfg = kDefaultConfig;
  cfg.replace(cfg.find("%NAME%"), 6, name);
  write_file(root / ".hs" / "config.toml", cfg);
  auto repo = std::unique_ptr<Repo>(new Repo(root));
  Store& s = repo->store();
  s.transaction([&] {
    empty_namespace(s);  // stored: it is the head state of a branch without commits
    s.set_ref("HEAD", "main");
    s.set_ref("branch/main", "");
    s.set_ref("project/name", name);
  });
  repo->work_ns();  // the branch's working rows: none yet, and counted from here
  return repo;
}

std::unique_ptr<Repo> Repo::open(const fs::path& start) {
  auto root = find_root(start);
  if (!root) throw std::runtime_error("not inside a hashstash project (run: hs init)");
  return std::unique_ptr<Repo>(new Repo(*root));
}

std::unique_ptr<Repo> Repo::open_readonly(const fs::path& root) {
  return std::unique_ptr<Repo>(new Repo(root, true));
}

std::unique_ptr<Repo> Repo::open_store_file(const fs::path& db) {
  return std::unique_ptr<Repo>(new Repo(fs::absolute(db).parent_path(), true, false, db));
}

std::unique_ptr<Repo> Repo::open_migrating(const fs::path& root) {
  return std::unique_ptr<Repo>(new Repo(root, false, true));
}

void Repo::load_config() { config_ = read_config(hs_dir()); }

// A small TOML subset: [sections], key = "string" | number | ["a", "b"], # comments.
Config Repo::read_config(const fs::path& hs_dir) {
  fs::path p = hs_dir / "config.toml";
  if (!fs::exists(p)) return Config{};
  return parse_config(read_file(p));
}

Config Repo::parse_config(const std::string& text) {
  Config config_;
  std::string section;
  auto strip = [](std::string line) {  // drops a # comment outside quotes
    bool in_str = false;
    for (size_t i = 0; i < line.size(); ++i) {
      if (line[i] == '"') in_str = !in_str;
      if (line[i] == '#' && !in_str) {
        line.resize(i);
        break;
      }
    }
    return trim(line);
  };
  auto lines = split_lines(text);
  for (size_t li = 0; li < lines.size(); ++li) {
    std::string line = strip(lines[li]);
    if (line.empty()) continue;
    if (line.front() == '[') {
      section = trim(line.substr(1, line.find(']') - 1));
      continue;
    }
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = section + "." + trim(line.substr(0, eq));
    std::string val = trim(line.substr(eq + 1));
    // A list may run over several lines, one item per line: key = [\n "a",\n "b",\n]
    if (!val.empty() && val.front() == '[')
      while (val.find(']') == std::string::npos && li + 1 < lines.size()) val += " " + strip(lines[++li]);
    auto unquote = [](std::string v) {
      v = trim(v);
      if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
      return v;
    };
    auto num = [&](int& out) {
      try {
        out = std::stoi(val);
      } catch (...) {
      }
    };
    if (starts_with(section, "tests.path.")) {
      // [tests.path."<folder>"]: a C/C++ test build of its own for that folder.
      std::string folder = unquote(section.substr(11));
      while (!folder.empty() && folder.back() == '/') folder.pop_back();
      if (folder.empty()) continue;
      auto suite = std::find_if(config_.cpp_suites.begin(), config_.cpp_suites.end(),
                                [&](const Config::CppSuite& c) { return c.path == folder; });
      if (suite == config_.cpp_suites.end())
        suite = config_.cpp_suites.insert(suite, Config::CppSuite{folder, "", "", ""});
      std::string name = trim(line.substr(0, eq));
      if (name == "cpp") suite->command = unquote(val);
      else if (name == "cpp_build") suite->build = unquote(val);
      else if (name == "cpp_join") suite->join = unquote(val);
      continue;
    }
    if (section == "run") {  // [run]: name = "command", for "hs run <name>"
      config_.run_commands[trim(line.substr(0, eq))] = unquote(val);
      continue;
    }
    if (key == "project.name") config_.project = unquote(val);
    else if (key == "build.command") config_.build_command = unquote(val);
    else if (key == "user.author") config_.author = unquote(val);
    else if (key == "size.warn_lines") num(config_.warn_lines);
    else if (key == "size.max_lines") num(config_.max_lines);
    else if (key == "locks.minutes") num(config_.lock_minutes);
    else if (key == "locks.max_delay") num(config_.lock_max_delay);
    else if (key == "locks.claim_seconds") num(config_.lock_claim_seconds);
    else if (key == "locks.layout_seconds") num(config_.lock_layout_seconds);
    else if (key == "locks.retry_seconds") num(config_.lock_retry_seconds);
    else if (key == "tests.require") config_.tests_require = unquote(val);
    else if (key == "work.requests") config_.requests_on_commit = unquote(val);
    else if (key == "requirements.require") config_.requirements_require = unquote(val);
    else if (key == "requirements.claim_minutes") num(config_.requirements_claim_minutes);
    else if (key == "requirements.evaluator") config_.requirements_evaluator = unquote(val);
    else if (key == "tests.python") config_.test_command_python = unquote(val);
    else if (key == "tests.gdscript") config_.test_command_gdscript = unquote(val);
    else if (key == "tests.cpp") config_.test_command_cpp = unquote(val);
    else if (key == "tests.cpp_build") config_.test_build_cpp = unquote(val);
    else if (key == "tests.cpp_join") config_.test_join_cpp = unquote(val);
    else if (key == "tests.impact_depth") num(config_.tests_impact_depth);
    else if (key == "history.keep") num(config_.history_keep);
    else if (key == "review.approval") config_.review_approval = unquote(val);
    else if (key == "cleanup.who") config_.cleanup_who = unquote(val);
    else if (key == "publish.git_dir") config_.publish_git_dir = unquote(val);
    else if (key == "publish.remote") config_.publish_remote = unquote(val);
    else if (key == "publish.mirror_remote") config_.publish_mirror_remote = unquote(val);
    else if (key == "publish.branch") config_.publish_branch = unquote(val);
    else if (key == "publish.on_push") config_.publish_on_push = unquote(val) == "true";
    else if (key == "publish.nightly") config_.publish_nightly = unquote(val);
    else if ((key == "import.ignore" || key == "tests.exempt" || key == "tests.cpp_tests" || key == "tests.environments" || key == "publish.alias_branches") && val.size() >= 2 && val.front() == '[') {
      auto& list = key == "publish.alias_branches" ? config_.publish_alias_branches : key == "import.ignore" ? config_.ignore : key == "tests.cpp_tests" ? config_.cpp_tests : key == "tests.environments" ? config_.tests_environments : config_.tests_exempt;
      list.clear();
      std::string body = val.substr(1, val.rfind(']') - 1);
      size_t i = 0;
      while (i < body.size()) {
        size_t c = body.find(',', i);
        if (c == std::string::npos) c = body.size();
        std::string item = unquote(body.substr(i, c - i));
        if (!item.empty()) list.push_back(item);
        i = c + 1;
      }
    }
  }
  return config_;
}

std::string Repo::branch() const { return store_->ref("HEAD").value_or("main"); }

std::optional<Hash> Repo::head_commit() const {
  auto h = store_->ref("branch/" + branch());
  if (!h || h->empty()) return std::nullopt;
  return h;
}

Hash Repo::head_ns_hash() {
  auto c = head_commit();
  if (!c) return hash_namespace(Namespace{});
  return load_commit(*store_, *c).ns;
}

// The rows of the current branch as a namespace, read once per change of the
// rows: a process that reads the state again and again (the MCP server) pays
// for it only when someone saved.
std::shared_ptr<const Namespace> Repo::work_snapshot() {
  std::string b = branch();
  std::shared_ptr<const Namespace> found;
  bool missing = false;
  store_->snapshot([&] {
    WorkStamp stamp = work_rows_stamp(*store_, b);
    if (!stamp.exists) {
      missing = true;
      return;
    }
    if (work_ && work_branch_ == b && work_->gen == stamp.gen && work_rollbacks_ == store_->rollbacks()) {
      found = work_;
      return;
    }
    auto ns = std::make_shared<Namespace>(work_rows_load(*store_, b));
    ns->gen = stamp.gen;
    found = ns;
  });
  if (missing) {
    // A branch with no rows yet (a new store or branch): its state is HEAD's.
    Hash head = head_ns_hash();
    Namespace at_head = head_commit() ? load_namespace(*store_, head) : Namespace{};
    if (read_only_) {
      auto ns = std::make_shared<Namespace>(std::move(at_head));
      ns->gen = 0;
      return ns;
    }
    work_rows_save(*this, nullptr, at_head, WorkSaveOptions{"init", "", true});
    return work_snapshot();
  }
  adopt_work(found);
  return found;
}

// Entries (files and names) up to which a process keeps the state it read.
// boneyard has 4,400, MultiLaserAblation 21,000; a project of 170,000 would
// cost tens of megabytes in every process, and is read again each time instead.
static const size_t kWorkCacheEntries = 60000;

void Repo::adopt_work(std::shared_ptr<const Namespace> ns) {
  if (ns && ns->files.size() + ns->lineage.size() > kWorkCacheEntries) ns.reset();
  work_ = std::move(ns);
  work_branch_ = branch();
  work_rollbacks_ = store_->rollbacks();
  if (!work_) work_hashed_.reset();
}

Namespace Repo::work_ns() {
  auto snap = work_snapshot();
  Namespace out = *snap;
  out.base = snap;
  return out;
}

Hash Repo::work_ns_hash() {
  auto snap = work_snapshot();
  // Hashed once per state: the object stays in memory for whoever loads it.
  if (snap.get() != work_hashed_.get() || store_->kind_of(work_hash_).empty()) {
    work_hash_ = stage_namespace(*store_, *snap);
    work_hashed_ = snap.get() == work_.get() ? snap : nullptr;  // kept only with the state itself
  }
  return work_hash_;
}

void Repo::set_work_ns(const Namespace& ns, const std::string& step, const std::string& message) {
  // A change to the project is made for a requirement where the project says
  // so (ops/reqs.h). Notes and context are kept beside the code and change none.
  if (step != "note" && step != "context") require_requirement(*this, "to save this (" + step + ")");
  OperationLog audit(hs_dir()/"logs","store.update",{{"step",step},{"agent",agent()}});
  auto saved = work_rows_save(*this, ns.base.get(), ns, WorkSaveOptions{step, message, false});
  audit.annotate({{"changed",saved.changed},{"gen",saved.gen},{"files",saved.files.size()},{"plan_ms",saved.plan_ms},
                  {"write_ms",saved.write_ms},{"index_ms",saved.index_ms}});
}

void Repo::set_work_ns_hash(const Hash& h, const std::string& step, const std::string& message, bool owners) {
  OperationLog audit(hs_dir()/"logs","store.update",{{"step",step},{"agent",agent()},{"after",h}});
  Namespace ns = load_namespace(*store_, h);
  auto saved = work_rows_save(*this, nullptr, ns, WorkSaveOptions{step, message, true, owners});
  audit.annotate({{"changed",saved.changed}});
}

void Repo::follow_work_ns(const Hash& from, const Hash& to, const std::string& step, const std::string& message) {
  OperationLog audit(hs_dir()/"logs","store.update",{{"step",step},{"agent",agent()},{"before",from},{"after",to}});
  Namespace before = from.empty() || !store_->get(from) ? Namespace{} : load_namespace(*store_, from);
  Namespace after = load_namespace(*store_, to);
  work_snapshot();  // the rows exist
  before.gen = -2;  // never the rows' count: other writers may have been there
  auto saved = work_rows_save(*this, &before, after, WorkSaveOptions{step, message, true});
  audit.annotate({{"changed",saved.changed}});
}

void Repo::record(const std::string& step, const Hash& ns, const std::string& commit,
                  const std::string& message) {
  (void)ns;
  work_snapshot();  // the rows exist
  work_rows_record(*this, step, commit, message);
}

Actor Repo::actor() const {
  if (actor_) return *actor_;
  return Actor::declared(agent());
}

std::string Repo::agent() const {
  if (!agent_.empty()) return agent_;
  if (const char* a = std::getenv("HS_AGENT"); a && *a) return a;
  if (!config_.author.empty()) return config_.author;
  const char* user = std::getenv("USERNAME");
  if (!user) user = std::getenv("USER");
  const char* host = std::getenv("COMPUTERNAME");
  if (!host) host = std::getenv("HOSTNAME");
  return std::string(user ? user : "someone") + "@" + (host ? host : "localhost");
}

}  // namespace hs
