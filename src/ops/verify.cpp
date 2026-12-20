#include "ops/verify.h"

#include "ops/work.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

#include "ops/diff.h"
#include "ops/import_render.h"
#include "ops/known.h"
#include "ops/owed.h"
#include "ops/query.h"
#include "ops/scope.h"
#include "ops/tests.h"

#include <chrono>
#include <thread>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "lang/lang.h"
#include "core/diagnostics.h"
namespace hs {

namespace {

RunResult run_in(const fs::path& dir, const std::string& command) {
  RunResult r = run_command(dir, command);
  if (r.output.size() > 8000) r.output = "..." + r.output.substr(r.output.size() - 8000);
  return r;
}

// "tests/test_a.py:TestX.test_y~2" -> "tests/test_a.py::TestX::test_y"
std::string pytest_node(const std::string& qname) {
  size_t colon = qname.find(':');
  std::string file = qname.substr(0, colon), path = qname.substr(colon + 1), out = file;
  size_t i = 0;
  while (i <= path.size()) {
    size_t d = path.find('.', i);
    if (d == std::string::npos) d = path.size();
    std::string comp = path.substr(i, d - i);
    out += "::" + comp.substr(0, comp.find('~'));
    i = d + 1;
  }
  return out;
}

// The directory (relative to the rendered tree, "" for its top) that a Python
// test file should be run from: the nearest folder with a pytest config, else
// the folder above the package holding the test, stepping out of tests/.
// "tests/fixtures/app/tests/test_x.py" -> "tests/fixtures/app".
std::string python_root(const fs::path& tree, const std::string& file) {
  std::vector<std::string> parts;
  for (size_t i = 0, j; i <= file.size(); i = j + 1) {
    j = file.find('/', i);
    if (j == std::string::npos) j = file.size();
    parts.push_back(file.substr(i, j - i));
  }
  parts.pop_back();  // the file name
  auto rel = [&](size_t n) {
    std::string r;
    for (size_t k = 0; k < n; ++k) r += (k ? "/" : "") + parts[k];
    return r;
  };
  auto dir = [&](size_t n) { return n ? tree / from_utf8(rel(n)) : tree; };
  for (size_t n = parts.size() + 1; n-- > 0;)
    for (const char* cfg : {"pytest.ini", "pyproject.toml", "setup.cfg", "tox.ini"})
      if (fs::exists(dir(n) / cfg)) return rel(n);
  size_t n = parts.size();
  while (n > 0 && fs::exists(dir(n) / "__init__.py")) --n;
  if (n > 0 && (parts[n - 1] == "tests" || parts[n - 1] == "test" || parts[n - 1] == "testing")) --n;
  return rel(n);
}

// The res:// path of a file inside the Godot project that contains it.
std::string godot_res_path(const fs::path& tree, const std::string& file) {
  fs::path dir = from_utf8(file).parent_path();
  while (true) {
    if (fs::exists(tree / dir / "project.godot")) {
      std::string rel = to_generic(fs::relative(tree / from_utf8(file), tree / dir));
      return "res://" + rel;
    }
    if (dir.empty() || dir == dir.parent_path()) break;
    dir = dir.parent_path();
  }
  return "res://" + file;
}

// The name a C/C++ test framework filters by, from the test's signature:
//   TEST(Suite, Name), TEST_F(...)        -> Suite.Name     (GoogleTest)
//   TEST_P(Suite, Name)                   -> */Suite.Name/*
//   TYPED_TEST(Suite, Name)               -> Suite/*.Name
//   TYPED_TEST_P(Suite, Name)             -> */Suite/*.Name
//   TEST_CASE("adds up", "[tag]")         -> adds up        (Catch2, doctest)
//   SCENARIO("adds up")                   -> *Scenario: adds up
//   BOOST_AUTO_TEST_CASE(name), TEST(name) -> name
//   void test_add()                       -> test_add       (a plain function)
std::string cpp_test_id(const std::string& sig, const std::string& qname) {
  size_t paren = sig.find('(');
  std::string macro = paren == std::string::npos ? "" : trim(sig.substr(0, paren));
  bool is_macro = !macro.empty() && sig.back() == ')';
  for (char c : macro)
    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) is_macro = false;
  if (!is_macro) {
    std::string path = qname.substr(qname.find(':') + 1);
    std::string last = path.substr(path.rfind('.') + 1);
    last = last.substr(0, last.find('~'));
    return last.substr(last.rfind("::") == std::string::npos ? 0 : last.rfind("::") + 2);
  }
  std::string body = sig.substr(paren + 1, sig.size() - paren - 2);
  // A string argument names the test (Catch2, doctest; later strings are tags).
  if (size_t q = body.find('"'); q != std::string::npos) {
    std::string name;
    for (size_t i = q + 1; i < body.size() && body[i] != '"'; ++i) {
      if (body[i] == '\\' && i + 1 < body.size()) ++i;
      name += body[i];
    }
    return starts_with(macro, "SCENARIO") ? "*Scenario: " + name : name;
  }
  // Otherwise identifiers: top-level arguments.
  std::vector<std::string> args;
  std::string cur;
  int depth = 0;
  for (char c : body) {
    if (c == '(' || c == '<' || c == '[') ++depth;
    if (c == ')' || c == '>' || c == ']') --depth;
    if (c == ',' && depth == 0) {
      args.push_back(trim(cur));
      cur.clear();
    } else {
      cur += c;
    }
  }
  args.push_back(trim(cur));
  if (args.size() >= 2 && !args[0].empty() && !args[1].empty() && macro.find("BOOST") == std::string::npos) {
    if (macro == "TEST_P") return "*/" + args[0] + "." + args[1] + "/*";
    if (macro == "TYPED_TEST") return args[0] + "/*." + args[1];
    if (macro == "TYPED_TEST_P") return "*/" + args[0] + "/*." + args[1];
    return args[0] + "." + args[1];
  }
  return args.empty() ? macro : args[0];
}

std::string signature_of(Store& s, const Hash& def) {
  Stmt st(s.db(), "SELECT signature FROM def_info WHERE hash = ?");
  st.bind(1, def);
  std::string signature = st.step() ? st.text(0) : "";
  Def d = load_def(s, def);
  // Older stores may have indexed a nested helper as the test signature.
  if (d.lang == "cpp" && d.name.find('(') != std::string::npos &&
      signature.find(d.name.substr(0, d.name.find('(')) + "(") != 0)
    return language_by_name("cpp")->analyze(render_def(s, def)).signature;
  return signature;
}

    // The [tests.path] test build a C/C++ file belongs to: the one with the
    // longest folder that holds the file. None: the file uses [tests].
    const Config::CppSuite* cpp_suite_for(const Config& config, const std::string& file) {
      const Config::CppSuite* best = nullptr;
      for (auto& suite : config.cpp_suites) {
        bool inside = file.size() > suite.path.size() && file[suite.path.size()] == '/' &&
                      file.compare(0, suite.path.size(), suite.path) == 0;
        if (inside && (!best || suite.path.size() > best->path.size())) best = &suite;
      }
      return best;
    }

std::string command_for(const Repo& repo, const std::string& lang, const std::vector<std::string>& nodes,
                        const Config::CppSuite* suite = nullptr) {
  if (lang == "cpp") {
    // nodes: test names as the framework filters them; one quoted argument.
    // suite: the folder's own test build ([tests.path]), else that of [tests].
    std::string tmpl = suite ? suite->command : repo.config().test_command_cpp;
    if (tmpl.empty()) return "";
    std::string join = suite ? suite->join : repo.config().test_join_cpp;
    if (join.empty()) join = tmpl.find("gtest") != std::string::npos ? ":" : ",";
    std::string list;
    for (auto& n : nodes) {
      std::string e;
      for (char c : n) {
        if (c == '"' || (join == "," && c == ',')) e += '\\';  // Catch2 / doctest: "a\,b" is one name
        e += c;
      }
      list += (list.empty() ? "" : join) + e;
    }
    list = "\"" + list + "\"";
    size_t at = tmpl.find("{tests}");
    if (at == std::string::npos) return tmpl + " " + list;
    return tmpl.replace(at, 7, list);
  }
  if (lang == "gdscript") {
    // nodes: "<res path>::<test>" (or just "<res path>" for the whole file)
    std::string tmpl = repo.config().test_command_gdscript;
    if (tmpl.empty() || nodes.empty()) return "";
    std::string file = nodes[0].substr(0, nodes[0].find("::"));
    std::string test = nodes.size() == 1 && nodes[0].find("::") != std::string::npos
                           ? nodes[0].substr(nodes[0].find("::") + 2) : "";
    for (auto [key, val] : {std::pair<std::string, std::string>{"{file}", file}, {"{tests}", test}})
      for (size_t at; (at = tmpl.find(key)) != std::string::npos;) tmpl.replace(at, key.size(), val);
    return tmpl;
  }
  std::string tmpl = lang == "python" ? repo.config().test_command_python : "";
  if (tmpl.empty()) return "";
#ifndef _WIN32
  // Many systems have Python only under the name python3 (macOS, most Linux).
  if (starts_with(tmpl, "python ")) {
    static const bool only_python3 = run_command(fs::current_path(), "command -v python >/dev/null 2>&1").code != 0 &&
                                     run_command(fs::current_path(), "command -v python3 >/dev/null 2>&1").code == 0;
    if (only_python3) tmpl = "python3" + tmpl.substr(6);
  }
#endif
  std::string list;
  for (auto& n : nodes) list += (list.empty() ? "" : " ") + std::string("\"") + n + "\"";
  size_t at = tmpl.find("{tests}");
  if (at == std::string::npos) return tmpl + " " + list;
  return tmpl.replace(at, 7, list);
}

// What verify reviews against: the last state of this branch known to a hub
// (pushed or pulled), so everything a push would send gets checked, whether or
// not it is committed yet. Before the first push that is the empty namespace.
Hash verify_base(Repo& repo) {
  Store& s = repo.store();
  std::string suffix = "/" + repo.branch();
  for (auto& [name, value] : s.refs_with_prefix("remote/")) {
    if (value.empty() || name.size() <= suffix.size() + 7) continue;
    if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
    if (!s.has(value)) continue;
    return load_commit(s, value).ns;
  }
  return empty_namespace(s);
}

    class VerificationLock {
     public:
      explicit VerificationLock(const fs::path& dir) {
        fs::create_directories(dir);
        fs::path path = dir / "run.lock";
    #ifdef _WIN32
        while (true) {
          handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
          if (handle_ != INVALID_HANDLE_VALUE) break;
          DWORD error = GetLastError();
          if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION)
            throw std::runtime_error("cannot lock local verification tree: " + std::to_string(error));
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    #else
        fd_ = ::open(path.c_str(), O_CREAT | O_RDWR, 0600);
        if (fd_ < 0) throw std::runtime_error("cannot open local verification lock");
        while (::flock(fd_, LOCK_EX) != 0) {
          if (errno == EINTR) continue;
          ::close(fd_);
          fd_ = -1;
          throw std::runtime_error("cannot lock local verification tree");
        }
    #endif
      }
      ~VerificationLock() {
    #ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    #else
        if (fd_ >= 0) { ::flock(fd_, LOCK_UN); ::close(fd_); }
    #endif
      }
      VerificationLock(const VerificationLock&) = delete;
      VerificationLock& operator=(const VerificationLock&) = delete;
     private:
    #ifdef _WIN32
      HANDLE handle_ = INVALID_HANDLE_VALUE;
    #else
      int fd_ = -1;
    #endif
    };

}  // namespace

std::string verification_status(Repo& repo, const Hash& ns) {
  Stmt st(repo.store().db(), "SELECT status FROM verification WHERE ns = ?");
  st.bind(1, ns);
  return st.step() ? st.text(0) : "";
}

namespace {

// What the report says about the known failures of a run (ops/known.h): the
// tests that failed and are not counted, and the ones that pass again.
void note_known(nlohmann::json& report, nlohmann::json& warnings, const nlohmann::json& known_failed,
                const nlohmann::json& fixed) {
  report.erase("known_failures");
  report.erase("known_now_passing");
  if (!known_failed.empty()) {
    report["known_failures"] = known_failed;
    warnings.push_back({{"name", kKnownFailuresFile},
                        {"problem", std::to_string(known_failed.size()) + " test(s) failed and are known failures here, so they "
                                    "are not counted (hs tests known lists them and why)"}});
  }
  if (!fixed.empty()) {
    report["known_now_passing"] = fixed;
    warnings.push_back({{"name", kKnownFailuresFile},
                        {"problem", std::to_string(fixed.size()) + " test(s) listed as known failures pass here now: take "
                                    "them off the list (hs tests known remove --passing)"}});
  }
}

// What the report says about tests that are for other environments (ops/known.h): each one that was
// not performed on this machine, and why.
void note_elsewhere(nlohmann::json& report, nlohmann::json& warnings, const nlohmann::json& elsewhere,
                    const std::set<std::string>& machine) {
  report["environment"] = machine;
  report.erase("other_environments");
  if (elsewhere.empty()) return;
  report["other_environments"] = elsewhere;
  std::map<std::string, int> by_env;
  for (auto& e : elsewhere) ++by_env[e.value("env", "")];
  std::string counts, here;
  for (auto& [env, n] : by_env) counts += (counts.empty() ? "" : "; ") + std::to_string(n) + " for " + env;
  for (auto& m : machine) here += (here.empty() ? "" : ", ") + m;
  warnings.push_back({{"name", kTestEnvironmentsFile},
                      {"problem", std::to_string(elsewhere.size()) + " test(s) were not performed: they are for other "
                                  "environments than this machine's (" + here + "): " + counts + ". They are still to be "
                                  "run where they are for (hs tests env lists them)"}});
}

// A test not performed here has no result here: an older one, from before it was flagged, would
// show in the summaries as this machine's.
void forget_results(Repo& repo, const nlohmann::json& elsewhere) {
  Stmt del(repo.store().db(), "DELETE FROM test_result WHERE test = ?");
  for (auto& e : elsewhere) {
    del.bind(1, e.value("name", "")).run();
    del.reset();
  }
}

// Keeps a verification as the result for a state, and does what a passing one does.
void keep_verification(Repo& repo, const Hash& scope_work, const Hash& ns, nlohmann::json& report, const std::string& note = "") {
  std::string status = report["status"];
  Stmt st(repo.store().db(),
          "INSERT OR REPLACE INTO verification(ns, status, time, agent, report) VALUES (?, ?, ?, ?, ?)");
  st.bind(1, ns).bind(2, status).bind(3, now_seconds()).bind(4, repo.agent()).bind(5, report.dump()).run();
  size_t known = report.value("known_failures", nlohmann::json::array()).size();
  repo.record("verify", scope_work, "", status + ": " + std::to_string(report["tests_run"].size()) + " tests, " +
                                            std::to_string(report["failures"].size()) + " failures" +
                                            (known ? ", " + std::to_string(known) + " known failures not counted" : "") +
                                            (report.contains("other_environments")
                                                 ? ", " + std::to_string(report["other_environments"].size()) + " not performed here (for other environments)"
                                                 : "") + note);
  if (status == "passed") {
    try {  // no hub: this is where a state is accepted, so what it left out is owed from here (ops/owed.h)
      if (!coordinated_by_hub(repo)) owed_pushed(repo, report);
    } catch (std::exception& e) {
      report["warnings"].push_back({{"name", "owed runs"}, {"problem", std::string("could not record them: ") + e.what()}});
    }
    try {  // no hub: requests resolved on this branch are done now their tests passed
      if (int n = land_verified(repo)) report["requests_done"] = n;
    } catch (std::exception& e) {
      report["warnings"].push_back({{"name", "requests"}, {"problem", std::string("could not mark requests done: ") + e.what()}});
    }
  }
}

}  // namespace

nlohmann::json carry_verification(Repo& repo, const Hash& from) {
  Store& s = repo.store();
  CommitScope scope = commit_scope(repo, {});
  if (scope.ns == from) return nullptr;
  std::string old;
  {
    Stmt st(s.db(), "SELECT report FROM verification WHERE ns = ?");
    st.bind(1, from);
    if (!st.step()) return nullptr;
    old = st.text(0);
  }
  // Only where nothing but the rules differs: the same code and the same tests gave these results.
  Namespace a = load_namespace(s, from), b = load_namespace(s, scope.ns);
  std::vector<KnownFailure> known = known_failures(s, b);
  std::vector<TestEnvironment> envs = test_environments(s, b);
  const std::set<std::string> machine = machine_environments(repo.config());
  for (const char* rules : {kKnownFailuresFile, kTestEnvironmentsFile}) a.files.erase(rules), b.files.erase(rules);
  if (hash_namespace(a) != hash_namespace(b)) return nullptr;
  nlohmann::json report = nlohmann::json::parse(old);
  if (!report.contains("tests_run")) return nullptr;
  const std::string platform = host_platform();
  nlohmann::json failures = nlohmann::json::array(), warnings = nlohmann::json::array(),
                 known_failed = nlohmann::json::array(), fixed = nlohmann::json::array(),
                 elsewhere = nlohmann::json::array(), ran = nlohmann::json::array();
  // A test that run left out for its environment and that is for this machine now has no result
  // to judge: that takes a run.
  for (auto& e : report.value("other_environments", nlohmann::json::array())) {
    const TestEnvironment* flag = environment_of(envs, e.value("name", ""));
    if (!flag || flag->passes_in(machine)) return nullptr;
    elsewhere.push_back({{"name", e.value("name", "")}, {"env", flag->env}, {"why", flag->why_not(machine)}});
  }
  for (auto& f : report.value("failures", nlohmann::json::array()))
    if (f.value("problem", "") != "test failed" && f.value("name", "") != kKnownFailuresFile &&
        f.value("name", "") != kTestEnvironmentsFile)
      failures.push_back(f);
  for (auto& t : report["tests_run"]) {
    std::string name = t.value("test", "");
    // Run then, and not for this machine by the rules as they are now: its result here says nothing.
    if (const TestEnvironment* flag = environment_of(envs, name); flag && !flag->passes_in(machine)) {
      elsewhere.push_back({{"name", name}, {"env", flag->env}, {"why", flag->why_not(machine)}});
      continue;
    }
    bool failed = t.value("status", "") != "passed";
    const KnownFailure* k = known_failure_of(known, name, platform);
    t.erase("known");
    if (failed && k) t["known"] = k->reason, known_failed.push_back({{"name", name}, {"reason", k->reason}});
    else if (failed && !t.value("owed", false)) failures.push_back({{"name", name}, {"problem", "test failed"}});
    else if (!failed && k) fixed.push_back(name);
    ran.push_back(t);
  }
  report["tests_run"] = ran;
  forget_results(repo, elsewhere);
  for (auto& w : report.value("warnings", nlohmann::json::array()))
    if (w.value("name", "") != kKnownFailuresFile && w.value("name", "") != kTestEnvironmentsFile) warnings.push_back(w);
  note_elsewhere(report, warnings, elsewhere, machine);
  note_known(report, warnings, known_failed, fixed);
  report["namespace"] = short_hash(scope.ns);
  report["carried_from"] = short_hash(from);
  report["status"] = failures.empty() ? "passed" : "failed";
  report["failures"] = failures;
  report["warnings"] = warnings;
  keep_verification(repo, scope.work, scope.ns, report,
                    " (the test results of the run on #" + short_hash(from) + "; only the known failures changed)");
  return report;
}

nlohmann::json run_tests(Repo& repo, const std::vector<std::string>& tests) {
  return verify(repo, false, {}, false, {}, &tests);
}

nlohmann::json verify(Repo& repo, bool all, const std::vector<std::string>& only, bool whole_state, const Hash& state,
                      const std::vector<std::string>* tests_only) {
  OperationLog audit(repo.hs_dir()/"logs","verify",{{"agent",repo.agent()},{"all",all}});
  VerificationLock verification_lock(repo.hs_dir() / "verify");
  Store& s = repo.store();
  // The state under test is the one a commit by this agent takes: HEAD and
  // its own changes, without other agents' unfinished ones.
  CommitScope scope;
  if (!state.empty()) scope.base = repo.head_ns_hash(), scope.work = repo.work_ns_hash(), scope.ns = state;
  else if (whole_state) scope.base = repo.head_ns_hash(), scope.work = scope.ns = repo.work_ns_hash();
  else scope = commit_scope(repo, only);
  Hash work_hash = scope.ns;
  const bool partial = scope.ns != scope.work;
  audit.annotate({{"namespace",work_hash}});
  Namespace work = load_namespace(s, work_hash);
  nlohmann::json report = {{"namespace", short_hash(work_hash)}};
  if (!scope.left.empty()) {
    nlohmann::json left = nlohmann::json::array();
    for (auto& c : scope.left) left.push_back({{"name", c.name}, {"change", c.kind}, {"by", c.by}});
    report["left_uncommitted"] = left;
  }
  // The index describes the whole working state. Where that holds more than
  // the state under test, rows come from the tested namespace itself.
  std::map<std::string, std::vector<FlatDef>> flat;
  std::map<std::string, std::string> name_of_id;
  auto to_row = [](const FlatDef& f) {
    IndexRow r;
    r.qname = f.qname, r.short_name = f.def.name, r.file = f.file, r.hash = f.hash, r.lineage = f.lineage;
    r.kind = f.def.kind, r.lang = f.def.lang, r.parent = f.parent, r.seq = f.seq;
    return r;
  };
  auto row_of = [&](const std::string& qname) -> std::optional<IndexRow> {
    if (!partial) return row_by_qname(repo, qname);
    std::string file = qname.substr(0, qname.find(':'));
    auto it = flat.find(file);
    if (it == flat.end()) it = flat.emplace(file, flatten_file(s, work, file)).first;
    for (auto& f : it->second)
      if (f.qname == qname) return to_row(f);
    return std::nullopt;
  };
  auto rows_of_lineage = [&](const std::string& id) {
    if (!partial) return rows_by_lineage(repo, id);
    if (name_of_id.empty())
      for (auto& [q, i] : work.lineage) name_of_id[i] = q;
    std::vector<IndexRow> out;
    auto it = name_of_id.find(id);
    if (it != name_of_id.end())
      if (auto r = row_of(it->second)) out.push_back(*r);
    return out;
  };
  nlohmann::json failures = nlohmann::json::array(), warnings = nlohmann::json::array();
  // Tests this project knows to fail here (ops/known.h). A list that cannot be read passes nothing.
  std::vector<KnownFailure> known;
  try {
    known = known_failures(s, work);
  } catch (std::exception& e) {
    failures.push_back({{"name", kKnownFailuresFile}, {"problem", e.what()}});
  }
  const std::string platform = host_platform();
  nlohmann::json known_failed = nlohmann::json::array(), known_fixed = nlohmann::json::array();
  // The environments tests are flagged for, and this machine's. A test for another environment is
  // not performed here, and the report says so for each; one for this machine, or with no flag, runs.
  std::vector<TestEnvironment> envs;
  std::set<std::string> machine{platform};
  try {
    envs = test_environments(s, work);
    machine = machine_environments(repo.config());
  } catch (std::exception& e) {
    failures.push_back({{"name", kTestEnvironmentsFile}, {"problem", e.what()}});
    envs.clear();
  }
  nlohmann::json elsewhere = nlohmann::json::array();

  // Which definitions are under review.
  std::vector<IndexRow> targets;
  if (tests_only) {
    // Just these tests, whatever changed.
    for (auto& name : *tests_only) {
      auto r = row_of(name);
      if (!r) r = row_of(resolve_name(repo, name).qname);
      if (!r) throw std::runtime_error("no test " + name + " in the state under test");
      if (!is_test_def(r->file, r->qname, &repo.config())) throw std::runtime_error(name + " is not a test definition");
      targets.push_back(*r);
    }
  } else if (all) {
    if (partial)
      for (auto& f : flatten(s, work)) targets.push_back(to_row(f));
    else
      targets = list_defs(repo, "");
  } else {
    auto d = diff_namespaces(s, load_namespace(s, verify_base(repo)), work);
    for (auto& c : d.defs)
      if (c.kind != "removed")
        if (auto r = row_of(c.new_name)) targets.push_back(*r);
  }
  nlohmann::json tnames = nlohmann::json::array();
  for (auto& t : targets) tnames.push_back(t.qname);
  report["definitions"] = tnames;

  // Policy: linked tests and size.
  std::vector<std::string> names;
  for (auto& t : targets) names.push_back(t.qname);
  for (auto& w : missing_tests(repo, work, &names)) {
    nlohmann::json j = {{"name", w.qname}, {"problem", "no test cases linked"}};
    (repo.config().tests_require == "block" ? failures : warnings).push_back(j);
  }
  for (auto& t : targets) {
    if (t.kind == "namespace") continue;
    Stmt st(s.db(), "SELECT lines FROM def_info WHERE hash = ?");
    st.bind(1, t.hash);
    if (!st.step()) continue;
    int lines = (int)st.integer(0);
    if (repo.config().max_lines > 0 && lines > repo.config().max_lines)
      failures.push_back({{"name", t.qname}, {"problem", "too long: " + std::to_string(lines) + " lines"}});
    else if (repo.config().warn_lines > 0 && lines > repo.config().warn_lines)
      warnings.push_back({{"name", t.qname}, {"problem", "long: " + std::to_string(lines) + " lines; consider splitting"}});
  }

  // Tests to run: tests linked to the targets, targets that are tests, and the
  // same for everything that calls a target (up to impact_depth levels), since
  // a change to add() can break mul() which calls it.
  std::map<std::string, std::set<std::string>> suites_of_test;  // test -> suite hashes
  std::map<std::string, IndexRow> test_rows;
  std::set<std::string> covered;
  nlohmann::json impacted = nlohmann::json::array();
  auto add_tests_of = [&](const IndexRow& t) {
    if (!covered.insert(t.qname).second) return;
    if (is_test_def(t.file, t.qname, &repo.config())) {
      test_rows[t.qname] = t;
      return;
    }
    auto it = work.tests.find(t.lineage);
    if (it == work.tests.end()) return;
    Hash suite = suite_hash(repo, work, t.qname);
    for (auto& tid : it->second)
      for (auto& tr : rows_of_lineage(tid)) {
        test_rows[tr.qname] = tr;
        suites_of_test[tr.qname].insert(suite);
      }
  };
  for (auto& t : targets) add_tests_of(t);
  int depth = repo.config().tests_impact_depth;
  bool has_tests = !work.tests.empty() || !test_rows.empty();
  if (depth > 0 && !has_tests) {
    Stmt defs(s.db(), "SELECT file,qname FROM name_index WHERE kind IN ('function','method')");
    while (defs.step())
      if (is_test_def(defs.text(0), defs.text(1), &repo.config())) { has_tests = true; break; }
  }
  if (depth > 0 && has_tests && !tests_only) {
      std::vector<std::string> roots;
      for (auto& t : targets)
        if (t.kind != "namespace" && !is_test_def(t.file, t.qname, &repo.config())) roots.push_back(t.qname);
      nlohmann::json r = reach_many(repo, roots, depth, true);
      for (auto& level : r["levels"])
        for (auto& e : level) {
          std::string caller = e["name"].get<std::string>();
          if (covered.count(caller)) continue;
          auto row = row_of(caller);
          if (!row) continue;
          if (!is_test_def(row->file, row->qname, &repo.config())) impacted.push_back(caller);
          add_tests_of(*row);
        }
  }
  report["impacted"] = impacted;

  nlohmann::json ran = nlohmann::json::array();
  for (auto it = test_rows.begin(); it != test_rows.end();) {
    const TestEnvironment* flag = environment_of(envs, it->first);
    if (!flag || flag->passes_in(machine)) {
      ++it;
      continue;
    }
    std::string why = flag->why_not(machine);
    elsewhere.push_back({{"name", it->first}, {"env", flag->env}, {"why", why}});
    // Asked for by name (a requirement's evaluator): it has a result, and the result is that it was not run.
    if (tests_only)
      ran.push_back({{"test", it->first}, {"status", "skipped"}, {"test_hash", it->second.hash}, {"suites", nlohmann::json::array()},
                     {"output", "not performed on this machine: " + why}});
    it = test_rows.erase(it);
  }
  forget_results(repo, elsewhere);
  // Runs owed to this machine's environment (ops/owed.h): tests that pushes from machines they
  // are not for left out. With that push here they are run now. One that is not among this
  // change's own tests is only reported: its failure is not this agent's.
  std::set<std::string> owed_here, owed_only;
  nlohmann::json owed_results = nlohmann::json::array();
  if (!tests_only && state.empty()) {
    std::map<std::string, bool> has;
    for (auto& o : owed_list(repo)) {
      std::string name = o.value("test", ""), commit = o.value("commit", "");
      if (!has.count(commit)) has[commit] = in_history(repo, commit);
      if (!has[commit]) continue;  // the change it is owed for is not in this state yet: after a pull
      const TestEnvironment* flag = environment_of(envs, name);
      if (flag && !flag->passes_in(machine)) continue;
      auto row = row_of(name);
      if (!row || !is_test_def(row->file, row->qname, &repo.config())) {
        owed_results.push_back({{"test", name}, {"status", "gone"}});  // the test is no more
        continue;
      }
      owed_here.insert(name);
      if (test_rows.emplace(name, *row).second) owed_only.insert(name);
    }
  }
  if (!test_rows.empty()) {
    fs::path tree = repo.hs_dir() / "verify" / "tree";
    render_to(repo, tree, work_hash);
    // Python trusts a cached .pyc when the source's size and mtime second match,
    // so an edit like "a + b" -> "a - b" rendered within the same second would
    // run the old code. Drop the caches and stop new ones being written.
    std::vector<fs::path> caches;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(tree, ec); it != fs::recursive_directory_iterator(); it.increment(ec))
      if (it->is_directory() && it->path().filename() == "__pycache__") {
        caches.push_back(it->path());
        it.disable_recursion_pending();
      }
    for (auto& c : caches) fs::remove_all(c, ec);
#ifdef _WIN32
    _putenv_s("PYTHONDONTWRITEBYTECODE", "1");
#else
    setenv("PYTHONDONTWRITEBYTECODE", "1", 1);
#endif
    // Batch per file; if a batch fails, run its tests one by one to attribute.
    // C/C++ builds done in this run, by the folder of their [tests.path] ("" is
    // the build of [tests]); code stays 0 unless the build fails.
    std::map<std::string, RunResult> cpp_builds;
    std::map<std::string, std::vector<const IndexRow*>> by_file;
    for (auto& [q, r] : test_rows) by_file[r.file].push_back(&r);
    for (auto& [file, rows] : by_file) {
      // Run from the test file's own project root so its imports resolve,
      // with node ids relative to that root.
      std::string root = rows[0]->lang == "python" ? python_root(tree, file) : "";
      fs::path dir = root.empty() ? tree : tree / from_utf8(root);
      bool gd = rows[0]->lang == "gdscript", cpp = rows[0]->lang == "cpp";
      auto node_of = [&](const IndexRow* r) {
        if (cpp) return cpp_test_id(signature_of(s, r->hash), r->qname);
        if (gd) return godot_res_path(tree, file) + "::" + r->qname.substr(r->qname.rfind('.') == std::string::npos
                                                                                ? r->qname.find(':') + 1
                                                                                : r->qname.rfind('.') + 1);
        std::string n = pytest_node(r->qname);
        return root.empty() ? n : n.substr(root.size() + 1);
      };
      std::vector<std::string> nodes;
      if (gd && rows.size() > 1) nodes.push_back(godot_res_path(tree, file));  // the whole file in one run
      else
        for (auto* r : rows) nodes.push_back(node_of(r));
      const Config::CppSuite* suite = cpp ? cpp_suite_for(repo.config(), file) : nullptr;
      std::string cmd = command_for(repo, rows[0]->lang, nodes, suite);
      if (cmd.empty()) {
        warnings.push_back({{"name", file}, {"problem", "no test command for " + rows[0]->lang +
                                                            " (set [tests] " + rows[0]->lang + " in .hs/config.toml)"}});
        continue;
      }
      // C/C++: each build runs once, before its first test; if it fails,
      // every test that needs it fails with its output.
      RunResult cpp_build{0, ""};
      if (cpp) {
        auto built = cpp_builds.find(suite ? suite->path : "");
        if (built == cpp_builds.end()) {
          const std::string& build = suite ? suite->build : repo.config().test_build_cpp;
          std::string label = suite ? "[tests.path.\"" + suite->path + "\"] cpp_build" : "[tests] cpp_build";
          RunResult b{0, ""};
          if (!build.empty()) b = run_in(tree, build);
          if (b.code != 0) {
            b.output = "C++ build failed (" + label + "):\n" + b.output;
            failures.push_back({{"name", label}, {"problem", "C++ build failed"}});
          }
          built = cpp_builds.emplace(suite ? suite->path : "", b).first;
        }
        cpp_build = built->second;
      }
      bool build_failed = cpp && cpp_build.code != 0;
      RunResult batch = build_failed ? cpp_build : run_in(dir, cmd);
      // A file whose tests are all known failures is run once: there is nobody to attribute a failure to.
      bool all_known = !tests_only && !known.empty() &&
                       std::all_of(rows.begin(), rows.end(), [&](const IndexRow* r) { return known_failure_of(known, r->qname, platform); });
      for (auto* r : rows) {
        RunResult one = batch;
        if (batch.code != 0 && rows.size() > 1 && !build_failed && !all_known)
          one = run_in(dir, command_for(repo, r->lang, {node_of(r)}, suite));
        const KnownFailure* is_known = tests_only ? nullptr : known_failure_of(known, r->qname, platform);
        std::string status = one.code == 0 ? "passed" : "failed";
        nlohmann::json j = {{"test", r->qname}, {"status", status}, {"test_hash", r->hash}};
        {
          nlohmann::json su = nlohmann::json::array();
          for (auto& x : suites_of_test[r->qname])
            if (!x.empty()) su.push_back(x);
          j["suites"] = su;
        }
        const bool only_owed = owed_only.count(r->qname) > 0;
        if (only_owed) j["owed"] = true;
        if (one.code != 0) {
          j["output"] = one.output;
          if (is_known) j["known"] = is_known->reason, known_failed.push_back({{"name", r->qname}, {"reason", is_known->reason}});
          else if (!only_owed) failures.push_back({{"name", r->qname}, {"problem", "test failed"}});
        } else if (is_known) {
          known_fixed.push_back(r->qname);
        }
        if (owed_here.count(r->qname)) {
          nlohmann::json res = {{"test", r->qname}, {"status", status}};
          if (one.code != 0) res["output"] = one.output;
          if (is_known) res["known"] = is_known->reason;
          owed_results.push_back(res);
        }
        ran.push_back(j);
        Stmt rec(s.db(),
                 "INSERT OR REPLACE INTO test_result(suite, test, test_hash, status, time, output) "
                 "VALUES (?, ?, ?, ?, ?, ?)");
        std::set<std::string> suites = suites_of_test[r->qname];
        if (suites.empty()) suites.insert("");
        for (auto& suite : suites) {
          rec.bind(1, suite).bind(2, r->qname).bind(3, r->hash).bind(4, status)
              .bind(5, now_seconds()).bind(6, one.code == 0 ? "" : one.output).run();
          rec.reset();
        }
      }
    }
  }

  // Per-function summary for everything under review or impacted.
  {
    std::set<std::string> fn;
    for (auto& t : targets) fn.insert(t.qname);
    for (auto& n : impacted) fn.insert(n.get<std::string>());
    nlohmann::json funcs = nlohmann::json::array();
    for (auto& [q, t] : test_summaries(repo, work, &fn)) {
      if (t.total == 0 && !t.needs_tests) continue;
      nlohmann::json j = t.to_json();
      j["name"] = q;
      funcs.push_back(j);
    }
    report["functions"] = funcs;
  }

  note_known(report, warnings, known_failed, known_fixed);
  note_elsewhere(report, warnings, elsewhere, machine);
  // The state under test is the shared one (what the hub has; without a hub, the last commit): what
  // owed tests did on it stands. With changes of this agent's on top, their results stand once pushed.
  const bool committed = coordinated_by_hub(repo) ? work_hash == verify_base(repo) : work_hash == repo.head_ns_hash();
  if (!owed_results.empty()) {
    int passed = 0, failed = 0, gone = 0;
    nlohmann::json brief = nlohmann::json::array();
    for (auto& o : owed_results) {
      std::string st = o.value("status", "");
      bool is_known = o.contains("known");
      passed += st == "passed", gone += st == "gone", failed += st == "failed" && !is_known;
      brief.push_back({{"test", o["test"]}, {"status", is_known && st == "failed" ? "known failure" : st},
                       {"counted", st == "failed" && !owed_only.count(o.value("test", ""))}});
    }
    report["owed_run"] = brief;
    std::string text = std::to_string(owed_results.size() - gone) + " test run(s) owed to this environment were performed: " +
                       std::to_string(passed) + " passed, " + std::to_string(failed) + " failed. Pushes from machines "
                       "these tests are not for left them out (hs tests pending).";
    if (failed) text += " A failure among them is not counted against your change unless your change reaches the test; "
                        "it is recorded, and whoever pushed is told.";
    if (!committed) text += " This state has changes the hub does not have: these results stand once it is pushed.";
    warnings.push_back({{"name", "owed runs"}, {"problem", text}});
  }
  std::string status = failures.empty() ? "passed" : "failed";
  report["status"] = status;
  report["tests_run"] = ran;
  report["failures"] = failures;
  report["warnings"] = warnings;
  if (tests_only) return report;  // a run of tests, not a verification of the state
  keep_verification(repo, scope.work, work_hash, report);
  if (committed && !owed_results.empty()) {
    try {
      auto head = repo.head_commit();
      owed_ran(repo, owed_results, head ? *head : std::string());
    } catch (std::exception& e) {
      report["warnings"].push_back({{"name", "owed runs"}, {"problem", std::string("could not report them: ") + e.what()}});
    }
  }
  audit.annotate({{"status",status},{"tests",ran.size()},{"failures",failures.size()},{"warnings",warnings.size()}});
  if(status!="passed")audit.error("verification failed");
  return report;
}

}  // namespace hs
