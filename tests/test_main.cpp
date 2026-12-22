// Unit tests. Set HS_ROUNDTRIP_DIR to a folder of Python code to also check
// that every file in it imports and renders back byte-for-byte.
#include <cstdlib>
#include <functional>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "core/hash.h"
#include "core/model.h"
#include "core/util.h"
#include "lang/lang.h"
#include "ops/migrate.h"
#include "ops/workrows.h"
#include "ops/build.h"
#include "ops/context.h"
#include "ops/edit.h"
#include "hub/backend.h"
#include "hub/access.h"
#include "hub/service.h"
#include "hub/workspace.h"
#include "mcp/server.h"
#include "ops/work.h"
#include "ops/history.h"
#include "ops/locks.h"
#include "ops/publish.h"
#include "ops/sync.h"
#include "ops/query.h"
#include "ops/tests.h"
#include "ops/verify.h"
#include "ops/import_render.h"
#include "ops/index.h"
#include "ops/repo.h"
#include "ops/reqs.h"
#include "ops/review.h"
#include "ops/scope.h"
#include "ops/diff.h"
#include "ops/cleanup.h"

using namespace hs;

static int g_failed = 0, g_passed = 0;
#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (cond) ++g_passed;                                                           \
    else {                                                                          \
      ++g_failed;                                                                   \
      std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n";    \
    }                                                                               \
  } while (0)

struct Test {
  const char* name;
  std::function<void()> fn;
};
static std::vector<Test>& tests() {
  static std::vector<Test> t;
  return t;
}
struct Register {
  Register(const char* n, std::function<void()> f) { tests().push_back({n, std::move(f)}); }
};
#define TEST(name)                                     \
  static void test_##name();                           \
  static Register reg_##name(#name, test_##name);      \
  static void test_##name()

static fs::path temp_dir(const std::string& name) {
  fs::path p = fs::temp_directory_path() / ("hs_test_" + name + "_" + new_uuid().substr(0, 8));
  fs::create_directories(p);
  return p;
}

TEST(hash_is_stable) {
  CHECK(hash_bytes("def", "abc") == hash_bytes("def", "abc"));
  CHECK(hash_bytes("def", "abc") != hash_bytes("file", "abc"));
  CHECK(hash_bytes("x", "").size() == 52);
}

TEST(dedent_indent) {
  std::string prefix;
  CHECK(dedent("    a\n\n      b\n", &prefix) == "a\n\n  b\n");
  CHECK(prefix == "    ");
  CHECK(indent("a\n\n  b\n", "    ") == "    a\n\n      b\n");
}

TEST(glob) {
  CHECK(glob_match("*.py", "a.py"));
  CHECK(!glob_match("*.py", "d/a.py"));
  CHECK(glob_match("**/*.py", "d/e/a.py"));
  CHECK(glob_match("data/**", "data/x/y"));
}

TEST(python_split) {
  const Language* py = language_by_name("python");
  std::string src = read_file(fs::path(HS_FIXTURES) / "py" / "sample.py");
  auto chunks = py->split(src);
  std::vector<std::string> names;
  for (auto& c : chunks) names.push_back(c.name);
  std::vector<std::string> want = {"greet", "decorated", "Server", "fetch", "one_liner"};
  CHECK(names == want);
  // greet takes its two comment lines
  CHECK(starts_with(src.substr(chunks[0].begin), "# A comment attached to greet."));
  // Server has its methods and nested class as children
  std::vector<std::string> kids;
  for (auto& c : chunks[2].children) kids.push_back(c.name);
  std::vector<std::string> want_kids = {"__init__", "address", "start", "prepare", "Config"};
  CHECK(kids == want_kids);
  CHECK(chunks[2].children[0].kind == "method");
  CHECK(chunks[2].children[1].kind == "method");
  CHECK(starts_with(src.substr(chunks[2].children[1].begin), "    # Comment above start."));
  CHECK(chunks[2].children[4].children.size() == 1);
}

TEST(python_analyze) {
  const Language* py = language_by_name("python");
  auto a = py->analyze("    def f(self, x):\n        \"\"\"Doc line.\"\"\"\n        return self.g(x) + h(1)\n");
  CHECK(a.signature == "def f(self, x)");
  CHECK(a.doc == "Doc line.");
  CHECK(a.calls.size() == 2);
  // Same tokens, different formatting and comments: same normalized hash.
  auto b = py->analyze("def f(self,x):  # c\n    \"\"\"Doc line.\"\"\"\n    return self.g( x )+h(1)\n");
  auto c = py->analyze("def f(self, x):\n    \"\"\"Doc line.\"\"\"\n    return self.g(x) - h(1)\n");
  auto a2 = py->analyze("def f(self, x):\n    \"\"\"Doc line.\"\"\"\n    return self.g(x) + h(1)\n");
  CHECK(a2.norm == b.norm);
  CHECK(a2.norm != c.norm);
}

TEST(cpp_split) {
  const Language* cpp = language_by_name("cpp");
  std::string src = read_file(fs::path(HS_FIXTURES) / "cpp" / "sample.hpp");
  auto chunks = cpp->split(src);
  std::vector<std::string> names;
  for (auto& c : chunks) names.push_back(c.kind + " " + c.name);
  if (std::getenv("HS_DEBUG")) {
    std::function<void(const std::vector<Chunk>&, int)> dump = [&](const std::vector<Chunk>& v, int d) {
      for (auto& c : v) {
        std::cerr << std::string(d * 2, ' ') << c.kind << " " << c.name << "\n";
        dump(c.children, d + 1);
      }
    };
    dump(chunks, 0);
  }
  CHECK((names == std::vector<std::string>{"namespace demo", "struct Anonymous", "struct Named"}));
  std::vector<std::string> kids;
  for (auto& c : chunks[0].children) kids.push_back(c.kind + " " + c.name);
  CHECK((kids == std::vector<std::string>{"struct Point", "class Shape", "enum Color", "function twice",
                                          "function add", "function add", "method Shape::normalize"}));
  // Comment above Point is attached; class members split out.
  CHECK(starts_with(src.substr(chunks[0].children[0].begin), "// A point in 2D."));
  std::vector<std::string> members;
  for (auto& c : chunks[0].children[1].children) members.push_back(c.name);
  CHECK((members == std::vector<std::string>{"~Shape", "scale"}));
  auto a = cpp->analyze(src.substr(chunks[0].children[6].begin, chunks[0].children[6].end - chunks[0].children[6].begin));
  CHECK(a.signature == "void Shape::normalize()");
  CHECK(a.calls.size() == 1 && a.calls[0].name == "helper::clamp");
}

static bool roundtrip_file(Store& s, const std::string& path, const std::string& bytes) {
  FileEntry e = store_file(s, path, bytes);
  return render_entry(s, e) == bytes;
}

// Test framework macros (GoogleTest, Catch2, doctest, Boost.Test) become test
// functions named after the macro and its arguments.
TEST(cpp_test_macros) {
  const Language* cpp = language_by_name("cpp");
  std::string src =
      "#include <gtest/gtest.h>\n"
      "\n"
      "TEST(MathTest, Add) {\n  EXPECT_EQ(add(1, 2), 3);\n}\n"
      "\n"
      "TEST_F(Fixture, Mul) { EXPECT_EQ(mul(2, 3), 6); }\n"
      "\n"
      "// Adds things.\n"
      "TEST_CASE(\"adds {1.5}: yes\", \"[math]\")\n{\n  REQUIRE(add(1, 2) == 3);\n}\n"
      "\n"
      "SCENARIO(\"vectors grow\") {\n  GIVEN(\"a vector\") { WHEN(\"pushed\") { THEN(\"bigger\") {} } }\n}\n"
      "\n"
      "BOOST_AUTO_TEST_CASE(boost_case) {\n  BOOST_CHECK(true);\n}\n"
      "\n"
      "class URL {\n  URL() {}\n};\n"
      "\n"
      "static void helper() {}\n";
  auto chunks = cpp->split(src);
  std::vector<std::string> names;
  for (auto& c : chunks) names.push_back(c.kind + " " + c.name);
  CHECK((names == std::vector<std::string>{"function TEST(MathTest,Add)", "function TEST_F(Fixture,Mul)",
                                          "function TEST_CASE(adds_{1_5}__yes)", "function SCENARIO(vectors_grow)",
                                          "function BOOST_AUTO_TEST_CASE(boost_case)", "class URL",
                                          "function helper"}));
  if (chunks.size() == 7) {
    CHECK(chunks[5].children.size() == 1 && chunks[5].children[0].name == "URL");  // a constructor, not a macro
    std::string tc = src.substr(chunks[2].begin, chunks[2].end - chunks[2].begin);
    CHECK(starts_with(tc, "// Adds things.\nTEST_CASE(") && ends_with(tc, "}\n"));  // comment and block included
    CHECK(cpp->analyze(tc).signature == "TEST_CASE(\"adds {1.5}: yes\", \"[math]\")");
  }
  CHECK(is_test_def("src/math_test.cpp", "src/math_test.cpp:TEST(MathTest,Add)"));
  CHECK(is_test_def("src/math.cpp", "src/math.cpp:TEST_CASE(adds)"));  // a test wherever it is
  CHECK(is_test_def("tests/a.cpp", "tests/a.cpp:SCENARIO(x)"));
  CHECK(!is_test_def("tests/a.cpp", "tests/a.cpp:helper"));
  CHECK(!is_test_def("src/a.cpp", "src/a.cpp:URL.URL"));
  CHECK(is_test_file("src/math_tests.cpp"));
  fs::path dir = temp_dir("cppmacros");
  {
    Store s(to_generic(dir / "store.db"));
    CHECK(roundtrip_file(s, "t.cpp", src));
    CHECK(roundtrip_file(s, "test_math.cpp", read_file(fs::path(HS_FIXTURES) / "cpp_tests" / "tests" / "test_math.cpp")));
  }
  fs::remove_all(dir);
}

TEST(roundtrip_fixtures) {
  fs::path dir = temp_dir("rt");
  {
    Store s(to_generic(dir / "store.db"));
    std::string src = read_file(fs::path(HS_FIXTURES) / "py" / "sample.py");
    CHECK(roundtrip_file(s, "sample.py", src));
    // CRLF line endings and no trailing newline
    std::string crlf;
    for (char c : src) {
      if (c == '\n') crlf += '\r';
      crlf += c;
    }
    CHECK(roundtrip_file(s, "crlf.py", crlf));
    CHECK(roundtrip_file(s, "nonl.py", "def a():\n    return 1"));
    CHECK(roundtrip_file(s, "empty.py", ""));
    CHECK(roundtrip_file(s, "broken.py", "def a(:\n  pass\nclass\n\ndef b():\n    return 2\n"));
    CHECK(roundtrip_file(s, "bin.dat", std::string("\x00\x01\xff", 3)));
  }
  fs::remove_all(dir);
}

TEST(import_render_project) {
  fs::path dir = temp_dir("proj");
  {
    auto repo = Repo::init(dir, "t");
    auto r = import_path(*repo, fs::path(HS_FIXTURES) / "py", "pkg");
    CHECK(r.files == 2);
    CHECK(r.defs >= 10);
    fs::path out = dir / "out";
    auto rr = render_to(*repo, out);
    CHECK(rr.written == 2);
    CHECK(read_file(out / "pkg" / "sample.py") == read_file(fs::path(HS_FIXTURES) / "py" / "sample.py"));
    auto rr2 = render_to(*repo, out);
    CHECK(rr2.written == 0 && rr2.unchanged == 2);
    CHECK(rr2.reused == 2);  // delta render: nothing regenerated
    // An edited file is noticed (size/mtime differ) and put back; the others are still reused.
    write_file(out / "pkg" / "sample.py", "x = 1\n");
    auto rr3 = render_to(*repo, out);
    CHECK(rr3.written == 1 && rr3.reused == 1);
    CHECK(read_file(out / "pkg" / "sample.py") == read_file(fs::path(HS_FIXTURES) / "py" / "sample.py"));
    // A deleted file comes back.
    fs::remove(out / "pkg" / "sample.py");
    auto rr4 = render_to(*repo, out);
    CHECK(rr4.written == 1 && rr4.reused == 1);
    // --full regenerates and compares everything, writing nothing that is already right.
    auto rr5 = render_to(*repo, out, "", {}, true);
    CHECK(rr5.written == 0 && rr5.unchanged == 2 && rr5.reused == 0);
  }
  fs::remove_all(dir);
}

TEST(remove_files) {
  fs::path dir = temp_dir("rmfile");
  {
    auto repo = Repo::init(dir, "t");
    import_path(*repo, fs::path(HS_FIXTURES) / "py", "pkg");
    import_path(*repo, fs::path(HS_FIXTURES) / "py", "other");
    size_t before = repo->work_ns().files.size();
    auto one = remove_files(*repo, {"pkg/sample.py"});
    CHECK(one.size() == 1 && one[0] == "pkg/sample.py");
    CHECK(repo->work_ns().files.size() == before - 1);
    CHECK(!repo->work_ns().files.count("pkg/sample.py"));
    for (auto& [q, id] : repo->work_ns().lineage) CHECK(q.rfind("pkg/sample.py", 0) != 0);  // its definitions went too
    auto folder = remove_files(*repo, {"other/"});
    CHECK(folder.size() == 2);
    CHECK(repo->work_ns().files.size() == before - 3);
    bool threw = false;
    try {
      remove_files(*repo, {"nope.txt"});
    } catch (const std::exception&) {
      threw = true;
    }
    CHECK(threw);
    fs::path out = dir / "out";
    render_to(*repo, out);
    CHECK(!fs::exists(out / "pkg" / "sample.py") && !fs::exists(out / "other"));
  }
  fs::remove_all(dir);
}

TEST(edit_keeps_identity) {
  fs::path dir = temp_dir("edit");
  {
    auto repo = Repo::init(dir, "t");
    import_path(*repo, fs::path(HS_FIXTURES) / "sample_project");
    autolink_tests(*repo);
    IndexRow add = resolve_name(*repo, "calc/ops.py:add");
    CHECK(!tests_info(*repo, add.qname)["tests"].empty());

    // Note on line 2, then rename add -> plus with a new first line.
    Namespace ns = repo->work_ns();
    add_note(*repo, ns, add.qname, 2, 2, "the sum");
    repo->set_work_ns(ns, "note");
    ns = repo->work_ns();
    auto o = replace_def(*repo, ns, add.qname, "def plus(a, b):\n    \"\"\"Sum.\"\"\"\n    return a + b\n",
                         short_hash(add.hash), "rename");
    CHECK(o.ok);
    commit_edits(*repo, ns, {&o});
    IndexRow plus = resolve_name(*repo, "calc/ops.py:plus");
    CHECK(plus.lineage == add.lineage);                       // same identity
    CHECK(!tests_info(*repo, plus.qname)["tests"].empty());   // tests followed
    Attach at = attach_of(repo->store(), repo->work_ns(), plus.lineage);
    CHECK(at.notes.size() == 1 && at.notes[0].from == 3);     // note moved down a line
    CHECK(at.context.size() == 1 && at.context[0].kind == "change");

    // Stale base hash is refused.
    ns = repo->work_ns();
    auto stale = replace_def(*repo, ns, plus.qname, "def plus(a, b):\n    return b + a\n", short_hash(add.hash));
    CHECK(!stale.ok);

    // A method edit keeps the class's other members; add and delete work.
    ns = repo->work_ns();
    auto m = add_def(*repo, ns, "calc/ops.py", "Calculator", "apply", "def peek(self):\n    return self.memory\n");
    CHECK(m.ok);
    auto d = delete_def(*repo, ns, "calc/ops.py:Calculator.clear");
    CHECK(d.ok);
    commit_edits(*repo, ns, {&m, &d});
    auto names = list_defs(*repo, "calc/ops.py:Calculator.");
    std::vector<std::string> got;
    for (auto& r : names) got.push_back(r.qname.substr(r.qname.rfind('.') + 1));
    CHECK((got == std::vector<std::string>{"__init__", "apply", "peek"}));
    std::string text = render_def(repo->store(), resolve_name(*repo, "Calculator").hash);
    CHECK(text.find("    def peek(self):\n        return self.memory\n") != std::string::npos);
  }
  fs::remove_all(dir);
}

// Verify after commit must still run the tests linked to what a push would send,
// and a failing test must fail verification. Needs python with pytest.
TEST(verify_runs_python_tests) {
  if (run_command(fs::current_path(), "python -m pytest --version").code != 0) {
    std::cerr << "  (skipped: python -m pytest not available)\n";
    return;
  }
  fs::path dir = temp_dir("verify");
  {
    auto repo = Repo::init(dir, "t");
    import_path(*repo, fs::path(HS_FIXTURES) / "sample_project");
    autolink_tests(*repo);
    commit(*repo, "import");
    auto r = verify(*repo, false);
    CHECK(r["status"] == "passed");
    CHECK(r["tests_run"].size() == 4);
    {
      std::set<std::string> one{"calc/ops.py:mul"};
      auto sums = test_summaries(*repo, repo->work_ns(), &one);
      CHECK(sums.count("calc/ops.py:mul") && sums["calc/ops.py:mul"].total >= 1 &&
            sums["calc/ops.py:mul"].passed == sums["calc/ops.py:mul"].total);
      CHECK(!r["functions"].empty());
    }
    // As if pushed: later verifies review only what the hub has not seen.
    repo->store().set_ref("remote/origin/main", *repo->head_commit());

    // Break add. Its own tests fail, and so does mul's test, because mul calls
    // add: verify follows callers through the graph.
    Namespace ns = repo->work_ns();
    IndexRow add = resolve_name(*repo, "calc/ops.py:add");
    auto o = replace_def(*repo, ns, add.qname, "def add(a, b):\n    return a - b\n", short_hash(add.hash), "break");
    CHECK(o.ok);
    commit_edits(*repo, ns, {&o});
    commit(*repo, "break add");
    auto bad = verify(*repo, false);
    if (bad["status"] != "failed") std::cerr << bad.dump(2) << "\n";
    CHECK(bad["status"] == "failed");
    bool mul_failed = false;
    for (auto& t : bad["tests_run"])
      if (t["test"] == "tests/test_ops.py:test_mul") mul_failed = t["status"] == "failed";
    CHECK(mul_failed);
    CHECK(bad["impacted"].size() == 1 && bad["impacted"][0] == "calc/ops.py:mul");
    {
      auto sums = test_summaries(*repo, repo->work_ns());
      CHECK(sums["calc/ops.py:add"].failed >= 1);
      CHECK(sums["calc/ops.py:add"].label().find("failed") != std::string::npos);
    }
  }
  fs::remove_all(dir);
}

// [tests] cpp_build compiles the generated tree once, then [tests] cpp runs the
// test binary filtered to the tests verify picked, named as the framework
// knows them ("Math.Add", "mul, by adding").
TEST(verify_runs_cpp_tests) {
  if (run_command(fs::current_path(), "g++ --version").code != 0) {
    std::cerr << "  (skipped: g++ not available)\n";
    return;
  }
  fs::path dir = temp_dir("verifycpp");
  auto set_tests = [&](const std::string& build) {
    std::string cfg = read_file(dir / ".hs" / "config.toml");
#ifdef _WIN32
    std::string run = ".\\cpp_tests.exe {tests}";  // cmd may not search the current folder
#else
    std::string run = "./cpp_tests.exe {tests}";
#endif
    write_file(dir / ".hs" / "config.toml", cfg + "\n[tests]\ncpp_build = \"" + build + "\"\ncpp = \"" + run + "\"\n");
    return Repo::open(dir);
  };
  {
    auto repo = Repo::init(dir, "t");
    import_path(*repo, fs::path(HS_FIXTURES) / "cpp_tests");
    autolink_tests(*repo);
    commit(*repo, "import");
  }
  {
    auto repo = set_tests("g++ -std=c++17 -o cpp_tests.exe tests/test_math.cpp");
    auto r = verify(*repo, false);
    if (r["status"] != "passed") std::cerr << r.dump(2) << "\n";
    CHECK(r["status"] == "passed");
    std::set<std::string> ran;
    for (auto& t : r["tests_run"]) ran.insert(t["test"].get<std::string>());
    CHECK((ran == std::set<std::string>{"tests/test_math.cpp:TEST(Math,Add)", "tests/test_math.cpp:TEST(Math,Neg)",
                                        "tests/test_math.cpp:TEST_CASE(mul,_by_adding)"}));
    repo->store().set_ref("remote/origin/main", *repo->head_commit());

    // Break add: its test fails, and so does mul's, which calls it; neg's
    // test isn't run.
    Namespace ns = repo->work_ns();
    IndexRow add = resolve_name(*repo, "mathlib.h:add");
    auto o = replace_def(*repo, ns, add.qname, "inline int add(int a, int b) {\n  return a - b;\n}\n",
                         short_hash(add.hash), "break");
    CHECK(o.ok);
    commit_edits(*repo, ns, {&o});
    commit(*repo, "break add");
    auto bad = verify(*repo, false);
    std::map<std::string, std::string> status;
    for (auto& t : bad["tests_run"]) status[t["test"].get<std::string>()] = t["status"].get<std::string>();
    if (status.size() != 2) std::cerr << bad.dump(2) << "\n";
    CHECK(bad["status"] == "failed");
    CHECK(status["tests/test_math.cpp:TEST(Math,Add)"] == "failed");
    CHECK(status["tests/test_math.cpp:TEST_CASE(mul,_by_adding)"] == "failed");
    CHECK(!status.count("tests/test_math.cpp:TEST(Math,Neg)"));
  }
  {
    // A failed build fails every C++ test, with the build's output.
    auto repo = set_tests("g++ -std=c++17 -o cpp_tests.exe tests/no_such_file.cpp");
    auto r = verify(*repo, true);
    CHECK(r["status"] == "failed");
    bool build_failure = false;
    for (auto& f : r["failures"]) build_failure = build_failure || f["name"] == "[tests] cpp_build";
    CHECK(build_failure);
    CHECK(r["tests_run"].size() == 3);
    for (auto& t : r["tests_run"])
      CHECK(t["status"] == "failed" && t["output"].get<std::string>().find("C++ build failed") != std::string::npos);
  }
  fs::remove_all(dir);
}

// Calls the hub service directly, as the HTTP server would.
// Records the working state as verified, as a passed hs verify does.
static void mark_verified(Repo& r) {
  Stmt st(r.store().db(), "INSERT OR REPLACE INTO verification(ns, status, time, agent, report) VALUES (?, 'passed', 0, 'test', '{}')");
  st.bind(1, r.work_ns_hash()).run();
}

struct InProcessHub : HubTransport {
  HubService& svc;
  std::string project;
  InProcessHub(HubService& s, std::string p) : svc(s), project(std::move(p)) {}
  // Sends the process's access key, as the HTTP transport does.
  nlohmann::json call(const std::string& op, const nlohmann::json& req) override {
    return svc.handle(project, op, req, access_key());
  }
};

TEST(hub_sync) {
  fs::path dir = temp_dir("hub");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);

    // Agent A imports, commits, and must verify before pushing.
    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    autolink_tests(*a);
    commit(*a, "import");
    bool refused = false;
    try {
      push(*a, hub);
    } catch (std::exception&) {
      refused = true;
    }
    CHECK(refused);  // not verified
    mark_verified(*a);
    auto pr = push(*a, hub);
    CHECK(pr["uploaded"].get<int>() > 10);

    // Agent B clones it.
    auto b = Repo::init(dir / "b", "demo");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    auto pl = pull(*b, hub);
    CHECK(b->work_ns_hash() == a->work_ns_hash());
    CHECK(render_def(b->store(), resolve_name(*b, "mul").hash) == render_def(a->store(), resolve_name(*a, "mul").hash));

    // A locks mul: the lock goes to the hub, and B can't take it.
    IndexRow mul = resolve_name(*a, "mul");
    acquire_lock(*a, mul.lineage, mul.qname);
    bool blocked = false;
    try {
      acquire_lock(*b, mul.lineage, mul.qname);
    } catch (std::exception&) {
      blocked = true;
    }
    CHECK(blocked);
    // After a pull, B's local edits respect the hub lock too.
    pull(*b, hub);
    Namespace nsb = b->work_ns();
    auto eb = replace_def(*b, nsb, mul.qname, "def mul(a, b):\n    return a * b\n", "");
    CHECK(!eb.ok);

    // A edits, commits, verifies, pushes; B fast-forwards.
    Namespace nsa = a->work_ns();
    auto ea = replace_def(*a, nsa, mul.qname, "def mul(a, b):\n    return a * b\n", "", "simpler");
    CHECK(ea.ok);
    commit_edits(*a, nsa, {&ea});
    commit(*a, "simpler mul");
    mark_verified(*a);
    push(*a, hub);
    auto pl2 = pull(*b, hub);
    CHECK(starts_with(pl2["result"].get<std::string>(), "fast-forward"));
    CHECK(render_def(b->store(), resolve_name(*b, "mul").hash) == "def mul(a, b):\n    return a * b\n");
    // Commit released A's lock locally; the next push synced that to the hub.
    CHECK(svc.handle("demo", "locks", {})["locks"].empty());

    // A stale push (B behind) is refused rather than overwriting.
    Namespace nsb2 = b->work_ns();
    auto eb2 = add_def(*b, nsb2, "calc/ops.py", "", "", "def neg(a):\n    return -a\n");
    commit_edits(*b, nsb2, {&eb2});
    commit(*b, "neg");
    Namespace nsa2 = a->work_ns();
    auto ea2 = add_def(*a, nsa2, "calc/ops.py", "", "", "def sq(a):\n    return a * a\n");
    commit_edits(*a, nsa2, {&ea2});
    commit(*a, "sq");
    for (auto* r : {a.get(), b.get()})
      mark_verified(*r);
    push(*a, hub);
    bool stale = false;
    try {
      push(*b, hub);
    } catch (std::exception&) {
      stale = true;
    }
    CHECK(stale);

    // Hub publishes the branch to a git working copy.
    Repo* hub_repo = backend->project("demo", false)->native_repo();
    write_file(hub_repo->hs_dir() / "config.toml",
               read_file(hub_repo->hs_dir() / "config.toml") + "\n[publish]\ngit_dir = \"git-out\"\n");
    auto hub_repo2 = Repo::open(hub_repo->root());
    auto pub = publish(*hub_repo2);
    CHECK(pub["changed"].get<bool>());
    CHECK(read_file(hub_repo->root() / "git-out" / "calc" / "ops.py").find("def sq(a):") != std::string::npos);
    auto pub2 = publish(*hub_repo2);
    CHECK(!pub2["changed"].get<bool>());
    CHECK(pub2.contains("skipped") && pub2["written"] == 0);  // the head is the one published: nothing rendered or read
    set_lock_transport_override(nullptr);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// A clone fetches objects a thousand at a time, the next batch while the last
// is stored. A hub that drops the connection or sends a corrupt object part way
// leaves the clone without the branch, and the next pull finishes it.
TEST(pull_in_batches_survives_a_failing_hub) {
  fs::path dir = temp_dir("pullbatches");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);

    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    std::string big;
    for (int i = 0; i < 2600; ++i)
      big += "def f" + std::to_string(i) + "(x):\n    return x + " + std::to_string(i) + "\n\n\n";
    write_file(dir / "src" / "big.py", big);
    import_path(*a, dir / "src");
    commit(*a, "big");
    mark_verified(*a);
    push(*a, hub);

    struct Failing : HubTransport {
      HubTransport& inner;
      int fail_at;   // the get_objects call that fails
      bool corrupt;  // sends a changed object instead of dropping the connection
      int calls = 0;
      Failing(HubTransport& h, int at, bool c) : inner(h), fail_at(at), corrupt(c) {}
      nlohmann::json call(const std::string& op, const nlohmann::json& req) override {
        nlohmann::json res = inner.call(op, req);
        if (op == "get_objects" && ++calls == fail_at) {
          if (!corrupt) throw std::runtime_error("connection dropped");
          res["objects"][0]["b"] = base64_encode("changed");
        }
        return res;
      }
    };
    auto b = Repo::init(dir / "b", "demo");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    // What a failed pull stored stays (the next one fetches only the rest), so
    // each fails at its second batch: one stored, one on the way.
    for (auto [at, corrupt] : {std::pair{2, false}, std::pair{2, true}}) {
      Failing failing(hub, at, corrupt);
      std::string error;
      try {
        pull(*b, failing);
      } catch (std::exception& e) {
        error = e.what();
      }
      CHECK(error == (corrupt ? "hub sent a corrupt object" : "connection dropped"));
      CHECK(failing.calls >= at);
      CHECK(b->store().ref("branch/main").value_or("").empty());
    }
    auto pl = pull(*b, hub);
    CHECK(pl["fetched"].get<int>() > 0);
    CHECK(b->work_ns_hash() == a->work_ns_hash());
    CHECK(render_def(b->store(), resolve_name(*b, "f2599").hash) == "def f2599(x):\n    return x + 2599\n");
    // Nobody in b wrote what the clone brought: its first edit is still its own.
    {
      Stmt owners(b->store().db(), "SELECT count(*) FROM wowner");
      CHECK(owners.step() && owners.integer(0) == 0);
    }
    Namespace ns = b->work_ns();
    auto edit = replace_def(*b, ns, resolve_name(*b, "f7").qname, "def f7(x):\n    return x * 7\n", "");
    CHECK(edit.ok);
    commit_edits(*b, ns, {&edit});
    commit(*b, "times seven");
    CHECK(render_def(b->store(), resolve_name(*b, "f7").hash) == "def f7(x):\n    return x * 7\n");
    set_lock_transport_override(nullptr);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// A store made by an older splitter holds other blocks for the same text. Importing
// that text again keeps them: nothing reads as changed. --resplit takes the new
// split, and so does any change to the text.
TEST(import_keeps_the_stored_split_of_unchanged_text) {
  fs::path dir = temp_dir("resplit");
  {
    std::string text = "def f(x):\n    return x + 1\n\n\ndef g(x):\n    return x * 2\n";
    write_file(dir / "src" / "m.py", text);
    auto repo = Repo::init(dir / "p", "t");
    import_path(*repo, dir / "src");
    CHECK(flatten_file(repo->store(), repo->work_ns(), "m.py").size() == 2);
    // As an older splitter might have stored it: the whole file as one block of text.
    Namespace ns = repo->work_ns(), previous = ns;
    Hash whole = put_file(repo->store(), FileTrail{"python", {Part{Part::Text, text, {}}}});
    ns.files["m.py"] = FileEntry{"file", whole};
    fix_lineage(repo->store(), ns, &previous);
    repo->set_work_ns(ns, "import", "an older split");
    commit(*repo, "older split");
    CHECK(flatten_file(repo->store(), repo->work_ns(), "m.py").empty());

    auto again = import_path(*repo, dir / "src");
    CHECK(again.changed_files.empty() && again.changed_defs.empty());
    CHECK(repo->work_ns().files.at("m.py").hash == whole);
    CHECK(repo->work_ns_hash() == load_commit(repo->store(), *repo->store().ref("branch/main")).ns);

    auto resplit = import_path(*repo, dir / "src", "", true);
    CHECK(resplit.changed_files == std::vector<std::string>{"m.py"});
    CHECK(flatten_file(repo->store(), repo->work_ns(), "m.py").size() == 2);
    CHECK(render_entry(repo->store(), repo->work_ns().files.at("m.py")) == text);

    // Back to the older split; then changed text is split anew.
    ns = repo->work_ns();
    previous = ns;
    ns.files["m.py"] = FileEntry{"file", whole};
    fix_lineage(repo->store(), ns, &previous);
    repo->set_work_ns(ns, "import", "an older split");
    write_file(dir / "src" / "m.py", text + "\n\ndef h(x):\n    return x\n");
    auto changed = import_path(*repo, dir / "src");
    CHECK(changed.changed_files == std::vector<std::string>{"m.py"});
    CHECK(flatten_file(repo->store(), repo->work_ns(), "m.py").size() == 3);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST(diff_shows_module_code_and_removed_text) {
  fs::path dir = temp_dir("diffmod");
  {
    fs::path src = dir / "src";
    fs::copy(fs::path(HS_FIXTURES) / "sample_project", src, fs::copy_options::recursive);
    auto repo = Repo::init(dir / "p", "t");
    import_path(*repo, src);
    commit(*repo, "import");
    Hash before = repo->work_ns_hash();
    // Module-level change: a new constant next to the definitions.
    std::string ops = read_file(src / "calc" / "ops.py");
    write_file(src / "calc" / "ops.py", ops.replace(ops.find("\"\"\"Arithmetic helpers.\"\"\"\n"), 26,
                                                     "\"\"\"Arithmetic helpers.\"\"\"\n\nLIMIT = 100\n"));
    import_path(*repo, src);
    // Removed definition.
    Namespace ns = repo->work_ns();
    auto o = delete_def(*repo, ns, "calc/ops.py:mul");
    CHECK(o.ok);
    commit_edits(*repo, ns, {&o});
    Store& s = repo->store();
    auto d = diff_namespaces(s, load_namespace(s, before), repo->work_ns());
    auto j = diff_to_json(s, d, true);
    bool removed_text = false, module_diff = false;
    for (auto& c : j["definitions"])
      if (c["change"] == "removed" && c.value("removed_text", "").find("total = add(total, a)") != std::string::npos)
        removed_text = true;
    for (auto& m : j["module_code"])
      if (m["file"] == "calc/ops.py" && m.value("diff", "").find("+LIMIT = 100") != std::string::npos) module_diff = true;
    if (!module_diff || !removed_text) std::cerr << j.dump(2) << "\n";
    CHECK(removed_text);
    CHECK(module_diff);
    // A cap lists the rest without text.
    auto capped = diff_to_json(s, d, true, 1);
    CHECK(capped.contains("truncated"));
  }
  fs::remove_all(dir);
}

TEST(review_flags_and_sync) {
  fs::path dir = temp_dir("review");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);

    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    commit(*a, "import");
    Hash c1 = *a->head_commit();
    CHECK(review_status(a->store(), c1).level == "unreviewed");

    // An AI review sets the flag to "ai"; a person's review to "human".
    add_review(*a, "head", "approved", "", "ai");
    CHECK(review_status(a->store(), c1).level == "ai");
    CHECK(!review_status(a->store(), c1).human_reviewed);
    bool refused = false;
    try {
      add_review(*a, "head", "changes_requested", "", "human");  // needs a summary
    } catch (std::exception&) {
      refused = true;
    }
    CHECK(refused);
    add_review(*a, "head", "approve", "", "human", nlohmann::json::array(), "Richard");
    auto st = review_status(a->store(), c1);
    CHECK(st.level == "human" && st.human_approved && st.label() == "human approved");

    // Push carries the reviews; the hub has the same flag.
    mark_verified(*a);
    auto pr = push(*a, hub);
    CHECK(pr["reviews_sent"] == 2);
    CHECK(pr["commits"] == 1 && pr["human_reviewed"] == 1);
    Repo* h = backend->project("demo", false)->native_repo();
    CHECK(review_status(h->store(), c1).level == "human");
    CHECK(push_log(h->store(), 10).size() == 1);

    // A review made on the hub (its pages) reaches a clone on pull.
    add_review(*h, c1, "comment", "looks fine to me too", "human", nlohmann::json::array(), "Sam");
    auto b = Repo::init(dir / "b", "demo");
    b->set_agent("agent-b");
    auto pl = pull(*b, hub, "origin", "main");
    CHECK(pl["reviews_fetched"] == 3);
    CHECK(reviews_of(b->store(), c1).size() == 3);
    CHECK(review_status(b->store(), c1).human_approved);
    auto again = pull(*b, hub, "origin", "main");
    CHECK(again["reviews_fetched"] == 0);  // incremental

    // show_commit has the diff, the flag and the reviews.
    auto show = show_commit(*b, c1, 0);
    CHECK(show["review"]["level"] == "human");
    CHECK(show["reviews"].size() == 3);
    CHECK(!show["diff"]["definitions"].empty());
    set_lock_transport_override(nullptr);
  }
  fs::remove_all(dir);
}

static bool throws(const std::function<void()>& f) {
  try {
    f();
  } catch (std::exception&) {
    return true;
  }
  return false;
}

static bool has_lock(const nlohmann::json& locks, const std::string& target, const std::string& holder,
                     const std::string& work) {
  for (auto& l : locks)
    if (l["target"] == target && l["holder"] == holder && l["work"] == work) return true;
  return false;
}

// Two agents through a hub: a change request on a locked function is made by
// the holder before it commits, with the requester's test; a lock request is
// granted when the holder lets go.
TEST(work_requests_over_hub) {
  fs::path dir = temp_dir("work_hub");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);

    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    commit(*a, "import");
    mark_verified(*a);
    push(*a, hub);
    auto b = Repo::init(dir / "b", "demo");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    pull(*b, hub);

    WorkItem fa;
    fa.id = "FEAT-12";
    fa.title = "simpler arithmetic";
    start_work(*a, fa);
    WorkItem fb;
    fb.id = "BUG-7";
    fb.kind = "bug";
    fb.title = "mul with negative numbers";
    start_work(*b, fb);
    CHECK(coordination(*b)->work("BUG-7")->priority == 2);  // bugs go first by default

    // A locks mul for FEAT-12; everyone can see what the lock is for.
    IndexRow mul = resolve_name(*a, "mul");
    acquire_lock(*a, mul.lineage, mul.qname);
    CHECK(has_lock(svc.handle("demo", "locks", {})["locks"], mul.lineage, "agent-a", "FEAT-12"));
    CHECK(throws([&] { acquire_lock(*b, mul.lineage, mul.qname); }));

    // B doesn't wait: it asks A for the change, with a test that must pass.
    std::string test_code = "def test_mul_negative():\n    assert mul(-2, 3) == -6\n";
    Request rq = make_request(*b, "mul", "change", "make mul work for a negative multiplicand", "tests/test_ops.py",
                              test_code);
    CHECK(rq.holder == "agent-a" && rq.holder_work == "FEAT-12" && rq.priority == 2 && rq.status == "open");
    auto ea = inbox(*a, true);
    CHECK(ea.size() == 1 && ea[0].kind == "request_new");
    CHECK(inbox(*a, true).empty());  // the cursor moved

    // A changes mul; committing it with B's request still open is refused.
    Namespace ns = a->work_ns();
    auto e = replace_def(*a, ns, mul.qname, "def mul(a, b):\n    return a * b\n", "", "simpler");
    CHECK(e.ok);
    commit_edits(*a, ns, {&e});
    CHECK(throws([&] { commit_work(*a, "simpler mul"); }));

    // A accepts: B's test becomes one of mul's tests, so verify runs it.
    accept_request(*a, rq.id);
    CHECK(tests_info(*a, mul.qname).dump().find("test_mul_negative") != std::string::npos);
    auto eb = inbox(*b, true);
    CHECK(!eb.empty() && eb.back().kind == "request_accepted");
    auto wc = commit_work(*a, "simpler mul; works for negatives too", {rq.id});
    CHECK(wc.resolved.size() == 1 && wc.landed == 0);
    CHECK(coordination(*a)->request(rq.id)->status == "resolved");  // made, not shared yet

    // The push brings the commit to the hub: done, and B is told.
    mark_verified(*a);
    push(*a, hub);
    CHECK(coordination(*a)->request(rq.id)->status == "done");
    auto eb2 = inbox(*b, true);
    CHECK(!eb2.empty() && eb2.back().kind == "request_done");
    CHECK(describe_event(eb2.back()).find("pull") != std::string::npos);
    pull(*b, hub);
    CHECK(render_def(b->store(), resolve_name(*b, "mul").hash) == "def mul(a, b):\n    return a * b\n");

    // Lock queue: B waits for add; when A lets go, the lock is B's.
    IndexRow add = resolve_name(*a, "add");
    acquire_lock(*a, add.lineage, add.qname);
    Request q = make_request(*b, "add", "lock", "");
    CHECK(q.kind == "lock" && q.holder == "agent-a");
    release_lock(*a, add.lineage);
    CHECK(has_lock(svc.handle("demo", "locks", {})["locks"], add.lineage, "agent-b", "BUG-7"));
    CHECK(coordination(*b)->request(q.id)->status == "granted");
    auto eb3 = inbox(*b, true);
    CHECK(!eb3.empty() && eb3.back().kind == "lock_granted");
    pull(*b, hub);  // brings the lock handed to B into its own store
    auto lb = lock_on(*b, add.lineage);
    CHECK(lb && lb->holder == "agent-b");
    set_lock_transport_override(nullptr);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// Several agents on one project without a hub: committing is sharing, an
// expired lease hands the lock on, and a declined request queues for the lock.
TEST(work_requests_local) {
  fs::path dir = temp_dir("work_local");
  {
    auto r = Repo::init(dir / "p", "demo");
    r->set_agent("agent-a");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    WorkItem wa;
    wa.id = "FEAT-1";
    wa.title = "faster mul";
    start_work(*r, wa);
    IndexRow mul = resolve_name(*r, "mul");
    acquire_lock(*r, mul.lineage, mul.qname);

    r->set_agent("agent-b");
    CHECK(current_work_id(*r) == "adhoc-agent-b");  // no item yet: an ad-hoc one
    // A checkout that finds it locked, with a need, logs the need to the holder.
    CHECK(throws([&] { make_request(*r, "mul", "change", "keep floats"); }));  // too thin for another agent to act on
    Request rq;
    try {
      acquire_lock(*r, mul.lineage, mul.qname);
    } catch (LockedError& e) {
      CHECK(e.held.holder == "agent-a" && e.held.work == "FEAT-1" && e.name == mul.qname);
      Need n;
      n.text = "mul must keep accepting float arguments: mul(1.5, 2) returns 3.0 and mul(2, 0.5) returns 1.0";
      rq = request_from_blocked_checkout(*r, e, n);
    }
    CHECK(rq.id > 0 && rq.holder == "agent-a" && rq.holder_work == "FEAT-1");
    CHECK(rq.requester_work == "adhoc-agent-b");
    CHECK(rq.context.value("version", "") == mul.hash);  // the version the requester saw
    CHECK(request_details(rq).find("mul(1.5, 2) returns 3.0") != std::string::npos);

    r->set_agent("agent-a");
    Namespace ns = r->work_ns();
    auto e = replace_def(*r, ns, mul.qname, "def mul(a, b):\n    return a * b\n", "", "faster");
    commit_edits(*r, ns, {&e});
    CHECK(throws([&] { commit_work(*r, "faster mul"); }));
    CHECK(throws([&] { commit_work(*r, "faster mul", {rq.id + 99}); }));
    try {
      commit_work(*r, "faster mul");
    } catch (std::exception& e) {  // the refusal carries the requester's whole brief
      CHECK(std::string(e.what()).find("mul(2, 0.5) returns 1.0") != std::string::npos);
    }
    auto wc = commit_work(*r, "faster mul, floats still work", {rq.id});
    CHECK(wc.landed == 0);  // not done at commit: only once verify passes with its tests
    CHECK(coordination(*r)->request(rq.id)->status == "resolved");
    CHECK(!lock_on(*r, mul.lineage));
    // The change is finished in a later commit; that is the one the tests pass at.
    Namespace ns2 = r->work_ns();
    auto e2 = replace_def(*r, ns2, mul.qname, "def mul(a, b):\n    # floats too\n    return a * b\n", "", "note");
    commit_edits(*r, ns2, {&e2});
    auto wc2 = commit_work(*r, "mul: note floats");
    CHECK(land_verified(*r) == 1);  // what a passing hs verify does (no hub)
    auto done = coordination(*r)->request(rq.id);
    CHECK(done->status == "done");
    CHECK(done->commit == wc2.result.commit && done->commit != wc.result.commit);

    r->set_agent("agent-b");
    auto ev = inbox(*r, true);
    CHECK(!ev.empty() && ev.back().kind == "request_done");

    // A lease that runs out hands the lock to whoever queued for it.
    r->set_agent("agent-a");
    IndexRow add = resolve_name(*r, "add");
    acquire_lock(*r, add.lineage, add.qname);
    r->set_agent("agent-b");
    make_request(*r, "add", "lock", "");
    r->store().exec("UPDATE lock SET expires = 1");
    bool handed = false;
    for (auto& l : coordination(*r)->locks()) handed |= l.target == add.lineage && l.holder == "agent-b";
    CHECK(handed);

    // B holds add now. A asks for a change, B declines: A is queued for the
    // lock instead, and gets it when B lets go.
    r->set_agent("agent-a");
    Request r2 = make_request(*r, "add", "change", "rename the arguments of add to left and right, keeping their order");
    r->set_agent("agent-b");
    CHECK(throws([&] { decline_request(*r, r2.id, ""); }));  // a reason is required
    decline_request(*r, r2.id, "out of scope for my change");
    release_lock(*r, add.lineage);
    auto l = lock_on(*r, add.lineage);
    CHECK(l && l->holder == "agent-a");
    r->set_agent("agent-a");
    auto ea = inbox(*r, true);
    CHECK(ea.size() >= 2 && ea[ea.size() - 2].kind == "request_declined" && ea.back().kind == "lock_granted");
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// The hub working the way it would on any non-SQLite backend: a cached
// workspace built only from the backend interfaces serves the MCP tools and
// publishing, and writes its changes back.
TEST(hub_cached_workspace) {
  fs::path dir = temp_dir("hub_cache");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubOptions opt;
    opt.force_cache = true;
    opt.cache_dir = to_generic(dir / "cache");
    HubService svc(*backend, opt);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);

    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    commit(*a, "import");
    mark_verified(*a);
    push(*a, hub);

    Workspace* ws = svc.workspace("demo");
    CHECK(ws && ws->cached());
    Repo* native = backend->project("demo", false)->native_repo();
    CHECK(ws->repo().root() != native->root());
    CHECK(ws->repo().work_ns_hash() == a->work_ns_hash());
    CHECK(resolve_name(ws->repo(), "mul").qname == "calc/ops.py:mul");

    // An agent using the hub's MCP endpoint edits and commits in the cache...
    ws->repo().set_agent("web-agent");
    McpServer mcp(ws->repo());
    auto call = [&](const std::string& tool, const nlohmann::json& args) {
      return mcp.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                         {"params", {{"name", tool}, {"arguments", args}}}});
    };
    auto r1 = call("hs_add_def", {{"file", "calc/ops.py"}, {"code", "def neg(a):\n    return -a\n"}, {"reason", "negation"}});
    CHECK(r1["result"]["isError"] == false);
    auto r2 = call("hs_commit", {{"message", "add neg"}});
    CHECK(r2["result"]["isError"] == false);
    ws->save("web-agent");
    ws->repo().set_agent("hub");
    // ...and the backend has it, so a client pulls it.
    CHECK(backend->project("demo", false)->branches()["main"] == *ws->repo().head_commit());
    auto pl = pull(*a, hub);
    CHECK(starts_with(pl["result"].get<std::string>(), "fast-forward"));
    CHECK(resolve_name(*a, "neg").qname == "calc/ops.py:neg");

    // Publishing runs as a job on the cached workspace; its config comes from the backend.
    fs::path git_out = dir / "git-out";
    write_file(native->hs_dir() / "config.toml", read_file(native->hs_dir() / "config.toml") +
                                                     "\n[publish]\ngit_dir = \"" + to_generic(git_out) + "\"\n");
    backend->enqueue({0, "demo", "publish", "main"});
    CHECK(svc.run_jobs() == 1);
    CHECK(fs::exists(git_out / "calc" / "ops.py") &&
          read_file(git_out / "calc" / "ops.py").find("def neg(a):") != std::string::npos);
    set_lock_transport_override(nullptr);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// People sign in and make an orchestrator key; the orchestrator issues worker
// keys; on a project with keys, changes need one, a worker acts as its work
// item inside its scope, and a fresh agent with a new key carries on.
TEST(access_keys) {
  fs::path dir = temp_dir("access");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    Access& acc = svc.access();

    // An agent imports before the project has keys.
    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    commit(*a, "import");
    mark_verified(*a);
    push(*a, hub);

    // A person signs in (accounts come from the hub machine) and makes an orchestrator key.
    CHECK(!acc.has_users());
    CHECK(throws([&] { acc.add_user("rich", "short"); }));
    acc.add_user("rich", "correct horse battery");
    CHECK(throws([&] { acc.sign_in("rich", "wrong password!"); }));
    CHECK(throws([&] { acc.sign_in("nobody", "correct horse battery"); }));
    std::string session = acc.sign_in("rich", "correct horse battery");
    CHECK(acc.session_user(session).value_or("") == "rich");
    CHECK(!acc.session_user("forged").has_value());
    CHECK(throws([&] { acc.issue_orchestrator("demo", "", 30, ""); }));
    auto orch = acc.issue_orchestrator("demo", "rich", 30, "ork-1");
    CHECK(starts_with(orch.text, "hsk_") && acc.required("demo"));
    CHECK(backend->keys("demo")[0].dump().find(orch.text.substr(orch.text.rfind('_') + 1)) == std::string::npos);  // only a hash is kept
    acc.sign_out(session);
    CHECK(!acc.session_user(session).has_value());

    // Without a key, reading works but changing doesn't.
    IndexRow mul = resolve_name(*a, "mul");
    CHECK(throws([&] { acquire_lock(*a, mul.lineage, mul.qname); }));
    CHECK(svc.handle("demo", "refs", {})["branches"].contains("main"));
    CHECK(throws([&] { svc.handle("demo", "issue_key", {{"work", "FEAT-1"}, {"title", "x"}}, "hsk_bogus_123"); }));

    // The orchestrator issues a worker key for FEAT-1, limited to calc/ops.py.
    json issued = svc.handle("demo", "issue_key",
                             {{"work", "FEAT-1"}, {"title", "faster arithmetic"}, {"scope", "calc/ops.py"}, {"hours", 8}},
                             orch.text);
    std::string wkey = issued["text"];
    CHECK(svc.handle("demo", "whoami", {}, wkey)["work"] == "FEAT-1");
    CHECK(throws([&] { svc.handle("demo", "issue_key", {{"work", "FEAT-2"}, {"title", "y"}}, wkey); }));  // workers can't

    // A worker presenting the key acts as FEAT-1, whatever its own name.
    set_access_key(wkey);
    auto w1 = Repo::init(dir / "w1", "demo");
    w1->set_agent("claude-7f3a");
    set_remote(*w1, "origin", "http://unused/demo");
    pull(*w1, hub);
    apply_access_key(*w1);
    CHECK(w1->agent() == "FEAT-1" && current_work_id(*w1) == "FEAT-1");
    acquire_lock(*w1, mul.lineage, mul.qname);
    CHECK(has_lock(svc.handle("demo", "locks", {})["locks"], mul.lineage, "FEAT-1", "FEAT-1"));
    IndexRow tst = resolve_name(*w1, "tests/test_ops.py:test_mul");
    CHECK(throws([&] { acquire_lock(*w1, tst.lineage, tst.qname); }));  // outside the key's scope
    // A forged identity in the request is replaced by the key's.
    svc.handle("demo", "unlock", {{"target", mul.lineage}, {"agent", "someone-else"}, {"force", true}}, wkey);
    CHECK(svc.handle("demo", "locks", {})["locks"].empty());
    acquire_lock(*w1, mul.lineage, mul.qname);

    // The agent is replaced (fresh context, new clone). The orchestrator gives
    // the new one a key for the same work item: it carries on with the lock.
    json issued2 = svc.handle("demo", "issue_key", {{"work", "FEAT-1"}, {"scope", "calc/**"}}, orch.text);
    set_access_key(issued2["text"]);
    auto w2 = Repo::init(dir / "w2", "demo");
    set_remote(*w2, "origin", "http://unused/demo");
    pull(*w2, hub);
    apply_access_key(*w2);
    CHECK(w2->agent() == "FEAT-1");
    CHECK(!blocking_lock(*w2, mul.lineage));  // FEAT-1's lock is its own
    Namespace ns = w2->work_ns();
    auto e = replace_def(*w2, ns, mul.qname, "def mul(a, b):\n    return a * b\n", "", "simpler");
    CHECK(e.ok);
    commit_edits(*w2, ns, {&e});
    commit_work(*w2, "simpler mul");
    mark_verified(*w2);
    push(*w2, hub);
    CHECK(svc.handle("demo", "locks", {})["locks"].empty());

    // An expired key stops working; revoking the orchestrator key stops its workers.
    json k = backend->key(issued["key"]["id"].get<std::string>());
    k["expires"] = 1;
    backend->put_key(k);
    CHECK(throws([&] { svc.handle("demo", "whoami", {}, wkey); }));
    CHECK(svc.handle("demo", "whoami", {}, issued2["text"].get<std::string>())["role"] == "worker");
    acc.revoke("demo", orch.key.id, "rich", nullptr);
    CHECK(throws([&] { svc.handle("demo", "whoami", {}, issued2["text"].get<std::string>()); }));
    CHECK(Access::in_scope("calc/**,docs/*", "calc/sub/x.py:f") && !Access::in_scope("calc/*.py", "tests/t.py:f"));
    set_access_key("");
    set_lock_transport_override(nullptr);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// Git-ignore rules live in the namespace: committed and synced like code,
// rendered locally, and left out (or removed) when publishing to git.
TEST(git_ignore_rules) {
  fs::path dir = temp_dir("gitignore");
  {
    auto r = Repo::init(dir / "p", "demo");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    write_file(r->hs_dir() / "config.toml", read_file(r->hs_dir() / "config.toml") + "\n[publish]\ngit_dir = \"git-out\"\n");
    auto r2 = Repo::open(r->root());
    auto pub = publish(*r2);
    fs::path out = r2->root() / "git-out";
    CHECK(fs::exists(out / "tests" / "test_ops.py"));
    Hash ns_before = r2->work_ns_hash();

    CHECK(throws([&] { git_ignore_add(*r2, "tests/", ""); }));  // a reason is required
    json added = git_ignore_add(*r2, "tests/", "test scaffolding stays internal");
    CHECK(added["pattern"] == "tests" && !added["files"].empty());
    CHECK(git_ignore_matches("*.env", "config/prod.env") && git_ignore_matches("config", "config/a/b.txt") &&
          !git_ignore_matches("calc/x.py", "calc/x.pyc") && !git_ignore_matches("test", "tests/a.py"));
    CHECK(r2->work_ns_hash() != ns_before);
    auto c = commit(*r2, "keep tests out of git");
    CHECK(load_commit(r2->store(), c.commit).changes.back() == "git-ignore rules changed");
    CHECK(load_namespace(r2->store(), r2->work_ns_hash()).git_ignore.at("tests") == "test scaffolding stays internal");

    auto pub2 = publish(*r2);
    CHECK(pub2["changed"].get<bool>() && pub2["git_ignored"].get<int>() >= 1);
    CHECK(!fs::exists(out / "tests" / "test_ops.py"));  // removed from the git branch
    CHECK(fs::exists(out / "calc" / "ops.py"));
    render_to(*r2, dir / "local");                       // a local render still has everything
    CHECK(fs::exists(dir / "local" / "tests" / "test_ops.py"));

    git_ignore_remove(*r2, "tests/");
    CHECK(git_ignore_list(*r2).empty());
    CHECK(r2->work_ns_hash() == ns_before);              // no rules: the same namespace hash as before

    // A publish of the same commit again records nothing.
    auto pub3 = publish(*r2);
    auto again = publish(*r2);
    CHECK(!again.contains("git_commit"));
    // Git holding identical files under a commit that does not name the hashstash commit (a history adopted
    // from git, as with the Godot fork): the publish is still recorded and named.
    run_command(out, "git -c user.name=x -c user.email=x@y commit -q --allow-empty -m adopted-history");
    auto pub4 = publish(*r2);
    CHECK(!pub4["changed"].get<bool>() && pub4.contains("git_commit"));
    RunResult tip = run_command(out, "git log -1 --format=%s");
    CHECK(tip.output.find("hashstash publish #" + short_hash(*r2->head_commit())) == 0);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// A Godot 4 project: GDScript functions, inner classes, properties and enums;
// scene nodes, resources and signal connections; project settings sections.
// Everything round-trips byte for byte, the editor cache is skipped, and
// references show in the graph.
TEST(godot_project) {
  fs::path dir = temp_dir("godot");
  {
    fs::path src = fs::path(HS_FIXTURES) / "godot_project";
    auto r = Repo::init(dir / "p", "game");
    auto res = import_path(*r, src);
    CHECK(res.skipped == 1);  // .godot/
    auto kind_of = [&](const std::string& q) {
      auto row = row_by_qname(*r, q);
      return row ? row->kind : std::string("(missing)");
    };
    CHECK(kind_of("player.gd:_physics_process") == "function");
    CHECK(kind_of("player.gd:take_damage") == "function");
    CHECK(kind_of("player.gd:_init") == "function");
    CHECK(kind_of("player.gd:make") == "function");
    CHECK(kind_of("player.gd:health") == "property");
    CHECK(kind_of("player.gd:State") == "enum");
    CHECK(kind_of("player.gd:Inventory") == "class");
    CHECK(kind_of("player.gd:Inventory.add") == "method");
    CHECK(kind_of("player.gd:SPEED") == "(missing)");  // constants stay module code
    CHECK(kind_of("scenes/player.tscn:Player") == "node");
    CHECK(kind_of("scenes/player.tscn:Hurtbox/Shape") == "node");
    CHECK(kind_of("scenes/player.tscn:Label") == "node");
    CHECK(kind_of("scenes/player.tscn:ext_1_k3j2h") == "ext_resource");
    CHECK(kind_of("scenes/player.tscn:RectangleShape2D_x7c2v") == "sub_resource");
    CHECK(kind_of("scenes/player.tscn:Hurtbox/body_entered-take_damage") == "connection");
    CHECK(kind_of("resources/stats.tres:resource") == "resource");
    CHECK(kind_of("project.godot:input") == "section");
    CHECK(list_defs(*r, "scenes/player.tscn").size() == 12);  // "[one]" inside the Label's text is not a section

    // Annotations and comments above a function belong to it; the file's @tool does not.
    std::string td = render_def(r->store(), resolve_name(*r, "player.gd:take_damage").hash);
    CHECK(starts_with(td, "@rpc(\"any_peer\")\nfunc take_damage"));
    std::string pp = render_def(r->store(), resolve_name(*r, "player.gd:_physics_process").hash);
    CHECK(starts_with(pp, "# Moves the player"));
    Namespace ns0 = r->work_ns();
    std::string glue = render_entry(r->store(), ns0.files.at("player.gd"));
    CHECK(starts_with(glue, "@tool\nclass_name Player"));

    // Byte-for-byte round trip of every file.
    render_to(*r, dir / "out");
    for (auto& rel : {"player.gd", "project.godot", "scenes/player.tscn", "resources/stats.tres",
                      "resources/stats.gd", "test/test_player.gd", "icon.svg", "icon.svg.import", "player.gd.uid"})
      CHECK(read_file(dir / "out" / rel) == read_file(src / rel));
    CHECK(!fs::exists(dir / "out" / ".godot"));

    // The graph: scene -> script and resources, connection -> the script's handler.
    json callees_root = callees(*r, "scenes/player.tscn:Player");
    bool uses_script = false;
    for (auto& c : callees_root) uses_script |= c.value("callee", "") == "scenes/player.tscn:ext_1_k3j2h";
    CHECK(uses_script);
    json handler = callees(*r, "scenes/player.tscn:Hurtbox/body_entered-take_damage");
    CHECK(!handler.empty() && handler[0].value("callee", "") == "player.gd:take_damage");

    // Editing one node changes that node only.
    commit(*r, "import");
    Namespace ns = r->work_ns();
    auto e = replace_def(*r, ns, "scenes/player.tscn:Sprite2D",
                         "[node name=\"Sprite2D\" type=\"Sprite2D\" parent=\".\"]\ntexture = ExtResource(\"2_m8f4d\")\nhframes = 4\n",
                         "", "four frames");
    CHECK(e.ok);
    auto e2 = replace_def(*r, ns, "player.gd:make", "static func make() -> Player:\n\tvar p := Player.new()\n\treturn p\n", "",
                          "named local");
    CHECK(e2.ok);
    commit_edits(*r, ns, {&e, &e2});
    auto d = diff_namespaces(r->store(), load_namespace(r->store(), r->head_ns_hash()), r->work_ns());
    CHECK(d.defs.size() == 2);
    std::set<std::string> changed;
    for (auto& x : d.defs) changed.insert(x.new_name);
    CHECK(changed.count("scenes/player.tscn:Sprite2D") && changed.count("player.gd:make"));
    render_to(*r, dir / "out2");
    std::string scene = read_file(dir / "out2" / "scenes" / "player.tscn");
    CHECK(scene.find("hframes = 4") != std::string::npos && scene.find("[node name=\"Label\"") != std::string::npos);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// Stores record their format: older ones are upgraded on open, newer ones refused.
TEST(store_format_versions) {
  fs::path dir = temp_dir("storever");
  std::string db = to_generic(dir / "s.db");
  {
    Store s(db);  // a new store is in the current format
    CHECK(s.format() == kStoreVersion);
    s.exec("UPDATE meta SET value = '4' WHERE key = 'schema_version'");
  }
  // An older store is never converted by being opened: it is refused, with the command that converts it.
  bool refused = false;
  try {
    Store s(db);
  } catch (const OldStoreFormat& e) {
    refused = e.version == 4 && std::string(e.what()).find("hs migrate") != std::string::npos;
  }
  CHECK(refused);
  CHECK(stored_format(dir / "s.db") == 4);
  CHECK(migrate_plain_store(dir / "s.db")["migrated"] == true);
  {
    Store s(db);
    CHECK(s.format() == kStoreVersion);
    s.exec("UPDATE meta SET value = '99' WHERE key = 'schema_version'");
  }
  CHECK(throws([&] { Store s(db); }));  // written by a newer hashstash
  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST(roundtrip_corpus) {
  const char* dir = std::getenv("HS_ROUNDTRIP_DIR");
  if (!dir) return;
  fs::path tmp = temp_dir("corpus");
  int files = 0, bad = 0;
  {
    Store s(to_generic(tmp / "store.db"));
    s.exec("BEGIN");
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied);
         it != fs::recursive_directory_iterator(); ++it) {
      if (!it->is_regular_file()) continue;
      std::string p = to_generic(it->path());
      if (!language_for_path(p)) continue;
      std::string bytes = read_file(it->path());
      ++files;
      if (!roundtrip_file(s, p, bytes)) {
        ++bad;
        if (bad < 10) std::cerr << "  round-trip mismatch: " << p << "\n";
      }
    }
    s.exec("COMMIT");
  }
  std::cerr << "  corpus: " << files << " files, " << bad << " mismatches\n";
  CHECK(bad == 0);
  fs::remove_all(tmp);
}

// ---- the working state as rows (docs/WORKING-STATE.md) ----------------------
#include "ops/index.h"
#include "ops/layout.h"
static void store_test_code(Repo& repo, const std::string& file, const std::string& code);

TEST(order_keys) {
  // Between any two keys there is another; none ends in 'a', so there is room before any key.
  auto sound = [](const std::string& k) { return !k.empty() && k.back() != 'a' && k.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos; };
  CHECK(sound(okey_between("", "")));
  std::vector<std::string> keys = okey_spread("", "", 500);
  CHECK(keys.size() == 500);
  for (size_t i = 0; i < keys.size(); ++i) CHECK(sound(keys[i]) && (i == 0 || keys[i - 1] < keys[i]) && keys[i].size() <= 4);
  // Random insertions, always between neighbours (or at an end), stay strictly ordered.
  unsigned seed = 12345;
  auto next = [&] { return seed = seed * 1103515245u + 12345u, (seed >> 8) & 0xffffff; };
  for (int round = 0; round < 4000; ++round) {
    size_t at = next() % (keys.size() + 1);
    if (round % 3 == 0) at = round % 2 ? 0 : keys.size();  // keep hitting both ends too
    std::string lo = at ? keys[at - 1] : "", hi = at < keys.size() ? keys[at] : "";
    std::string k = okey_between(lo, hi);
    CHECK(sound(k) && (lo.empty() || lo < k) && (hi.empty() || k < hi));
    keys.insert(keys.begin() + at, k);
  }
  // The same spot again and again: keys grow, slowly.
  std::string lo = "m", hi = "n";
  for (int i = 0; i < 200; ++i) {
    std::string k = okey_between(lo, hi);
    CHECK(lo < k && k < hi && sound(k));
    hi = k;
  }
  auto run = okey_spread("mb", "mc", 50);
  for (size_t i = 0; i < run.size(); ++i) CHECK("mb" < run[i] && run[i] < "mc" && (i == 0 || run[i - 1] < run[i]));
}

static std::string stored_text(Repo& repo, const std::string& file) {
  return render_entry(repo.store(), repo.work_ns().files.at(file));
}

TEST(agents_write_their_own_rows) {
  fs::path dir = temp_dir("rows");
  {
    auto a = Repo::init(dir, "rows");
    store_test_code(*a, "shop.py",
                    "import os\n\n\nclass Cart:\n    def add(self, x):\n        return x\n\n    def total(self):\n        return 0\n\n\n"
                    "def first():\n    return 1\n\n\ndef second():\n    return 2\n");
    commit(*a, "base");
    auto b = Repo::open(dir);
    auto c = Repo::open(dir);
    a->set_agent("a"), b->set_agent("b"), c->set_agent("c");

    // Two methods added to one class from the same state: both are there.
    Namespace na = a->work_ns(), nb = b->work_ns();
    auto ea = add_def(*a, na, "shop.py", "Cart", "", "def clear(self):\n    return None\n", "a adds a method");
    auto eb = add_def(*b, nb, "shop.py", "Cart", "", "def count(self):\n    return 2\n", "b adds a method");
    CHECK(ea.ok && eb.ok);
    commit_edits(*a, na, {&ea});
    commit_edits(*b, nb, {&eb});
    std::string text = stored_text(*c, "shop.py");
    CHECK(text.find("def clear(self):") != std::string::npos && text.find("def count(self):") != std::string::npos);
    CHECK(text.find("def add(self, x):") < text.find("def total(self):") && text.find("def total(self):") < text.find("def first():"));
    CHECK(text.find("def clear(self):") < text.find("def first():") && text.find("def count(self):") < text.find("def first():"));
    CHECK(work_rows_check(*c).empty());
    CHECK(resolve_name(*c, "shop.py:Cart.clear").lineage != resolve_name(*c, "shop.py:Cart.count").lineage);
    // The class's own lines were recounted for the text the two additions gave it.
    CHECK(load_def(c->store(), resolve_name(*c, "shop.py:Cart").hash).lines == 1);

    // Two functions added at the end of the file from the same state, and a third
    // agent changing an existing one meanwhile: all three land.
    na = a->work_ns(), nb = b->work_ns();
    Namespace nc = c->work_ns();
    ea = add_def(*a, na, "shop.py", "", "", "def third():\n    return 3\n", "a appends");
    eb = add_def(*b, nb, "shop.py", "", "", "def fourth():\n    return 4\n", "b appends");
    auto ec = replace_def(*c, nc, "shop.py:first", "def first():\n    return 100\n", "", "c edits");
    CHECK(ea.ok && eb.ok && ec.ok);
    commit_edits(*b, nb, {&eb});
    commit_edits(*c, nc, {&ec});
    commit_edits(*a, na, {&ea});
    text = stored_text(*a, "shop.py");
    CHECK(text.find("def third():") != std::string::npos && text.find("def fourth():") != std::string::npos);
    CHECK(text.find("return 100") != std::string::npos);
    CHECK(text.find("def second():") < text.find("def third():") && text.find("def second():") < text.find("def fourth():"));
    CHECK(work_rows_check(*a).empty());
    CHECK(a->work_ns_hash() == b->work_ns_hash() && b->work_ns_hash() == c->work_ns_hash());
    // Every reader gets the same order, and the index knows all of it.
    CHECK(stored_text(*b, "shop.py") == text && stored_text(*c, "shop.py") == text);
    CHECK(resolve_name(*a, "shop.py:third").qname == "shop.py:third" && resolve_name(*a, "shop.py:fourth").qname == "shop.py:fourth");
    // Each agent's commit takes its own rows.
    auto mine = commit_scope(*c);
    CHECK(mine.taken.size() == 1 && mine.taken[0].name == "shop.py:first");

    // One agent rearranges the file while another edits a function in it: the
    // order is the one's, the text the other's.
    na = a->work_ns(), nb = b->work_ns();
    {
      Namespace before = na;
      std::string now = stored_text(*a, "shop.py");
      size_t cut = now.find("def first():"), end = now.find("def second():");
      std::string moved = now.substr(0, cut) + now.substr(end) + "\n\n" + now.substr(cut, end - cut);
      while (ends_with(moved, "\n\n")) moved.pop_back();
      na.files["shop.py"] = store_file(a->store(), "shop.py", moved);
      fix_lineage(a->store(), na, &before);
    }
    eb = replace_def(*b, nb, "shop.py:second", "def second():\n    return 22\n", "", "b edits while a moves");
    CHECK(eb.ok);
    a->set_work_ns(na, "import", "first() moved to the end");
    commit_edits(*b, nb, {&eb});
    text = stored_text(*c, "shop.py");
    CHECK(text.find("return 22") != std::string::npos);
    CHECK(text.find("def second():") < text.find("def first():"));
    CHECK(work_rows_check(*c).empty());

    // Deleting a definition someone else changed meanwhile is refused; so is
    // changing one that was deleted.
    na = a->work_ns(), nb = b->work_ns();
    ea = delete_def(*a, na, "shop.py:third");
    eb = replace_def(*b, nb, "shop.py:third", "def third():\n    return 33\n", "", "b edits what a deletes");
    CHECK(ea.ok && eb.ok);
    commit_edits(*b, nb, {&eb});
    bool refused = false;
    try {
      commit_edits(*a, na, {&ea});
    } catch (const WriteRefused& e) {
      refused = e.reason == "original_changed" && std::string(e.what()).find("shop.py:third") != std::string::npos;
    }
    CHECK(refused);
    CHECK(stored_text(*c, "shop.py").find("return 33") != std::string::npos);
    na = a->work_ns(), nb = b->work_ns();
    ea = delete_def(*a, na, "shop.py:fourth");
    eb = replace_def(*b, nb, "shop.py:fourth", "def fourth():\n    return 44\n", "", "b edits what a deletes");
    commit_edits(*a, na, {&ea});
    refused = false;
    try {
      commit_edits(*b, nb, {&eb});
    } catch (const WriteRefused& e) {
      refused = e.reason == "original_changed";
    }
    CHECK(refused);
    CHECK(stored_text(*c, "shop.py").find("def fourth") == std::string::npos);

    // A method added to a class that was deleted meanwhile is refused too.
    na = a->work_ns(), nb = b->work_ns();
    ea = delete_def(*a, na, "shop.py:Cart");
    eb = add_def(*b, nb, "shop.py", "Cart", "", "def late(self):\n    return 9\n", "b adds to a class a deletes");
    CHECK(ea.ok && eb.ok);
    commit_edits(*a, na, {&ea});
    CHECK(throws([&] { commit_edits(*b, nb, {&eb}); }));
    CHECK(stored_text(*c, "shop.py").find("class Cart") == std::string::npos);
    CHECK(work_rows_check(*c).empty());

    // Notes on one definition from two agents both stay; test links too.
    store_test_code(*a, "test_shop.py", "def test_first():\n    assert True\n\n\ndef test_second():\n    assert True\n");
    na = a->work_ns(), nb = b->work_ns();
    add_note(*a, na, "shop.py:first", 1, 1, "a's note");
    add_note(*b, nb, "shop.py:first", 2, 2, "b's note");
    a->set_work_ns(na, "note", "a");
    b->set_work_ns(nb, "note", "b");
    Namespace seen = c->work_ns();
    CHECK(attach_of(c->store(), seen, resolve_name(*c, "shop.py:first").lineage).notes.size() == 2);
    link_tests(*a, "shop.py:first", {"test_shop.py:test_first"});
    link_tests(*b, "shop.py:first", {"test_shop.py:test_second"});
    seen = c->work_ns();
    CHECK(seen.tests[resolve_name(*c, "shop.py:first").lineage].size() == 2);

    // A save writes rows, not a copy of the project: no namespace object is stored for it.
    auto namespaces = [&] {
      Stmt st(c->store().db(), "SELECT count(*) FROM object WHERE kind = 'namespace'");
      return st.step() ? st.integer(0) : -1;
    };
    long long before = namespaces();
    nc = c->work_ns();
    ec = replace_def(*c, nc, "shop.py:second", "def second():\n    return 222\n", "", "no project copy for this");
    commit_edits(*c, nc, {&ec});
    CHECK(c->work_ns().files.count("shop.py") && c->work_ns_hash() == a->work_ns_hash());
    CHECK(namespaces() == before);
  }
  fs::remove_all(dir);
}

// The content rows of the working state (id -> what the block is and holds)
// and its placement rows (id -> where it stands).
static std::map<std::string, std::string> rows_content(Repo& r) {
  std::map<std::string, std::string> out;
  Stmt st(r.store().db(), "SELECT id, type, lang, kind, name, text, frag FROM wblock WHERE branch = ?");
  st.bind(1, r.branch());
  while (st.step())
    out[st.text(0)] = st.text(1) + "|" + st.text(2) + "|" + st.text(3) + "|" + st.text(4) + "|" + st.blob(5) + "|" + st.text(6);
  return out;
}
static std::map<std::string, std::string> rows_place(Repo& r) {
  std::map<std::string, std::string> out;
  Stmt st(r.store().db(), "SELECT block, container, okey FROM wplace WHERE branch = ?");
  st.bind(1, r.branch());
  while (st.step()) out[st.text(0)] = st.text(1) + " " + st.text(2);
  return out;
}
static size_t differing(const std::map<std::string, std::string>& x, const std::map<std::string, std::string>& y) {
  size_t n = 0;
  for (auto& [k, v] : x) n += !y.count(k) || y.at(k) != v;
  for (auto& [k, v] : y) n += !x.count(k);
  return n;
}

TEST(text_between_blocks_has_rows_of_its_own) {
  fs::path dir = temp_dir("textrows");
  {
    auto a = Repo::init(dir, "rows");
    store_test_code(*a, "shop.py", "import os\n\n\ndef first():\n    return 1\n\n\ndef second():\n    return 2\n");
    commit(*a, "base");
    auto b = Repo::open(dir);
    auto c = Repo::open(dir);
    a->set_agent("a"), b->set_agent("b"), c->set_agent("c");
    // The text before the first definition and the text between the two are rows, each with a place.
    auto content = rows_content(*a);
    auto place = rows_place(*a);
    size_t texts = 0, import_rows = 0;
    for (auto& [id, v] : content) {
      texts += v[0] == 't';
      import_rows += v == "t||||import os\n\n\n|";
      CHECK(place.count(id) == 1);
    }
    CHECK(content.size() == 4 && texts == 2 && import_rows == 1);

    // Two agents add at the end from the same state. Both land, and nothing
    // that was there is written again: not a definition, not a text, not a place.
    Namespace nb = b->work_ns(), nc = c->work_ns();
    auto eb = add_def(*b, nb, "shop.py", "", "", "def third():\n    return 3\n", "b appends");
    auto ec = add_def(*c, nc, "shop.py", "", "", "def fourth():\n    return 4\n", "c appends");
    CHECK(eb.ok && ec.ok);
    commit_edits(*b, nb, {&eb});
    commit_edits(*c, nc, {&ec});
    auto content2 = rows_content(*a);
    auto place2 = rows_place(*a);
    for (auto& [id, v] : content) CHECK(content2.count(id) && content2.at(id) == v);
    for (auto& [id, v] : place) CHECK(place2.count(id) && place2.at(id) == v);
    CHECK(content2.size() == content.size() + 4);  // two definitions, and the text each brought with it
    std::string text = stored_text(*a, "shop.py");
    CHECK(text.find("def third():") != std::string::npos && text.find("def fourth():") != std::string::npos);
    CHECK(text.find("def second():") < text.find("def third():") && text.find("def second():") < text.find("def fourth():"));
    CHECK(work_rows_check(*a).empty());

    // One text changed by two agents from the same state: the first is stored
    // in that one row, the second is refused.
    auto with_import = [&](Repo& r, Namespace& ns, const std::string& line) {
      Namespace before = ns;
      std::string now = render_entry(r.store(), ns.files.at("shop.py"));
      now.replace(0, std::string("import os\n").size(), "import os\n" + line);
      ns.files["shop.py"] = store_file(r.store(), "shop.py", now);
      fix_lineage(r.store(), ns, &before);
    };
    Namespace na = a->work_ns();
    nb = b->work_ns();
    with_import(*a, na, "import sys\n");
    with_import(*b, nb, "import re\n");
    a->set_work_ns(na, "import", "a adds an import");
    auto content3 = rows_content(*a);
    CHECK(differing(content2, content3) == 1);
    CHECK(differing(place2, rows_place(*a)) == 0);
    bool refused = false;
    try {
      b->set_work_ns(nb, "import", "b adds another");
    } catch (const WriteRefused& e) {
      refused = e.reason == "original_changed";
    }
    CHECK(refused);
    CHECK(stored_text(*c, "shop.py").find("import sys\n") != std::string::npos);
    CHECK(stored_text(*c, "shop.py").find("import re\n") == std::string::npos);

    // Text put in front of a text together with a new definition leaves the
    // old text row as it is: a whole-file import that adds a function before
    // the last one, twice from the same state.
    auto with_function = [&](Repo& r, Namespace& ns, const std::string& code) {
      Namespace before = ns;
      std::string now = render_entry(r.store(), ns.files.at("shop.py"));
      size_t at = now.find("def second():");
      now.insert(at, code + "\n\n");
      ns.files["shop.py"] = store_file(r.store(), "shop.py", now);
      fix_lineage(r.store(), ns, &before);
    };
    na = a->work_ns();
    nb = b->work_ns();
    with_function(*a, na, "def a_made():\n    return 'a'\n");
    with_function(*b, nb, "def b_made():\n    return 'b'\n");
    a->set_work_ns(na, "import", "a adds a function");
    b->set_work_ns(nb, "import", "b adds one at the same place");
    text = stored_text(*c, "shop.py");
    CHECK(text.find("def a_made():") != std::string::npos && text.find("def b_made():") != std::string::npos);
    CHECK(text.find("def first():") < text.find("def a_made():") && text.find("def a_made():") < text.find("def second():"));
    CHECK(text.find("def first():") < text.find("def b_made():") && text.find("def b_made():") < text.find("def second():"));
    auto content4 = rows_content(*a);
    for (auto& [id, v] : content3) CHECK(content4.count(id) && content4.at(id) == v);
    CHECK(work_rows_check(*c).empty());
    CHECK(a->work_ns_hash() == c->work_ns_hash());
  }
  fs::remove_all(dir);
}

TEST(moving_a_block_writes_only_its_place) {
  fs::path dir = temp_dir("moverows");
  {
    auto a = Repo::init(dir, "rows");
    const std::string cart = "class Cart:\n    def add(self, x):\n        return x\n\n    def total(self):\n        return 0\n";
    store_test_code(*a, "shop.py", "import os\n\n\n" + cart + "\n\ndef first():\n    return 1\n\n\ndef second():\n    return 2\n");
    commit(*a, "base");
    auto b = Repo::open(dir);
    a->set_agent("a"), b->set_agent("b");
    auto content = rows_content(*a);
    auto place = rows_place(*a);
    const std::string first_id = resolve_name(*a, "shop.py:first").lineage;
    const std::string second_id = resolve_name(*a, "shop.py:second").lineage;
    const std::string total_id = resolve_name(*a, "shop.py:Cart.total").lineage;
    const std::string cart_id = resolve_name(*a, "shop.py:Cart").lineage;
    auto move = [&](Repo& r, std::vector<std::string> blocks, const std::string& before, const std::string& after,
                    int up = 0, int down = 0) {
      LayoutMove m;
      m.blocks = std::move(blocks);
      m.before = before;
      m.after = after;
      m.up = up;
      m.down = down;
      return move_blocks(r, {m}, "arranging");
    };

    // One definition before another: one placement row is written, and no content row.
    json j = move(*a, {"shop.py:second"}, "shop.py:first", "");
    CHECK(j.value("moved", false));
    CHECK(rows_content(*a) == content);
    auto place2 = rows_place(*a);
    CHECK(differing(place, place2) == 1 && place2.at(second_id) != place.at(second_id));
    std::string text = stored_text(*b, "shop.py");
    CHECK(text.find("def second():") < text.find("def first():"));
    CHECK(resolve_name(*b, "shop.py:second").lineage == second_id);
    CHECK(work_rows_check(*a).empty());
    CHECK(!move(*a, {"shop.py:second"}, "shop.py:first", "").value("moved", true));  // already there
    bool recorded = false;
    for (auto& h : history(*a, 5)) recorded = recorded || (h.step == "move" && h.agent == "a");
    CHECK(recorded);

    // The texts between the blocks are rows too: the blank lines that were
    // between the two functions are moved back between them, by another agent.
    json rows = layout_of(*b, "shop.py")["rows"];
    std::string blank;
    for (auto& r : rows)
      if (r["type"] == "text" && r["depth"] == 0) blank = r["block"];
    CHECK(starts_with(blank, "text:") && rows.back()["block"] == blank);
    CHECK(move(*b, {blank}, "shop.py:first", "").value("moved", false));
    CHECK(stored_text(*a, "shop.py") ==
          "import os\n\n\n" + cart + "\n\ndef second():\n    return 2\n\n\ndef first():\n    return 1\n");
    CHECK(rows_content(*a) == content);

    // A block is moved while another agent changes its text: the place is the
    // one's, the text the other's.
    Namespace nb = b->work_ns();
    auto eb = replace_def(*b, nb, "shop.py:first", "def first():\n    return 11\n", "", "b edits while a moves");
    CHECK(eb.ok);
    CHECK(move(*a, {"shop.py:first"}, "", "", 2).value("moved", false));  // up past the blank lines and second()
    commit_edits(*b, nb, {&eb});
    text = stored_text(*a, "shop.py");
    CHECK(text.find("return 11") != std::string::npos && text.find("def first():") < text.find("def second():"));

    // Another agent's lock on the block does not stop the move: its content
    // is not touched. Its lock on the file does.
    acquire_lock(*b, first_id, "shop.py:first");
    CHECK(move(*a, {"shop.py:first"}, "", "shop.py:second").value("moved", false));
    release_lock(*b, first_id);
    // (Whoever has the whole file has its layout: the mover is queued, and nothing moves.)
    acquire_lock(*b, "file:shop.py", "shop.py");
    std::string before_wait = stored_text(*a, "shop.py");
    json waits = move(*a, {"shop.py:first"}, "shop.py:second", "");
    CHECK(waits.value("queued", false) && !waits.value("moved", true) && waits["locked_by"] == "b");
    CHECK(waits["name"] == "layout:shop.py" && waits["position"] == 1);
    CHECK(stored_text(*a, "shop.py") == before_wait);
    release_lock(*b, "file:shop.py");
    // The layout was handed to the waiting mover; a move takes it, and lets it go after.
    CHECK(lock_on(*a, "layout:shop.py") && lock_on(*a, "layout:shop.py")->holder == "a");
    CHECK(move(*a, {"shop.py:first"}, "shop.py:second", "").value("moved", false));
    CHECK(!lock_on(*a, "layout:shop.py"));
    CHECK(move(*a, {"shop.py:first"}, "", "shop.py:second").value("moved", false));

    // Down past the last row of its class a method leaves it: it stands after
    // the class, and its qualified name follows. Not while someone holds the class.
    acquire_lock(*b, cart_id, "shop.py:Cart");
    CHECK(throws([&] { move(*a, {"shop.py:Cart.total"}, "", "", 0, 1); }));
    release_lock(*b, cart_id);
    auto before_out = rows_content(*a);
    j = move(*a, {"shop.py:Cart.total"}, "", "", 0, 1);
    CHECK(j.value("moved", false) && j["renamed"].size() == 1 && j["renamed"][0]["to"] == "shop.py:total");
    CHECK(resolve_name(*a, "shop.py:total").lineage == total_id);
    CHECK(rows_content(*a) == before_out);
    text = stored_text(*b, "shop.py");
    CHECK(text.find("class Cart:") < text.find("def total(self):") && text.find("def total(self):") < text.find("def second():"));
    CHECK(text.find("def add(self, x):") < text.find("def total(self):"));
    // And back in, by naming a row inside the class to stand after.
    j = move(*a, {"shop.py:total"}, "", "shop.py:Cart.add");
    CHECK(j["renamed"].size() == 1 && j["renamed"][0]["to"] == "shop.py:Cart.total");
    // Not into itself, not next to itself, not to another file.
    CHECK(throws([&] { move(*a, {"shop.py:Cart"}, "shop.py:Cart.add", ""); }));
    CHECK(throws([&] { move(*a, {"shop.py:first"}, "shop.py:first", ""); }));
    CHECK(work_rows_check(*a).empty());
    CHECK(a->work_ns_hash() == b->work_ns_hash());

    // A move is a step like any other: it can be rolled back, and committed.
    long long before_move = history(*a, 1)[0].id;
    CHECK(stored_text(*a, "shop.py").find("def second():") < stored_text(*a, "shop.py").find("def first():"));
    CHECK(move(*a, {"shop.py:first"}, "shop.py:second", "").value("moved", false));
    CHECK(stored_text(*a, "shop.py").find("def first():") < stored_text(*a, "shop.py").find("def second():"));
    rollback(*a, before_move);
    CHECK(stored_text(*a, "shop.py").find("def second():") < stored_text(*a, "shop.py").find("def first():"));
    CHECK(work_rows_check(*a).empty());
    text = stored_text(*a, "shop.py");
    commit(*a, "arranged");
    CHECK(stored_text(*b, "shop.py") == text);
    CHECK(work_rows_check(*b).empty());
  }
  fs::remove_all(dir);
}

// Three agents on one store doing random work on one file: adding, changing
// and deleting functions, whole-file imports that change the text between
// them, moves, saves made from a state that is no longer the newest, and
// rollbacks. After every step the rows must rebuild their file, every agent
// must see the same state, and a save made from the newest state must store
// exactly the text its writer made.
TEST(rows_hold_under_random_work) {
  fs::path dir = temp_dir("rowsfuzz");
  {
    const std::string f = "work.py";
    std::vector<std::unique_ptr<Repo>> agents;
    agents.push_back(Repo::init(dir, "rows"));
    std::string start = "\"\"\"A module.\"\"\"\nimport os\n\n\n";
    for (int i = 0; i < 5; ++i) start += "def f" + std::to_string(i) + "():\n    return " + std::to_string(i) + "\n\n\n";
    start += "# the class\nclass Box:\n    def a(self):\n        return 1\n\n    def b(self):\n        return 2\n";
    store_test_code(*agents[0], f, start);
    commit(*agents[0], "base");
    agents.push_back(Repo::open(dir));
    agents.push_back(Repo::open(dir));
    for (size_t i = 0; i < agents.size(); ++i) agents[i]->set_agent("agent" + std::to_string(i));
    unsigned seed = 20261218;
    if (const char* e = std::getenv("HS_TEST_SEED")) seed = (unsigned)std::strtoul(e, nullptr, 10);  // other runs of it
    auto rnd = [&](size_t n) {
      seed = seed * 1103515245u + 12345u;
      return (size_t)((seed >> 8) & 0xffffff) % n;
    };
    auto functions = [&](Repo& r) {  // top-level functions, as the index has them
      std::vector<std::string> out;
      for (auto& d : list_defs(r, f))
        if (d.parent.empty() && d.kind == "function") out.push_back(d.qname);
      return out;
    };
    auto text_of = [&](Repo& r, const Namespace& ns) { return render_entry(r.store(), ns.files.at(f)); };
    auto sorted_lines = [](const std::string& t) {
      auto l = split_lines(t);
      std::sort(l.begin(), l.end());
      return l;
    };
    std::map<long long, std::string> at_step;
    int made = 0, moves = 0, stale = 0, rollbacks = 0;
    for (int round = 0; round < 260; ++round) {
      Repo& r = *agents[rnd(agents.size())];
      size_t op = rnd(8);
      auto fns = functions(r);
      std::string n = std::to_string(++made);
      bool failed = false;
      try {
        if (op == 0 || fns.size() < 3) {  // a function after a random one, or at the end
          Namespace ns = r.work_ns();
          std::string after = fns.empty() || rnd(2) ? "" : fns[rnd(fns.size())].substr(f.size() + 1);
          auto e = add_def(r, ns, f, "", after, "def g" + n + "():\n    return " + n + "\n", "add");
          CHECK(e.ok);
          commit_edits(r, ns, {&e});
          CHECK(stored_text(r, f) == text_of(r, ns));
        } else if (op == 1) {  // a method
          Namespace ns = r.work_ns();
          if (ns.lineage.count(f + ":Box")) {
            auto e = add_def(r, ns, f, "Box", "", "def m" + n + "(self):\n    return " + n + "\n", "add");
            CHECK(e.ok);
            commit_edits(r, ns, {&e});
            CHECK(stored_text(r, f) == text_of(r, ns));
          }
        } else if (op == 2) {  // a function's text
          Namespace ns = r.work_ns();
          std::string q = fns[rnd(fns.size())];
          std::string name = q.substr(f.size() + 1);
          auto e = replace_def(r, ns, q, "def " + name + "():\n    x = " + n + "\n    return x\n", "", "edit");
          CHECK(e.ok);
          commit_edits(r, ns, {&e});
          CHECK(stored_text(r, f) == text_of(r, ns));
        } else if (op == 3) {  // a function goes
          Namespace ns = r.work_ns();
          auto e = delete_def(r, ns, fns[rnd(fns.size())]);
          CHECK(e.ok);
          commit_edits(r, ns, {&e});
          CHECK(stored_text(r, f) == text_of(r, ns));
        } else if (op == 4) {  // a whole-file import: a comment line in front of a function, or one removed
          Namespace ns = r.work_ns(), before = ns;
          std::string now = text_of(r, ns);
          size_t note = now.find("# note ");
          if (note != std::string::npos && rnd(3) == 0) {
            now.erase(note, now.find('\n', note) + 1 - note);
          } else {
            std::string name = fns[rnd(fns.size())].substr(f.size() + 1);
            size_t at = now.find("def " + name + "():");
            if (at != std::string::npos && (at == 0 || now[at - 1] == '\n')) now.insert(at, "# note " + n + "\n");
          }
          ns.files[f] = store_file(r.store(), f, now);
          fix_lineage(r.store(), ns, &before);
          r.set_work_ns(ns, "import", "glue");
          CHECK(stored_text(r, f) == now);
        } else if (op == 5 || op == 6) {  // a top-level row, or two, moved next to another
          json rows = layout_of(r, f)["rows"];
          std::vector<std::string> top;
          for (auto& row : rows)
            if (row["depth"] == 0) top.push_back(row["block"]);
          LayoutMove m;
          size_t i = rnd(top.size()), j = rnd(top.size());
          if (i != j) {
            m.blocks.push_back(top[i]);
            size_t k = rnd(top.size());
            if (op == 6 && k != i && k != j) m.blocks.push_back(top[k]);
            (rnd(2) ? m.before : m.after) = top[j];
            std::string before = stored_text(r, f);
            auto content = rows_content(r);
            move_blocks(r, {m}, "arrange");
            CHECK(rows_content(r) == content);
            CHECK(sorted_lines(stored_text(r, f)) == sorted_lines(before));
            ++moves;
          }
        } else {  // two agents from one state: one adds, one edits another function; both land
          Repo& o = *agents[(rnd(2) + 1 + (&r == agents[0].get() ? 0 : &r == agents[1].get() ? 1 : 2)) % agents.size()];
          Namespace nr = r.work_ns(), no = o.work_ns();
          std::string q = fns[rnd(fns.size())];
          auto er = add_def(r, nr, f, "", "", "def s" + n + "():\n    return " + n + "\n", "add");
          auto eo = replace_def(o, no, q, "def " + q.substr(f.size() + 1) + "():\n    return 's" + n + "'\n", "", "edit");
          CHECK(er.ok && eo.ok);
          if (rnd(2)) {
            commit_edits(r, nr, {&er});
            commit_edits(o, no, {&eo});
          } else {
            commit_edits(o, no, {&eo});
            commit_edits(r, nr, {&er});
          }
          std::string text = stored_text(r, f);
          CHECK(text.find("def s" + n + "():") != std::string::npos && text.find("return 's" + n + "'") != std::string::npos);
          ++stale;
        }
      } catch (std::exception& e) {
        failed = true;
        std::cerr << "round " << round << " op " << op << ": " << e.what() << "\n";
      }
      CHECK(!failed);
      for (auto& a : agents) {
        auto wrong = work_rows_check(*a);
        if (!wrong.empty()) std::cerr << "round " << round << " op " << op << ": " << wrong[0] << "\n";
        CHECK(wrong.empty());
      }
      CHECK(agents[0]->work_ns_hash() == agents[1]->work_ns_hash() && agents[1]->work_ns_hash() == agents[2]->work_ns_hash());
      at_step[history(r, 1)[0].id] = stored_text(r, f);
      if (round % 20 == 19) {  // back to a recorded step: its text, to the byte
        auto it = at_step.begin();
        std::advance(it, rnd(at_step.size()));
        if (history_entry(r, it->first)) {
          rollback(r, it->first);
          CHECK(stored_text(r, f) == it->second);
          CHECK(work_rows_check(r).empty());
          at_step[history(r, 1)[0].id] = stored_text(r, f);
          ++rollbacks;
        }
      }
    }
    CHECK(moves > 20 && stale > 10 && rollbacks > 5);
  }
  fs::remove_all(dir);
}

TEST(history_is_what_changed) {
  fs::path dir = temp_dir("rowhist");
  {
    auto r = Repo::init(dir, "rowhist");
    r->set_agent("me");
    store_test_code(*r, "a.py", "def one():\n    return 1\n\n\ndef two():\n    return 2\n");
    Hash first = r->work_ns_hash();
    long long first_step = history(*r, 1)[0].id;
    store_test_code(*r, "b.py", "def three():\n    return 3\n");
    Namespace ns = r->work_ns();
    auto e = replace_def(*r, ns, "a.py:one", "def one():\n    return 11\n", "", "changed");
    commit_edits(*r, ns, {&e});
    ns = r->work_ns();
    e = delete_def(*r, ns, "a.py:two");
    commit_edits(*r, ns, {&e});
    Hash last = r->work_ns_hash();
    CHECK(first != last);
    // A recorded state is rebuilt from the rows by undoing the steps after it.
    CHECK(hash_namespace(work_rows_at(*r, first_step)) == first);
    CHECK(resolve_ns(*r, "@" + std::to_string(first_step)) == first);
    CHECK(resolve_ns(*r, "work") == last && history(*r, 1)[0].gen == work_rows_stamp(r->store(), "main").gen);
    // Each step keeps a few rows of what changed, not the project.
    Stmt st(r->store().db(), "SELECT count(*) FROM wchange");
    CHECK(st.step() && st.integer(0) < 20);
    // Rolling back makes that state the working state again, as a new step.
    rollback(*r, first_step);
    CHECK(r->work_ns_hash() == first);
    CHECK(stored_text(*r, "a.py") == "def one():\n    return 1\n\n\ndef two():\n    return 2\n");
    CHECK(!r->work_ns().files.count("b.py"));
    CHECK(work_rows_check(*r).empty());
    CHECK(history(*r, 1)[0].step == "rollback");
    // And forward again: the state before the rollback is still on record.
    rollback(*r, history(*r, 2)[1].id);
    CHECK(r->work_ns_hash() == last);
    CHECK(work_rows_check(*r).empty());
    // A save inside a transaction that is rolled back was never made: the
    // state this process read during it is not used again.
    std::string text = stored_text(*r, "a.py");
    CHECK(throws([&] {
      r->store().transaction([&] {
        Namespace inside = r->work_ns();
        auto doomed = replace_def(*r, inside, "a.py:one", "def one():\n    return 999\n", "", "rolled back");
        commit_edits(*r, inside, {&doomed});
        CHECK(stored_text(*r, "a.py").find("999") != std::string::npos);
        throw std::runtime_error("the outer step failed");
      });
    }));
    CHECK(stored_text(*r, "a.py") == text && r->work_ns_hash() == last);
    CHECK(work_rows_check(*r).empty());
  }
  fs::remove_all(dir);
}

// Makes a store look as format 4 kept it: the working state as one namespace
// object named by the ref work/<branch>, a history of whole states, no rows.
static void as_format_4(const fs::path& root) {
  auto r = Repo::open(root);
  Store& s = r->store();
  Hash work = put_namespace(s, r->work_ns());
  s.transaction([&] {
    s.set_ref("work/main", work);
    s.exec("CREATE TABLE history (id INTEGER PRIMARY KEY AUTOINCREMENT, branch TEXT NOT NULL, time INTEGER NOT NULL, "
           "step TEXT NOT NULL, ns TEXT NOT NULL, commit_hash TEXT NOT NULL, agent TEXT NOT NULL, message TEXT NOT NULL)");
    Stmt h(s.db(), "INSERT INTO history(branch, time, step, ns, commit_hash, agent, message) VALUES ('main', 1, 'import', ?, '', 'old', 'x')");
    h.bind(1, work).run();
    for (const char* t : {"wfile", "wblock", "wplace", "wtest", "wattach", "wignore", "wowner", "wstate", "wstep", "wchange"})
      s.exec((std::string("DELETE FROM ") + t).c_str());
    s.set_format(kNamespaceStoreVersion);
  });
}

TEST(migrate_keeps_the_current_state) {
  fs::path dir = temp_dir("migrate");
  {
    Hash work, head, head_state;
    long long objects_before = 0;
    {
      auto r = Repo::init(dir / "p", "old");
      r->set_agent("someone");
      import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
      autolink_tests(*r);
      commit(*r, "import");
      Namespace again = r->work_ns();  // a second commit, so there is a history to leave behind
      auto second = replace_def(*r, again, resolve_name(*r, "add").qname, "def add(a, b):\n    return b + a\n", "", "second");
      CHECK(second.ok);
      commit_edits(*r, again, {&second});
      commit(*r, "second");
      mark_verified(*r);
      head = *r->head_commit();
      head_state = load_commit(r->store(), head).ns;
      Namespace ns = r->work_ns();
      IndexRow mul = resolve_name(*r, "mul");
      auto e = replace_def(*r, ns, mul.qname, "def mul(a, b):\n    return b * a\n", "", "uncommitted at migration");
      CHECK(e.ok);
      commit_edits(*r, ns, {&e});
      add_note(*r, ns = r->work_ns(), mul.qname, 1, 1, "a note");
      r->set_work_ns(ns, "note", "note");
      work = r->work_ns_hash();
      objects_before = (long long)r->store().object_kinds().size();
    }
    as_format_4(dir / "p");
    CHECK(stored_format(dir / "p/.hs/store.db") == 4);
    // Opening it converts nothing: it is refused, and still format 4 afterwards.
    bool refused = false;
    try {
      Repo::open(dir / "p");
    } catch (const OldStoreFormat&) {
      refused = true;
    }
    CHECK(refused && stored_format(dir / "p/.hs/store.db") == 4);

    json done = migrate_project(dir / "p");
    CHECK(done["migrated"] == true && done["from"] == 4 && done["to"] == kStoreVersion);
    CHECK(done["history_steps_dropped"] == 1);
    CHECK(done["branches"].size() == 1 && done["branches"][0]["uncommitted"] == true);
    CHECK(fs::exists(from_utf8(done["backup"].get<std::string>())));
    CHECK(stored_format(from_utf8(done["backup"].get<std::string>())) == 4);  // the copy is the store as it was

    auto r = Repo::open(dir / "p");
    r->set_agent("someone");
    CHECK(r->work_ns_hash() == work);          // the working state, to the bit
    // The project starts again: one first commit with the state of the old
    // head, and nothing of the history before it.
    Commit first = load_commit(r->store(), *r->head_commit());
    CHECK(*r->head_commit() != head && first.ns == head_state && first.parents.empty());
    CHECK(first.message.find("First commit of the row store") != std::string::npos);
    CHECK(done["commits_before"] == 2 && done["commits"] == 1 && done["objects_removed"].get<long long>() > 0);
    CHECK(!r->store().has(head));
    CHECK((long long)r->store().object_kinds().size() < objects_before);
    {
      Stmt v(r->store().db(), "SELECT status FROM verification WHERE ns = ?");
      v.bind(1, head_state);
      CHECK(v.step() && v.text(0) == "passed");  // what was verified about the kept state is kept
      Stmt n(r->store().db(), "SELECT count(*) FROM verification");
      CHECK(n.step() && n.integer(0) == 1);
    }
    CHECK(work_rows_check(*r).empty());
    CHECK(!r->store().ref("work/main"));
    CHECK(history(*r, 10).size() == 1 && history(*r, 10)[0].step == "migrate");  // no history carried over
    // The uncommitted change is there, with no writer on record: a commit takes it when it names it.
    auto scope = commit_scope(*r);
    CHECK(scope.taken.empty() && !scope.left.empty() && scope.left[0].by.empty());
    IndexRow mul = resolve_name(*r, "mul");
    CHECK(render_def(r->store(), mul.hash).find("b * a") != std::string::npos);
    auto named = commit_scope(*r, {mul.qname});
    CHECK(!named.taken.empty());
    // It works on: an edit, and a second migration has nothing to do.
    Namespace ns = r->work_ns();
    auto e = replace_def(*r, ns, mul.qname, "def mul(a, b):\n    return a * b * 1\n", "", "after migration");
    CHECK(e.ok);
    commit_edits(*r, ns, {&e});
    CHECK(migrate_project(dir / "p")["migrated"] == false);
  }
  fs::remove_all(dir);
}

// A hub and its clones are converted each on their own, and are in step
// afterwards: a clone that was level with the hub is level, one that was
// behind follows, one with commits it never pushed can push them.
// A project that never had a commit converts to one that works: the state
// with nothing in it, which such a branch's head stands for, is still stored.
TEST(migrate_a_project_without_commits) {
  fs::path dir = temp_dir("migratenew");
  {
    {
      auto r = Repo::init(dir / "p", "new");
      r->set_agent("someone");
      import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    }
    as_format_4(dir / "p");
    json done = migrate_project(dir / "p");
    CHECK(done["migrated"] == true && done["commits"] == 0 && done["branches"][0]["uncommitted"] == true);
    auto r = Repo::open(dir / "p");
    r->set_agent("someone");
    CHECK(!r->head_commit() && r->store().has(hash_namespace(Namespace{})));
    CHECK(!commit_scope(*r, {"calc/ops.py"}).taken.empty());
    CHECK(work_rows_check(*r).empty());
    commit(*r, "first", false, {"calc/ops.py"});
    CHECK(r->head_commit().has_value());
    // A cleanup of what nothing refers to keeps that state too.
    CleanupRequest all;
    all.reason = "test";
    json plan = cleanup_plan(*r, all);
    cleanup_apply(*r, all, plan["confirm"]);
    CHECK(r->store().has(hash_namespace(Namespace{})));
  }
  fs::remove_all(dir);
}

TEST(migrated_hub_and_clones_stay_in_step) {
  fs::path dir = temp_dir("migratehub");
  {
    auto clone_of = [&](HubTransport& hub, const std::string& name) {
      auto r = Repo::init(dir / name, "demo");
      r->set_agent("agent-" + name);
      set_remote(*r, "origin", "http://unused/demo");
      pull(*r, hub);
      return r;
    };
    auto change = [&](Repo& r, const std::string& name, const std::string& text, const std::string& why) {
      Namespace ns = r.work_ns();
      auto e = replace_def(r, ns, resolve_name(r, name).qname, text, "", why);
      CHECK(e.ok);
      commit_edits(r, ns, {&e});
      commit(r, why);
      mark_verified(r);
    };
    Hash old_hub_head;
    {
      auto backend = make_sqlite_backend(to_generic(dir / "hub"));
      HubService svc(*backend);
      svc.handle("demo", "create", {});
      InProcessHub hub(svc, "demo");
      set_lock_transport_override(&hub);
      auto a = Repo::init(dir / "a", "demo");
      a->set_agent("agent-a");
      set_remote(*a, "origin", "http://unused/demo");
      import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
      autolink_tests(*a);
      commit(*a, "import");
      mark_verified(*a);
      push(*a, hub);
      auto behind = clone_of(hub, "behind");  // stays at the first commit
      change(*a, "mul", "def mul(a, b):\n    return b * a\n", "second");
      push(*a, hub);
      old_hub_head = *a->head_commit();
      auto level = clone_of(hub, "level");
      auto ahead = clone_of(hub, "ahead");
      change(*ahead, "add", "def add(a, b):\n    return b + a\n", "mine, one");
      change(*ahead, "add", "def add(a, b):\n    return a + b + 0\n", "mine, two");
      CHECK(*behind->head_commit() != old_hub_head && *level->head_commit() == old_hub_head);
      set_lock_transport_override(nullptr);
    }
    for (const char* name : {"a", "behind", "level", "ahead", "hub/demo"}) {
      as_format_4(dir / name);
      MigrateOptions quiet;
      quiet.backup = false;
      CHECK(migrate_project(dir / name, quiet)["migrated"] == true);
    }
    {
      auto backend = make_sqlite_backend(to_generic(dir / "hub"));
      HubService svc(*backend);
      InProcessHub hub(svc, "demo");
      set_lock_transport_override(&hub);
      Hash hub_head = hub.call("refs", json::object())["branches"].value("main", "");
      CHECK(!hub_head.empty() && hub_head != old_hub_head);

      // Level with the hub before, level now: the same first commit, made twice.
      auto level = Repo::open(dir / "level");
      level->set_agent("agent-level");
      CHECK(*level->head_commit() == hub_head && load_commit(level->store(), hub_head).parents.empty());
      CHECK(pull(*level, hub)["result"] == "up to date");

      // Behind before: it holds nothing of its own, so it follows the hub.
      auto behind = Repo::open(dir / "behind");
      behind->set_agent("agent-behind");
      CHECK(*behind->head_commit() != hub_head);
      auto followed = pull(*behind, hub);
      CHECK(followed.value("result", "").find("fast-forward") == 0 && followed.contains("note"));
      CHECK(*behind->head_commit() == hub_head && behind->work_ns_hash() == level->work_ns_hash());
      CHECK(render_def(behind->store(), resolve_name(*behind, "mul").hash).find("b * a") != std::string::npos);
      CHECK(work_rows_check(*behind).empty());

      // Ahead before: its two commits are one, on the hub's first commit, and it pushes.
      auto ahead = Repo::open(dir / "ahead");
      ahead->set_agent("agent-ahead");
      Commit mine = load_commit(ahead->store(), *ahead->head_commit());
      CHECK(mine.parents == std::vector<Hash>{hub_head});
      CHECK(mine.message.find("2 commits") == 0 && mine.message.find("mine, one") != std::string::npos &&
            mine.message.find("mine, two") != std::string::npos);
      CHECK(render_def(ahead->store(), resolve_name(*ahead, "add").hash).find("a + b + 0") != std::string::npos);
      mark_verified(*ahead);
      push(*ahead, hub);
      CHECK(hub.call("refs", json::object())["branches"].value("main", "") == *ahead->head_commit());
      CHECK(pull(*level, hub).value("result", "").find("fast-forward") == 0);
      CHECK(level->work_ns_hash() == ahead->work_ns_hash());

      // A clone that has commits of its own and is not on the hub's history is still refused.
      auto a = Repo::open(dir / "a");
      a->set_agent("agent-a");
      change(*a, "mul", "def mul(a, b):\n    return a * b * 1\n", "after");
      CHECK(throws([&] { pull(*a, hub); }));
      set_lock_transport_override(nullptr);
    }
  }
  fs::remove_all(dir);
}

TEST(hub_tool_calls_have_their_own_connections) {
  fs::path dir = temp_dir("hubconn");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    {
      Repo* r = backend->project("demo", false)->native_repo();
      store_test_code(*r, "m.py", "def one():\n    return 1\n\n\ndef two():\n    return 2\n");
      commit(*r, "base");
    }
    Workspace* ws = nullptr;
    {
      auto held = svc.lock_state("demo");
      ws = svc.workspace("demo");
    }
    // Two calls at once: each on a connection of its own, neither under the project's lock.
    auto c1 = svc.connect("demo", *ws, "agent-one");
    auto c2 = svc.connect("demo", *ws, "agent-two");
    CHECK(c1 && c2 && c1->repo.get() != c2->repo.get());
    Namespace n1 = c1->repo->work_ns(), n2 = c2->repo->work_ns();
    auto e1 = replace_def(*c1->repo, n1, "m.py:one", "def one():\n    return 10\n", "", "one");
    auto e2 = replace_def(*c2->repo, n2, "m.py:two", "def two():\n    return 20\n", "", "two");
    CHECK(e1.ok && e2.ok);
    commit_edits(*c2->repo, n2, {&e2});
    commit_edits(*c1->repo, n1, {&e1});
    svc.release("demo", std::move(*c1));
    svc.release("demo", std::move(*c2));
    // The next call takes a waiting connection, as another agent, and sees both saves.
    auto c3 = svc.connect("demo", *ws, "agent-three");
    CHECK(c3 && c3->repo->agent() == "agent-three");
    CHECK(stored_text(*c3->repo, "m.py") == "def one():\n    return 10\n\n\ndef two():\n    return 20\n");
    CHECK(work_rows_check(*c3->repo).empty());
    auto mine = commit_scope(*c3->repo);
    CHECK(mine.taken.empty() && mine.left.size() == 2);  // the two agents' work, not this one's
    svc.release("demo", std::move(*c3));
    // A project nobody uses for a while holds nothing; the next call just opens again.
    CHECK(svc.trim_idle(now_seconds() + 1000) == 1);
    CHECK(svc.trim_idle(now_seconds() + 2000) == 0);
    auto c4 = svc.connect("demo", *ws, "agent-four");
    CHECK(c4 && stored_text(*c4->repo, "m.py").find("return 20") != std::string::npos);
    svc.release("demo", std::move(*c4));
  }
  fs::remove_all(dir);
}

TEST(scheduled_publishing) {
  fs::path dir = temp_dir("nightly");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    std::vector<std::string> ran;
    HubOptions opt;
    opt.publish_runner = [&](const std::string& project, const std::string& branch) {
      ran.push_back(project + "@" + branch);
      return std::string("{}");
    };
    HubService svc(*backend, opt);
    svc.handle("daily", "create", {});
    svc.handle("empty", "create", {});
    svc.handle("off", "create", {});
    auto settings = [&](const std::string& project, const std::string& publish) {
      Repo* r = backend->project(project, false)->native_repo();
      write_file(r->hs_dir() / "config.toml", read_file(r->hs_dir() / "config.toml") + "\n[publish]\ngit_dir = \"git-out\"\n" + publish);
    };
    // The time of day as the hub's clock has it, a minute ago: due now, and on time.
    long long now = now_seconds();
    auto hhmm = [](long long t) {
      std::time_t tt = (std::time_t)t;
      std::tm tm{};
#ifdef _WIN32
      localtime_s(&tm, &tt);
#else
      localtime_r(&tt, &tm);
#endif
      char buf[8];
      std::strftime(buf, sizeof buf, "%H:%M", &tm);
      return std::string(buf);
    };
    settings("daily", "nightly = \"" + hhmm(now - 60) + "\"\n");
    settings("empty", "nightly = \"" + hhmm(now - 60) + "\"\n");
    settings("off", "");
    {
      Repo* r = backend->project("daily", false)->native_repo();
      store_test_code(*r, "m.py", "def one():\n    return 1\n");
      commit(*r, "something to publish");
    }
    // The hub has just started, the run is on time: queued once, for the project with commits.
    CHECK(svc.schedule_publishes(now, now) == 1);
    CHECK(svc.schedule_publishes(now + 30, now) == 0);  // that day's run is not queued twice
    CHECK(svc.run_jobs() == 1);
    CHECK(ran.size() == 1 && ran[0] == "daily@main");
    // The next day, the hub was off at the time and comes up hours later: the
    // missed run waits until the hub has been up ten minutes, then happens.
    long long late = now + 24 * 3600 + 3 * 3600;
    CHECK(svc.schedule_publishes(late, late - 60) == 0);
    CHECK(svc.schedule_publishes(late + 700, late - 60) == 1);
    CHECK(svc.schedule_publishes(late + 760, late - 60) == 0);
    CHECK(svc.run_jobs() == 1 && ran.size() == 2);
  }
  fs::remove_all(dir);
}

TEST(hub_keeps_direct_work_when_a_push_lands) {
  fs::path dir = temp_dir("hubdirect");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    auto verified = [](Repo& r) {
      mark_verified(r);
    };
    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    store_test_code(*a, "m.py", "def one():\n    return 1\n\n\ndef two():\n    return 2\n");
    commit(*a, "base");
    verified(*a);
    push(*a, hub);

    // An agent working on the hub itself changes one() and commits nothing yet.
    {
      auto held = svc.lock_state("demo");
      Repo& h = svc.workspace("demo")->repo();
      h.set_agent("hub-agent");
      Namespace nh = h.work_ns();
      auto eh = replace_def(h, nh, "m.py:one", "def one():\n    return 100\n", "", "on the hub");
      CHECK(eh.ok);
      commit_edits(h, nh, {&eh});
      h.set_agent("hub");
    }
    // Agent A pushes a change to two(), and adds three().
    Namespace na = a->work_ns();
    auto ea = replace_def(*a, na, "m.py:two", "def two():\n    return 200\n", "", "a");
    CHECK(ea.ok);
    commit_edits(*a, na, {&ea});
    store_test_code(*a, "m.py", "def three():\n    return 3\n");
    commit(*a, "two and three");
    verified(*a);
    push(*a, hub);
    {
      auto held = svc.lock_state("demo");
      Repo& h = svc.workspace("demo")->repo();  // follows the head
      std::string text = stored_text(h, "m.py");
      CHECK(text.find("return 100") != std::string::npos);  // the hub agent's uncommitted work is still there
      CHECK(text.find("return 200") != std::string::npos && text.find("def three():") != std::string::npos);
      CHECK(work_rows_check(h).empty());
      h.set_agent("hub-agent");
      auto scope = commit_scope(h);
      CHECK(scope.taken.size() == 1 && scope.taken[0].name == "m.py:one");
      h.set_agent("hub");
    }
    set_lock_transport_override(nullptr);
  }
  fs::remove_all(dir);
}

int main(int argc, char** argv) {
  std::set<std::string> selected;
  for (int i=1;i<argc;++i) {
    std::string arg=argv[i];
    if(arg=="--filter") continue;
    size_t start=0;
    do { size_t end=arg.find(',',start); selected.insert(arg.substr(start,end-start)); if(end==std::string::npos) break; start=end+1; } while(start<arg.size());
  }
  size_t ran=0;
  for (auto& t : tests()) {
    if(!selected.empty() && !selected.count(t.name)) continue;
    ++ran;
    int before = g_failed;
    try {
      t.fn();
    } catch (std::exception& e) {
      ++g_failed;
      std::cerr << t.name << ": exception: " << e.what() << "\n";
    }
    std::cerr << (g_failed == before ? "ok   " : "FAIL ") << t.name << "\n";
  }
  std::cerr << g_passed << " checks passed, " << g_failed << " failed\n";
  if(!selected.empty() && ran!=selected.size()) { std::cerr << "unknown test filter\n"; return 2; }
  return g_failed ? 1 : 0;
}


#include "ops/index.h"

static void store_test_code(Repo& repo, const std::string& file, const std::string& code) {
  Namespace ns=repo.work_ns();
  auto result=add_def(repo,ns,file,"","",code,"regression fixture through the store");
  if(!result.ok) throw std::runtime_error(result.error);
  commit_edits(repo,ns,{&result});
}

TEST(incremental_dependencies) {
  fs::path dir=temp_dir("incremental");
  {
    auto repo=Repo::init(dir,"incremental");
    store_test_code(*repo,"caller.py","def caller():\n    return added()\n");
    store_test_code(*repo,"alias.py","from dep import added as chosen\ndef via_alias():\n    return chosen()\n");
    store_test_code(*repo,"quiet.py","def quiet():\n    return outside()\n");
    Store& s=repo->store();
    s.exec("CREATE TEMP TRIGGER protect_name BEFORE INSERT ON name_index WHEN NEW.qname='quiet.py:quiet' BEGIN SELECT RAISE(ABORT,'unrelated definition rebuilt'); END;"
           "CREATE TEMP TRIGGER protect_edge BEFORE DELETE ON edge WHEN OLD.caller='quiet.py:quiet' BEGIN SELECT RAISE(ABORT,'unrelated dependency rebuilt'); END;");
    store_test_code(*repo,"dep.py","def added():\n    return 1\n");
    CHECK(callees(*repo,"caller.py:caller")[0]["callee"]=="dep.py:added");
    CHECK(callees(*repo,"alias.py:via_alias")[0]["callee"]=="dep.py:added");
    store_test_code(*repo,"other.py","def added():\n    return 2\n");
    CHECK(callees(*repo,"caller.py:caller").size()==2);
    CHECK(callees(*repo,"caller.py:caller")[0]["confidence"]=="ambiguous");
    Namespace ns=repo->work_ns();
    auto removed=delete_def(*repo,ns,"other.py:added");
    CHECK(removed.ok);
    commit_edits(*repo,ns,{&removed});
    CHECK(callees(*repo,"caller.py:caller").size()==1);
    CHECK(callees(*repo,"caller.py:caller")[0]["callee"]=="dep.py:added");
    fs::path out=dir/"out";
    render_to(*repo,out);
    auto quiet_time=fs::last_write_time(out/"quiet.py");
    auto dep_time=fs::last_write_time(out/"dep.py");
    auto nothing=render_to(*repo,out);
    CHECK(nothing.written==0 && nothing.reused==5);
    CHECK(fs::last_write_time(out/"dep.py")==dep_time);
    ns=repo->work_ns();
    auto changed=replace_def(*repo,ns,"dep.py:added","def added():\n    return 3\n","","change through store");
    CHECK(changed.ok);
    commit_edits(*repo,ns,{&changed});
    auto rendered=render_to(*repo,out);
    CHECK(rendered.written==1 && rendered.reused==4);
    CHECK(fs::last_write_time(out/"quiet.py")==quiet_time);
    CHECK(read_file(out/"dep.py").find("return 3")!=std::string::npos);
    auto before=callees(*repo,"alias.py:via_alias");
    s.exec("DROP TRIGGER protect_name; DROP TRIGGER protect_edge;");
    rebuild_index(*repo);
    CHECK(callees(*repo,"alias.py:via_alias")==before);
    CHECK(callees(*repo,"caller.py:caller")[0]["callee"]=="dep.py:added");
  }
  fs::remove_all(dir);
}

TEST(local_agents_and_scratch) {
  fs::path dir=temp_dir("agents");
  {
    auto repo=Repo::init(dir,"agents");
    store_test_code(*repo,"a.py","def first():\n    return 1\ndef second():\n    return 2\n");
    CHECK(!coordinated_by_hub(*repo));
    repo->set_agent("agent-a");
    auto a=open_for_edit(*repo,{"a.py:first"});
    repo->set_agent("agent-b");
    bool blocked=false;
    try { open_for_edit(*repo,{"a.py:first"}); } catch(const LockedError&) { blocked=true; }
    CHECK(blocked);
    auto b=open_for_edit(*repo,{"a.py:second"});
    CHECK(a.size()==1 && b.size()==1 && a[0]!=b[0]);
    CHECK(scratch_files(*repo)==b);
    repo->set_agent("agent-a");
    CHECK(scratch_files(*repo)==a);
    auto text=read_file(a[0]);
    auto pos=text.find("return 1");
    text.replace(pos,8,"return 9");
    write_file(a[0],text);  // Only Hashstash-issued scratch is edited.
    auto applied=apply_scratch(*repo,"agent a edits its own checkout");
    CHECK(applied.size()==1 && applied[0].outcome.ok);
    CHECK(fs::exists(b[0]));
    CHECK(render_def(repo->store(),resolve_name(*repo,"a.py:first").hash).find("return 9")!=std::string::npos);
    CHECK(render_def(repo->store(),resolve_name(*repo,"a.py:second").hash).find("return 2")!=std::string::npos);
  }
  fs::remove_all(dir);
}

TEST(import_preserves_tracked_sources) {
  fs::path dir=temp_dir("import_paths"),src=dir/"source";
  fs::create_directories(src);
  write_file(src/".gitignore","*.sln\nx86/\ndist/\n");
  write_file(src/"x86"/"a.c","int arch() { return 1; }\n");
  write_file(src/"solution.sln","synthetic solution");
  write_file(src/"misc"/"dist"/"source.txt","distribution source");
  write_file(src/"assets"/".godot"/"fixture.txt","not a project cache");
  write_file(src/"demo"/"project.godot","config_version=5\n");
  write_file(src/"demo"/".godot"/"cache.txt","generated");
  write_file(src/"build"/"object.txt","generated");
  CHECK(run_command(src,"git init -q").code==0);
  CHECK(run_command(src,"git add -f x86/a.c solution.sln misc/dist/source.txt").code==0);
  {
    auto repo=Repo::init(dir/"store","paths");
    auto result=import_path(*repo,src);
    auto ns=repo->work_ns();
    CHECK(ns.files.count("x86/a.c")==1);
    CHECK(ns.files.count("solution.sln")==1);
    CHECK(ns.files.count("misc/dist/source.txt")==1);
    CHECK(ns.files.count("assets/.godot/fixture.txt")==1);
    CHECK(ns.files.count("demo/.godot/cache.txt")==0);
    CHECK(ns.files.count("build/object.txt")==0);
    CHECK(result.skipped_paths.size()==(size_t)result.skipped);
  }
  for(auto& entry:fs::recursive_directory_iterator(dir))
    if(entry.is_regular_file()) fs::permissions(entry.path(),fs::perms::owner_all,fs::perm_options::add);
  fs::remove_all(dir);
}

TEST(cpp_split_conditional_braces) {
  const Language* cpp=language_by_name("cpp");
  std::string source="void a() {\n#ifdef X\n if (p) {\n } else {\n#endif\n f();\n#ifdef X\n }\n#endif\n}\nvoid b() {}\n";
  auto chunks=cpp->split(source);
  CHECK(chunks.size()==2);
  if(chunks.size()==2) CHECK(chunks[0].name=="a" && chunks[1].name=="b" && chunks[0].end<=chunks[1].begin);
  fs::path dir=temp_dir("cpp_conditional");
  {
    Store store(to_generic(dir/"store.db"));
    CHECK(roundtrip_file(store,"source.cpp",source));
    CHECK(roundtrip_file(store,"branches.cpp","#ifdef A\nvoid first() {}\n#else\nvoid second() {}\n#endif\n"));
  }
  fs::remove_all(dir);
}

TEST(transaction_preserves_original_error) {
  fs::path dir=temp_dir("rollback");
  {
    Store store(to_generic(dir/"store.db"));
    store.exec("CREATE TEMP TRIGGER fail_ref BEFORE INSERT ON ref WHEN NEW.name='explode' BEGIN SELECT RAISE(ROLLBACK,'synthetic disk failure'); END;");
    std::string error;
    try {store.transaction([&]{store.set_ref("before","changed");store.set_ref("explode","x");});}
    catch(const std::exception& e){error=e.what();}
    CHECK(error.find("synthetic disk failure")!=std::string::npos);
    CHECK(!store.ref("before"));
    store.transaction([&]{store.set_ref("after","works");});
    CHECK(store.ref("after").value_or("")=="works");
  }
  fs::remove_all(dir);
}

TEST(cpp_tests_beside_code) {
  if(run_command(fs::current_path(),"g++ --version").code!=0) throw std::runtime_error("C++ compiler required for regression");
  fs::path dir=temp_dir("colocated_cpp");
  {
    auto repo=Repo::init(dir,"colocated");
    std::string config=read_file(dir/".hs"/"config.toml");
#ifdef _WIN32
    std::string command=".\\check.exe {tests}";
#else
    std::string command="./check.exe {tests}";
#endif
    write_file(dir/".hs"/"config.toml",config+"\n[tests]\ncpp_tests = [\"test_*\"]\ncpp_build = \"g++ -std=c++17 family.cpp -o check.exe\"\ncpp = \""+command+"\"\n");
    repo=Repo::open(dir);
    store_test_code(*repo,"family.cpp","#include <string>\nint sum() { return 3; }\nvoid test_sum() { if(sum()!=3) throw 1; }\nint main(int argc,char** argv) { if(argc!=2 || std::string(argv[1])!=\"test_sum\") return 2; test_sum(); return 0; }\n");
    CHECK(is_test_def("family.cpp","family.cpp:test_sum",&repo->config()));
    CHECK(!is_test_def("family.py","family.py:test_sum",&repo->config()));
    CHECK(autolink_tests(*repo)>=1);
    auto report=verify(*repo,false);
    CHECK(report["status"]=="passed");
    CHECK(report["tests_run"].size()==1);
    CHECK(fs::exists(dir/".hs"/"verify"/"tree"/"check.exe"));
    Namespace ns=repo->work_ns();
    auto broken=replace_def(*repo,ns,"family.cpp:sum","int sum() { return 4; }\n","","failure must fail verify");
    CHECK(broken.ok);
    commit_edits(*repo,ns,{&broken});
    CHECK(verify(*repo,false)["status"]=="failed");
  }
  fs::remove_all(dir);
}


TEST(competing_local_updates) {
  // Two agents on one store. Each save writes the rows of what it changed, so
  // a save based on the state before the other's lands all the same; only the
  // same definition changed by both refuses the second.
  fs::path dir=temp_dir("competing");
  {
    auto a=Repo::init(dir,"competing");
    store_test_code(*a,"shared.py","def first():\n    return 1\ndef second():\n    return 2\n");
    commit(*a,"base");
    auto b=Repo::open(dir);
    a->set_agent("a"); b->set_agent("b");
    Namespace na=a->work_ns(),nb=b->work_ns();
    auto ea=replace_def(*a,na,"shared.py:first","def first():\n    return 10\n","","agent a");
    auto eb=replace_def(*b,nb,"shared.py:second","def second():\n    return 20\n","","agent b");
    CHECK(ea.ok && eb.ok);
    commit_edits(*a,na,{&ea});
    commit_edits(*b,nb,{&eb});  // read before a's save: its own row is untouched, so it is written
    auto c=Repo::open(dir);
    CHECK(render_entry(c->store(),c->work_ns().files.at("shared.py"))=="def first():\n    return 10\ndef second():\n    return 20\n");
    CHECK(a->work_ns_hash()==b->work_ns_hash());
    CHECK(work_rows_check(*c).empty());
    // Who wrote what is known per definition: each agent's commit takes its own.
    auto mine=commit_scope(*a);
    CHECK(mine.taken.size()==1 && mine.taken[0].name=="shared.py:first");
    CHECK(mine.left.size()==1 && mine.left[0].by=="b");
    // The same definition from the same state: the second writer is refused.
    na=a->work_ns(); nb=b->work_ns();
    ea=replace_def(*a,na,"shared.py:first","def first():\n    return 11\n","","agent a again");
    eb=replace_def(*b,nb,"shared.py:first","def first():\n    return 12\n","","agent b on a's definition");
    CHECK(ea.ok && eb.ok);
    commit_edits(*a,na,{&ea});
    bool refused=false;
    try {commit_edits(*b,nb,{&eb});} catch(const WriteRefused& e) {refused=e.reason=="original_changed";}
    CHECK(refused);
    CHECK(render_def(c->store(),resolve_name(*c,"shared.py:first").hash).find("return 11")!=std::string::npos);
    CHECK(work_rows_check(*c).empty());
  }
  fs::remove_all(dir);
}


#include <future>
#include <thread>
#include <chrono>

TEST(verification_waits_for_local_tree) {
  fs::path dir = temp_dir("verify_serial");
  {
    auto a = Repo::init(dir, "serial");
    store_test_code(*a, "tests/test_serial.py",
      "def test_serial():\n"
      "    import pathlib, time\n"
      "    marker = pathlib.Path('active')\n"
      "    with marker.open('x') as f:\n"
      "        f.write('running')\n"
      "    time.sleep(1)\n"
      "    marker.unlink()\n");
    auto b = Repo::open(dir);
    auto first = std::async(std::launch::async, [&] { return verify(*a, true); });
    for (int i = 0; i < 200 && !fs::exists(dir/".hs"/"verify"/"tree"/"active"); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    CHECK(fs::exists(dir/".hs"/"verify"/"tree"/"active"));
    auto second = std::async(std::launch::async, [&] { return verify(*b, true); });
    CHECK(second.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
    auto one = first.get(), two = second.get();
    if (one["status"] != "passed" || two["status"] != "passed")
      std::cerr << one.dump(2) << "\n" << two.dump(2) << "\n";
    CHECK(one["status"] == "passed" && two["status"] == "passed");
    CHECK(one["tests_run"].size() == 1 && two["tests_run"].size() == 1);
    CHECK(!fs::exists(dir/".hs"/"verify"/"tree"/"active"));
  }
  fs::remove_all(dir);
}


TEST(local_verify_before_server_push) {
  fs::path dir = temp_dir("local_then_server");
  {
    auto backend = make_sqlite_backend(to_generic(dir/"hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    struct ClearTransport { ~ClearTransport() { set_lock_transport_override(nullptr); } } clear_transport;
    auto a = Repo::init(dir/"a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    store_test_code(*a, "calc.py", "def add(a, b):\n    return a + b\n");
    store_test_code(*a, "tests/test_calc.py",
                    "from calc import add\ndef test_add():\n    assert add(2, 3) == 5\n");
    autolink_tests(*a);
    commit(*a, "initial");
    CHECK(verify(*a, true)["status"] == "passed");
    push(*a, hub);
    Repo* shared = backend->project("demo", false)->native_repo();
    Hash initial = *shared->head_commit();
    auto b = Repo::init(dir/"b", "demo");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    pull(*b, hub);
    IndexRow add = resolve_name(*a, "calc.py:add");
    acquire_lock(*a, add.lineage, add.qname);
    Request queued = make_request(*b, add.qname, "lock", "");
    CHECK(throws([&] { acquire_lock(*b, add.lineage, add.qname); }));
    // B is queued for it. A lock is never extended, so B waits at most what
    // is left on it. A verifies and pushes within that time.
    Stmt shorten(shared->store().db(), "UPDATE lock SET expires = ? WHERE target = ?");
    long long left = now_seconds()+200;
    shorten.bind(1, left).bind(2, add.lineage).run();
    current_locks(*a);  // A's copy follows the hub
    auto held = lock_on(*shared, add.lineage);
    CHECK(held && held->expires == left);
    CHECK(lock_on(*a, add.lineage)->expires == left);
    Namespace ns = a->work_ns();
    auto edit = replace_def(*a, ns, add.qname,
                            "def add(a, b):\n    return sum((a, b))\n", add.hash, "same arithmetic");
    CHECK(edit.ok);
    commit_edits(*a, ns, {&edit});
    McpServer local(*a);
    auto result = local.handle({{"jsonrpc","2.0"},{"id",1},{"method","tools/call"},
        {"params",{{"name","hs_commit"},{"arguments",{{"message","verified local workflow"},{"keep_locks",true}}}}}});
    CHECK(!result["result"].value("isError", false));
    CHECK(*shared->head_commit() == initial);
    CHECK(coordination(*b)->request(queued.id)->status != "granted");
    CHECK(throws([&] { push(*a, hub); }));
    auto verification = verify(*a, false);
    CHECK(verification["status"] == "passed" && verification["tests_run"].size() == 1);
    CHECK(*shared->head_commit() == initial);
    CHECK(read_file(a->hs_dir()/"verify"/"tree"/"calc.py").find("sum((a, b))") != std::string::npos);
    push(*a, hub);
    CHECK(*shared->head_commit() == *a->head_commit());
    CHECK(lock_on(*shared, add.lineage)->holder == "agent-a");
    release_lock(*a, add.lineage);
    CHECK(coordination(*b)->request(queued.id)->status == "granted");
    pull(*b, hub);
    CHECK(render_def(b->store(), resolve_name(*b, add.qname).hash).find("sum((a, b))") != std::string::npos);
    CHECK(lock_on(*b, add.lineage)->holder == "agent-b");
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST(commit_releases_unused_checkouts) {
  fs::path dir = temp_dir("unused_checkouts");
  {
    auto repo = Repo::init(dir, "unused");
    repo->set_agent("a");
    store_test_code(*repo, "a.py", "def one():\n    return 1\ndef two():\n    return 2\n");
    commit(*repo, "initial");
    auto one = resolve_name(*repo, "one"), two = resolve_name(*repo, "two");
    acquire_lock(*repo, one.lineage, one.qname);
    acquire_lock(*repo, two.lineage, two.qname);
    Namespace ns = repo->work_ns();
    auto edit = replace_def(*repo, ns, one.qname, "def one():\n    return 3\n", one.hash);
    commit_edits(*repo, ns, {&edit});
    commit_work(*repo, "keep checkouts", {}, true);
    CHECK(lock_on(*repo, one.lineage) && lock_on(*repo, two.lineage));
    ns = repo->work_ns();
    auto more = replace_def(*repo, ns, one.qname, "def one():\n    return 4\n", "");
    commit_edits(*repo, ns, {&more});
    commit_work(*repo, "done");
    CHECK(list_locks(*repo).empty());
  }
  fs::remove_all(dir);
}


#include "ops/editor.h"

TEST(editor_virtual_documents_and_diffs) {
  fs::path dir=temp_dir("editor_docs");
  {
    auto r=Repo::init(dir,"editor");
    r->set_agent("editor");
    store_test_code(*r,"calc.py","def one():\n    return 1\n\ndef two():\n    return 2\n");
    commit(*r,"initial");
    auto doc=editor_document(*r,"calc.py");
    CHECK(doc["regions"].size()==2);
    CHECK(doc["regions"][0]["start_line"]==0);
    auto region=doc["regions"][0];
    CHECK(!fs::exists(dir/"calc.py"));
    auto held=editor_checkout(*r,"calc.py",region["target"],"acquire");
    CHECK(held["key"].get<std::string>().rfind("lk_",0)==0 && held["expires_in_seconds"].get<long long>()>0);
    CHECK(held["original"]=="def one():\n    return 1\n" && held["hash"]==region["hash"]);
    std::string key=held["key"], original=held["original"];
    editor_save(*r,"calc.py",region["target"],key,original,"def one():\n    return 9\n","change one");
    auto old=editor_document(*r,"calc.py","head"), now=editor_document(*r,"calc.py");
    CHECK(old["code"].get<std::string>().find("return 1")!=std::string::npos);
    CHECK(now["code"].get<std::string>().find("return 9")!=std::string::npos);
    auto diff=diff_namespaces(r->store(),load_namespace(r->store(),r->head_ns_hash()),r->work_ns());
    CHECK(diff.defs.size()==1 && diff.defs[0].new_name=="calc.py:one");
    auto lines=diff_to_json(r->store(),diff,true).dump();
    CHECK(lines.find("return 9")!=std::string::npos && lines.find("return 1")!=std::string::npos);
    // The text it was based on is no longer the stored text: refused, nothing stored.
    std::string refusal;
    try { editor_save(*r,"calc.py",region["target"],key,original,"def one():\n    return 0\n","stale"); }
    catch (WriteRefused& e) { refusal=e.reason; }
    CHECK(refusal=="original_changed");
    CHECK(throws([&]{ editor_save(*r,"calc.py",region["target"],"lk_wrong","def one():\n    return 9\n","def one():\n    return 0\n","wrong key"); }));
    CHECK(editor_document(*r,"calc.py")["code"].get<std::string>().find("return 9")!=std::string::npos);
    CHECK(!fs::exists(dir/"calc.py"));
    CHECK(throws([&]{editor_document(*r,"../calc.py");}));
  }
  fs::remove_all(dir);
}

TEST(editor_fragments_and_blob_saves) {
  fs::path dir=temp_dir("editor_fragments");
  {
    auto r=Repo::init(dir,"fragments");
    store_test_code(*r,"a.py","def f():\n    return 1\n");
    Namespace ns=r->work_ns();
    auto trail=load_file(r->store(),ns.files.at("a.py").hash);
    auto d=load_def(r->store(),trail.parts[0].hash);
    Hash frag=put_frag(r->store(),Frag{"body-id","function body","    return 1\n"});
    d.parts={{Part::Text,"def f():\n",{}},{Part::Frag,"",frag}};
    trail.parts[0].hash=finish_def(r->store(),*language_by_name("python"),d);
    ns.files["a.py"]={"file",put_file(r->store(),trail)};
    r->set_work_ns(ns,"update","store a fragment");
    commit(*r,"fragment baseline");
    auto doc=editor_document(*r,"a.py");
    CHECK(doc["regions"].size()==2 && doc["regions"][1]["kind"]=="fragment");
    CHECK(doc["regions"][1]["start_line"]==1);
    CHECK(throws([&]{ editor_save(*r,"a.py","body-id","","    return 1\n","    return 3\n","no lock"); }));
    auto part=editor_checkout(*r,"a.py","body-id","acquire");
    CHECK(part["original"]=="    return 1\n" && part["hash"]==frag);
    editor_save(*r,"a.py","body-id",part["key"],part["original"],"    return 3\n","change the stored fragment",frag);
    CHECK(editor_document(*r,"a.py")["code"]=="def f():\n    return 3\n");
    auto diff=diff_namespaces(r->store(),load_namespace(r->store(),r->head_ns_hash()),r->work_ns());
    CHECK(diff.defs.size()==1 && diff.defs[0].kind=="changed");
    auto blob=put_blob_text(*r,"docs/example.md","","","stored directly\n","add docs");
    CHECK(editor_document(*r,"docs/example.md")["code"]=="stored directly\n");
    // Its creator holds the lock; a change needs that key and the stored text.
    std::string blob_key=blob["key"];
    CHECK(blob_key==lock_key(*lock_on(*r,"file:docs/example.md")));
    CHECK(throws([&]{put_blob_text(*r,"docs/example.md",blob_key,"","stale","wrong original");}));
    CHECK(throws([&]{put_blob_text(*r,"docs/example.md","","stored directly\n","keyless","no key");}));
    CHECK(editor_document(*r,"docs/example.md")["code"]=="stored directly\n");
    put_blob_text(*r,"docs/example.md",blob_key,"stored directly\n","updated in store\n","update docs");
    CHECK(editor_document(*r,"docs/example.md")["code"]=="updated in store\n");
    CHECK(!fs::exists(dir/"docs"/"example.md"));
    CHECK(throws([&]{put_blob_text(*r,"a.py","","","whole file replacement","wrong workflow");}));
    CHECK(throws([&]{put_blob_text(*r,".hs/config.toml","","","unsafe","not source");}));
  }
  fs::remove_all(dir);
}

TEST(editor_waiting_list_order) {
  fs::path dir=temp_dir("editor_queue");
  {
    auto r=Repo::init(dir,"queue");
    store_test_code(*r,"a.py","def f():\n    return 1\n");
    auto region=editor_document(*r,"a.py")["regions"][0];
    std::string target=region["target"];
    r->set_agent("holder");
    editor_checkout(*r,"a.py",target,"acquire");
    r->set_agent("first-waiter");
    editor_checkout(*r,"a.py",target,"queue");
    r->set_agent("urgent-waiter");
    WorkItem w; w.id="urgent"; w.kind="bug"; w.title="urgent correction";
    start_work(*r,w);
    editor_checkout(*r,"a.py",target,"queue");
    auto queues=checkout_queues(*r,target);
    CHECK(queues.size()==1 && queues[0]["holder"]=="holder");
    CHECK(queues[0]["waiting"].size()==2);
    CHECK(queues[0]["waiting"][0]["requester"]=="urgent-waiter");
    CHECK(queues[0]["waiting"][1]["requester"]=="first-waiter");
    CHECK(queues[0]["waiting"][1]["position"]==2);
    r->set_agent("holder");
    editor_checkout(*r,"a.py",target,"release");
    CHECK(checkout_queues(*r,target)[0]["holder"]=="urgent-waiter");
    r->set_agent("urgent-waiter");
    auto events=inbox(*r,true);
    bool granted=false;
    for (auto& e:events) granted=granted || e.kind=="lock_granted";
    CHECK(granted);
  }
  fs::remove_all(dir);
}


#include "core/diagnostics.h"
TEST(diagnostic_traces_and_redaction) {
  fs::path dir=temp_dir("diagnostics");
  {
    OperationLog parent(dir,"outer",{{"code","PRIVATE_SOURCE"},{"api_key","PRIVATE_KEY"}},"trace-test");
    {OperationLog child({},"inner");child.error("Bearer PRIVATE_TOKEN password=PRIVATE_PASSWORD");}
    log_event({},"detail",{{"arguments",{{"code","PRIVATE_ARGUMENTS"}}}});
  }
  auto entries=recent_logs(dir,50);
  CHECK(entries.size()==5);
  std::string serialized=entries.dump();
  CHECK(serialized.find("PRIVATE_")==std::string::npos);
  CHECK(entries[0]["trace_id"]=="trace-test");
  bool error=false, linked=false, completed=false;
  for(auto& e:entries) {
    CHECK(e["trace_id"]=="trace-test");
    if(e["event"]=="inner.end") {
      error=e["outcome"]=="error" && e.contains("duration_ms");
      linked=e["parent_span_id"]==entries[0]["span_id"];
    }
    if(e["event"]=="outer.end")completed=e["outcome"]=="ok";
  }
  CHECK(error && linked && completed);
  CHECK(current_trace_id().empty());
  {
    auto repo=Repo::init(dir/"store","diagnostics");
    McpServer server(*repo);
    auto response=server.handle({{"jsonrpc","2.0"},{"id",1},{"method","tools/call"},
      {"params",{{"name","hs_view"},{"arguments",{{"name","missing"}}},{"_meta",{{"hashstash/trace","client-trace"}}}}}});
    CHECK(response["result"]["isError"]==true);
    bool failed=false;
    for(auto& e:recent_logs(repo->hs_dir()/"logs"))
      if(e["event"]=="mcp.call.end")failed=e["trace_id"]=="client-trace"&&e["outcome"]=="error"&&e.contains("error");
    CHECK(failed);
  }
  // An unwritable log destination must never break a store operation.
  write_file(dir/"not-a-directory","x");
  {OperationLog ignored(dir/"not-a-directory","unwritable");ignored.error("expected");}
  fs::remove_all(dir);
}


TEST(publish_mirror_parity) {
  fs::path dir=temp_dir("publish_mirror");
  {
    fs::create_directories(dir/"primary.git");fs::create_directories(dir/"mirror.git");
    CHECK(run_command(dir/"primary.git","git init -q --bare").code==0);
    CHECK(run_command(dir/"mirror.git","git init -q --bare").code==0);
    auto r=Repo::init(dir/"store","mirror");
    put_blob_text(*r,".gitignore","","","README.md\n","stored export policy uses explicit namespace rules");
    put_blob_text(*r,".gitattributes","","","*.txt text eol=crlf\n","prove filters do not alter exports");
    put_blob_text(*r,"README.md","","","included despite gitignore\n","store owns the source manifest");
    put_blob_text(*r,"sample.txt","","","raw LF bytes\n","exact bytes");
    commit(*r,"baseline");
    std::string config=read_file(r->hs_dir()/"config.toml")+
      "\n[publish]\ngit_dir = \""+to_generic(dir/"out")+"\"\nremote = \""+to_generic(dir/"primary.git")+
      "\"\nmirror_remote = \""+to_generic(dir/"mirror.git")+"\"\nbranch = \"nightly\"\nalias_branches = [\"main\"]\n";
    write_file(r->hs_dir()/"config.toml",config);r=Repo::open(r->root());
    auto result=publish(*r);
    CHECK(result["parity_verified"]==true && result["destinations"].size()==2);
    auto primary=run_command(dir/"primary.git","git rev-parse refs/heads/main").output;
    CHECK(primary==run_command(dir/"mirror.git","git rev-parse refs/heads/main").output);
    CHECK(primary==run_command(dir/"primary.git","git rev-parse refs/heads/nightly").output);
    CHECK(run_command(dir/"primary.git","git show main:README.md").output=="included despite gitignore\n");
    CHECK(run_command(dir/"primary.git","git show main:sample.txt").output=="raw LF bytes\n");
    write_file(dir/"out"/"untracked-secret.txt","must not be published");
    auto again=publish(*r);
    CHECK(!again.contains("git_commit"));
    CHECK(run_command(dir/"primary.git","git ls-tree -r --name-only main").output.find("untracked-secret")==std::string::npos);
    // A second repository can drift independently. Detect it before publishing
    // the next source commit to either destination; never overwrite its history.
    CHECK(run_command(dir,"git clone -q "+shell_quote(to_generic(dir/"mirror.git"))+" "+shell_quote(to_generic(dir/"drift"))).code==0);
    CHECK(run_command(dir/"drift","git checkout -q main").code==0);
    CHECK(run_command(dir/"drift","git -c user.name=test -c user.email=test@localhost commit -q --allow-empty -m external-change").code==0);
    CHECK(run_command(dir/"drift","git push -q origin main").code==0);
    auto doc=editor_document(*r,"sample.txt");
    put_blob_text(*r,"sample.txt",lock_key(acquire_lock(*r,"file:sample.txt","sample.txt")),doc["code"],"next version\n","new source");
    commit(*r,"next version");
    CHECK(throws([&]{publish(*r);}));
    CHECK(primary==run_command(dir/"primary.git","git rev-parse refs/heads/main").output);
    CHECK(r->store().ref("publish/"+r->branch()).value_or("")!=*r->head_commit());
  }
  std::error_code ec;fs::remove_all(dir,ec);
}


TEST(overlapping_checkout_waits_and_grants) {
  fs::path dir=temp_dir("overlap");
  {
    auto r=Repo::init(dir,"overlap");
    store_test_code(*r,"a.py","def f():\n    return 1\n");
    Namespace ns=r->work_ns();
    auto trail=load_file(r->store(),ns.files.at("a.py").hash);
    auto def=load_def(r->store(),trail.parts[0].hash);
    Hash fragment=put_frag(r->store(),Frag{"nested-fragment","body","    return 1\n"});
    def.parts={{Part::Text,"def f():\n",{}},{Part::Frag,"",fragment}};
    trail.parts[0].hash=finish_def(r->store(),*language_by_name("python"),def);
    ns.files["a.py"]={"file",put_file(r->store(),trail)};r->set_work_ns(ns,"update","fragment");
    auto parent=editor_document(*r,"a.py")["regions"][0]["target"].get<std::string>();
    r->set_agent("parent-owner");editor_checkout(*r,"a.py",parent,"acquire");
    r->set_agent("fragment-waiter");
    CHECK(throws([&]{editor_checkout(*r,"a.py","nested-fragment","acquire");}));
    auto queued=editor_checkout(*r,"a.py","nested-fragment","queue");
    CHECK(checkout_queues(*r,"nested-fragment")[0]["holder"]=="parent-owner");
    r->set_agent("parent-owner");editor_checkout(*r,"a.py",parent,"release");
    CHECK(coordination(*r)->request(queued["id"])->status=="granted");
    CHECK(lock_on(*r,"nested-fragment")->holder=="fragment-waiter");
    r->set_agent("whole-waiter");
    CHECK(throws([&]{editor_checkout(*r,"a.py",parent,"acquire");}));
    auto whole=editor_checkout(*r,"a.py",parent,"queue");
    // A lease expiry also unblocks queued overlapping regions.
    r->store().exec("UPDATE lock SET expires=0 WHERE target='nested-fragment'");
    auto locks=coordination(*r)->locks();
    CHECK(coordination(*r)->request(whole["id"])->status=="granted");
    CHECK(lock_on(*r,parent)->holder=="whole-waiter");
    // The shared coordinator rejects overlapping IDs atomically too.
    LockRec conflict{"new-id","a.py:f#different","other","",now_seconds(),now_seconds()+600};
    CHECK(coordination(*r)->acquire(conflict).has_value());
    CHECK(!checkout_names_overlap("a.py:f","a.py:f2"));
  }
  fs::remove_all(dir);
}


TEST(mcp_import_file_payload_roundtrip_and_guards) {
  fs::path dir = temp_dir("mcp_import_file");
  {
    auto r = Repo::init(dir,"mcp-import");
    r->set_agent("importer");
    McpServer mcp(*r);
    auto invoke = [&](const json& args) {
      return mcp.handle({{"jsonrpc","2.0"},{"id",1},{"method","tools/call"},
                        {"params",{{"name","hs_import_file"},{"arguments",args}}}})["result"];
    };
    json args = {{"file","calc.py"},{"base",""},{"encoding","utf8"},
                 {"content","def add(a, b):\n    return a + b\n"},{"reason","external source import"}};
    auto response = invoke(args);
    CHECK(!response["isError"].get<bool>());
    auto stored = json::parse(response["content"][0]["text"].get<std::string>());
    CHECK(stored["kind"] == "file");
    CHECK(editor_document(*r,"calc.py")["code"] == args["content"]);
    CHECK(resolve_name(*r,"calc.py:add").kind == "function");
    CHECK(!fs::exists(dir/"calc.py"));
    Hash before = r->work_ns_hash();
    args["content"] = "def add(a, b):\n    return 0\n";
    CHECK(invoke(args)["isError"].get<bool>());
    CHECK(r->work_ns_hash() == before);
    args["base"] = stored["hash"];
    r->set_agent("other");
    CHECK(invoke(args)["isError"].get<bool>());
    r->set_agent("importer");
    CHECK(!invoke(args)["isError"].get<bool>());
    CHECK(editor_document(*r,"calc.py")["code"] == args["content"]);
    std::string binary("A\0B\xff",4);
    json blob = {{"file","data/sample.bin"},{"base",""},{"encoding","base64"},
                 {"content",base64_encode(binary)},{"reason","preserve binary artifact"}};
    CHECK(!invoke(blob)["isError"].get<bool>());
    auto entry=r->work_ns().files.at("data/sample.bin");
    CHECK(entry.kind=="blob" && r->store().must_get(entry.hash).body==binary);
    before=r->work_ns_hash();blob["file"]="data/bad.bin";blob["content"]="@@bad@@";
    CHECK(invoke(blob)["isError"].get<bool>());CHECK(r->work_ns_hash()==before);
    blob["content"]="";blob["file"]="../escape.bin";
    CHECK(invoke(blob)["isError"].get<bool>());
    blob["file"]=".hs/config.toml";CHECK(invoke(blob)["isError"].get<bool>());
    blob["file"]="empty.bin";blob["reason"]="";CHECK(invoke(blob)["isError"].get<bool>());
    blob["reason"]="empty file";CHECK(!invoke(blob)["isError"].get<bool>());
    CHECK(r->store().must_get(r->work_ns().files.at("empty.bin").hash).body.empty());
    bool listed=false;for(auto& tool:McpServer::tool_list())if(tool["name"]=="hs_import_file")listed=true;
    CHECK(listed);
  }
  fs::remove_all(dir);
}


TEST(diff_json_preserves_legacy_source_bytes) {
  fs::path dir = temp_dir("legacy_diff");
  {
    auto r = Repo::init(dir,"legacy-diff");
    r->set_agent("legacy-review");
    Namespace empty = r->work_ns();
    std::string bytes = "# module "; bytes += char(0x96);
    bytes += "\ndef calc():\n    # legacy "; bytes += char(0x96);
    bytes += " literal \\x96\n    return 1\n";
    import_file_payload(*r,"legacy.py","",base64_encode(bytes),"base64","external bytes");
    Namespace added = r->work_ns();
    auto entry = added.files.at("legacy.py");
    auto check = [&](const Namespace& a, const Namespace& b) {
      auto d = diff_namespaces(r->store(),a,b);
      auto j = diff_to_json(r->store(),d,true);
      CHECK(json::parse(j.dump()) == j);
      size_t encoded = 0;
      for (size_t i=0;i<d.defs.size();++i) {
        auto [before,after] = change_texts(r->store(),d.defs[i]);
        auto kind = d.defs[i].kind;
        std::string key = kind=="added" ? "text" : kind=="removed" ? "removed_text" : "diff";
        std::string expected = kind=="added" ? after : kind=="removed" ? before : unified_diff(before,after);
        auto& row = j["definitions"][i];
        if (!is_utf8(expected)) {
          ++encoded;
          CHECK(row[key+"_encoding"] == "escaped-bytes");
          CHECK(base64_decode(row[key+"_base64"].get<std::string>()) == expected);
          CHECK(row[key].get<std::string>().find("\\x96") != std::string::npos);
          CHECK(row[key].get<std::string>().find("\\\\x96") != std::string::npos);
        }
      }
      for (size_t i=0;i<d.module_changes.size();++i) {
        auto [before,after] = change_texts(r->store(),d.module_changes[i]);
        auto kind = d.module_changes[i].kind;
        std::string key = kind=="added" ? "text" : kind=="removed" ? "removed_text" : "diff";
        std::string expected = kind=="added" ? after : kind=="removed" ? before : unified_diff(before,after);
        auto& row = j["module_code"][i];
        if (!is_utf8(expected)) {
          ++encoded;
          CHECK(row[key+"_encoding"] == "escaped-bytes");
          CHECK(base64_decode(row[key+"_base64"].get<std::string>()) == expected);
        }
      }
      CHECK(encoded > 0);
      auto capped = json::parse(diff_to_json(r->store(),d,true,1).dump());
      if (d.defs.size()+d.module_changes.size()>1) CHECK(capped.contains("truncated"));
    };
    check(empty,added);
    std::string changed = bytes; changed.replace(changed.find("return 1"),8,"return 2");
    import_file_payload(*r,"legacy.py",entry.hash,base64_encode(changed),"base64","updated external bytes");
    Namespace updated = r->work_ns();
    check(added,updated);
    check(updated,empty);
    McpServer mcp(*r);
    auto response = mcp.handle({{"jsonrpc","2.0"},{"id",1},{"method","tools/call"},
      {"params",{{"name","hs_diff"},{"arguments",json::object()}}}})["result"];
    CHECK(!response["isError"].get<bool>());
    CHECK(json::parse(response["content"][0]["text"].get<std::string>()).contains("definitions"));
    fs::path rendered = dir/"rendered";
    render_to(*r,rendered);
    CHECK(read_file(rendered/"legacy.py") == changed);
    CHECK(added.files.at("legacy.py").hash == entry.hash);
  }
  fs::remove_all(dir);
}


TEST(diff_json_keeps_utf8_and_binary_summary) {
  fs::path dir = temp_dir("diff_encoding");
  {
    auto r=Repo::init(dir,"diff-encoding");
    r->set_agent("encoding-test");
    Namespace empty=r->work_ns();
    std::string unicode="Greek: \xce\xb1; literal \\x96\n";
    put_blob_text(*r,"unicode.txt","","",unicode,"valid UTF8");
    auto j=diff_to_json(r->store(),diff_namespaces(r->store(),empty,r->work_ns()),true);
    CHECK(j["module_code"][0]["text"]==unicode);
    CHECK(!j["module_code"][0].contains("text_encoding"));
    CHECK(json::parse(j.dump())==j);
    std::string nul("A\0B",3);
    import_file_payload(*r,"nul.txt","",base64_encode(nul),"base64","NUL bytes");
    j=diff_to_json(r->store(),diff_namespaces(r->store(),empty,r->work_ns()),true);
    CHECK(json::parse(j.dump())==j);
    bool found=false;
    for(auto& row:j["module_code"]) if(row["file"]=="nul.txt") {
      found=true;
      CHECK(!row.contains("text_encoding"));
      CHECK(row["text"]=="(binary file, 3 bytes)\n");
      CHECK(r->store().must_get(r->work_ns().files.at("nul.txt").hash).body==nul);
    }
    CHECK(found);
  }
  fs::remove_all(dir);
}


TEST(mcp_batch_import_roundtrip) {
  fs::path dir = temp_dir("mcp_batch_roundtrip");
  {
    auto r = Repo::init(dir, "batch-import"); r->set_agent("batch-importer");
    McpServer mcp(*r);
    std::string source="def sample(x):\n    return x + 1\n", binary("A\0B\xff",4);
    json files=json::array({
      {{"file","calc.py"},{"base",""},{"content",source},{"encoding","utf8"}},
      {{"file","frames/one.bin"},{"base",""},{"content",base64_encode(binary)},{"encoding","base64"}},
      {{"file","notes.txt"},{"base",""},{"content","one\ntwo\n"},{"encoding","utf8"}}});
    auto invoke=[&](const json& payload) { return mcp.handle({{"jsonrpc","2.0"},{"id",1},{"method","tools/call"},
      {"params",{{"name","hs_import_files"},{"arguments",{{"files",payload},{"reason","external batch"}}}}}})["result"]; };
    auto count=history(*r,100).size(); auto response=invoke(files);
    CHECK(!response["isError"].get<bool>());
    auto receipt=json::parse(response["content"][0]["text"].get<std::string>());
    CHECK(receipt["count"]==3 && receipt["bytes"]==source.size()+binary.size()+8);
    CHECK(history(*r,100).size()==count+1);
    CHECK(receipt["namespace"]==r->work_ns_hash());
    CHECK(resolve_name(*r,"calc.py:sample").kind=="function");
    CHECK(editor_document(*r,"calc.py")["code"]==source);
    for(const auto& row:receipt["files"]) CHECK(r->work_ns().files.at(row["file"].get<std::string>()).hash==row["hash"].get<std::string>());
    render_to(*r,dir/"rendered");
    CHECK(read_file(dir/"rendered/frames/one.bin")==binary);
    CHECK(read_file(dir/"rendered/calc.py")==source);
    CHECK(!fs::exists(dir/"calc.py"));
    Hash before=r->work_ns_hash(); CHECK(invoke(files)["isError"].get<bool>()); CHECK(r->work_ns_hash()==before);
    files[0]["base"]=r->work_ns().files.at("calc.py").hash; files[0]["content"]="def sample(x):\n    return x + 2\n";
    CHECK(!invoke(json::array({files[0]}))["isError"].get<bool>());
    CHECK(editor_document(*r,"calc.py")["code"]==files[0]["content"]);
    bool listed=false;for(const auto& t:McpServer::tool_list()) if(t["name"]=="hs_import_files")listed=true;
    CHECK(listed);
  }
  if(fs::weakly_canonical(dir).parent_path()!=fs::weakly_canonical(fs::temp_directory_path()) || !starts_with(to_generic(dir.filename()),"hs_test_mcp_batch_")) throw std::runtime_error("unsafe test cleanup");
  fs::remove_all(dir);
}

TEST(mcp_batch_import_invalid_inputs_are_atomic) {
  fs::path dir=temp_dir("mcp_batch_guards");
  {
    auto r=Repo::init(dir,"batch-guards");r->set_agent("importer");
    json valid={{"file","first.bin"},{"base",""},{"content","AQI="},{"encoding","base64"}};
    Hash before=r->work_ns_hash();auto count=history(*r,100).size();
    auto reject=[&](const json& files) {
      bool threw=false;try { import_files_payload(*r,files,"guard control"); } catch(const std::exception&) { threw=true; }
      CHECK(threw);CHECK(r->work_ns_hash()==before);CHECK(history(*r,100).size()==count);CHECK(list_locks(*r).empty());
    };
    reject(json::array());reject(json::object());reject(json::array({valid,valid}));
    for(const std::string& file:{"../escape",".hs/state","a//b","a/","C:/outside","./a","/absolute","a\\b"}) {
      json bad=valid;bad["file"]=file;reject(json::array({valid,bad}));
    }
    for(const std::string& content:{"%%%","A===","AQI=\n","AR=="}) {
      json bad=valid;bad["file"]="last.bin";bad["content"]=content;reject(json::array({valid,bad}));
    }
    json bad=valid;bad["file"]="last.bin";bad["base"]="stale";reject(json::array({valid,bad}));
    bad["base"]="";bad["encoding"]="unknown";reject(json::array({valid,bad}));
    bad["encoding"]="base64";bad["content"]=42;reject(json::array({valid,bad}));
    bad=valid;bad["file"]="first.bin/child";reject(json::array({valid,bad}));
    json many=json::array();for(int i=0;i<1001;++i){bad=valid;bad["file"]="f"+std::to_string(i);many.push_back(bad);}reject(many);
    bool threw=false;try{import_files_payload(*r,json::array({valid}),"");}catch(const std::exception&){threw=true;}CHECK(threw);
    CHECK(r->work_ns_hash()==before);
  }
  if(fs::weakly_canonical(dir).parent_path()!=fs::weakly_canonical(fs::temp_directory_path()) || !starts_with(to_generic(dir.filename()),"hs_test_mcp_batch_")) throw std::runtime_error("unsafe test cleanup");
  fs::remove_all(dir);
}

TEST(mcp_batch_import_lock_rollback) {
  fs::path dir=temp_dir("mcp_batch_locks");
  {
    auto r=Repo::init(dir,"batch-locks");r->set_agent("importer");
    put_blob_text(*r,"a_owned.txt","","","old","initial owned artifact");
    r->set_agent("other");put_blob_text(*r,"z_locked.txt","","","other","other-owned artifact");
    auto ns=r->work_ns();r->set_agent("importer");
    json files=json::array({
      {{"file","a_owned.txt"},{"base",ns.files.at("a_owned.txt").hash},{"content","new"},{"encoding","utf8"}},
      {{"file","b_new.txt"},{"base",""},{"content","new"},{"encoding","utf8"}},
      {{"file","z_locked.txt"},{"base",ns.files.at("z_locked.txt").hash},{"content","new"},{"encoding","utf8"}}});
    Hash before=r->work_ns_hash();bool threw=false;
    try{import_files_payload(*r,files,"conflicting batch");}catch(const LockedError&){threw=true;}
    CHECK(threw);CHECK(r->work_ns_hash()==before);CHECK(!lock_on(*r,"file:b_new.txt"));
    CHECK(lock_on(*r,"file:a_owned.txt")->holder=="importer");CHECK(lock_on(*r,"file:z_locked.txt")->holder=="other");
    CHECK(r->store().must_get(r->work_ns().files.at("a_owned.txt").hash).body=="old");
    r->set_agent("other");release_lock(*r,"file:z_locked.txt");r->set_agent("importer");
    CHECK(import_files_payload(*r,files,"retry after release")["count"]==3);
    CHECK(r->store().must_get(r->work_ns().files.at("z_locked.txt").hash).body=="new");
    json collision=json::array({{{"file","a_owned.txt/child"},{"base",""},{"content","x"},{"encoding","utf8"}}});
    before=r->work_ns_hash();threw=false;
    try{import_files_payload(*r,collision,"stored path collision");}catch(const std::exception&){threw=true;}
    CHECK(threw);CHECK(r->work_ns_hash()==before);
  }
  if(fs::weakly_canonical(dir).parent_path()!=fs::weakly_canonical(fs::temp_directory_path()) || !starts_with(to_generic(dir.filename()),"hs_test_mcp_batch_")) throw std::runtime_error("unsafe test cleanup");
  fs::remove_all(dir);
}

TEST(mcp_batch_import_capacity_and_single_history_step) {
  fs::path dir=temp_dir("mcp_batch_capacity");
  {
    auto r=Repo::init(dir,"batch-capacity");r->set_agent("importer");
    json files=json::array();
    for(int i=0;i<1000;++i)files.push_back({{"file","frames/f"+std::to_string(i)+".bin"},{"base",""},{"content","sample"},{"encoding","utf8"}});
    auto count=history(*r,100).size();auto result=import_files_payload(*r,files,"1000-frame capacity");
    CHECK(result["count"]==1000 && result["bytes"]==6000);CHECK(history(*r,100).size()==count+1);
    CHECK(r->work_ns().files.size()==1000);
    constexpr size_t limit=64ull*1024*1024;
    json big=json::array({{{"file","large.bin"},{"base",""},{"content",std::string(limit,'a')},{"encoding","utf8"}}});
    Hash before=r->work_ns_hash();
    big.push_back({{"file","overflow.bin"},{"base",""},{"content","x"},{"encoding","utf8"}});
    bool threw=false;try{import_files_payload(*r,big,"aggregate overflow");}catch(const std::exception&){threw=true;}
    CHECK(threw);CHECK(r->work_ns_hash()==before);CHECK(!lock_on(*r,"file:large.bin"));
    big.erase(1);count=history(*r,100).size();result=import_files_payload(*r,big,"exact64MiB boundary");
    CHECK(result["bytes"]==limit);CHECK(history(*r,100).size()==count+1);
    CHECK(r->store().must_get(r->work_ns().files.at("large.bin").hash).body.size()==limit);
  }
  if(fs::weakly_canonical(dir).parent_path()!=fs::weakly_canonical(fs::temp_directory_path()) || !starts_with(to_generic(dir.filename()),"hs_test_mcp_batch_")) throw std::runtime_error("unsafe test cleanup");
  fs::remove_all(dir);
}

// ---- writing under a lock: key, original text, queue and delay ---------------

namespace {
// One MCP tool call: {"error": bool, "text": what the agent reads, "json": the result}.
struct ToolAnswer {
  bool error = false;
  std::string text;
  json value;
  bool says(const std::string& part) const { return text.find(part) != std::string::npos; }
};
ToolAnswer tool_call(McpServer& mcp, const std::string& tool, const json& args) {
  json res = mcp.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                         {"params", {{"name", tool}, {"arguments", args}}}})["result"];
  ToolAnswer a;
  a.error = res["isError"].get<bool>();
  a.text = res["content"][0]["text"].get<std::string>();
  if (!a.error) a.value = json::parse(a.text);
  return a;
}
// The lock as it would be a while after it was taken (keys depend on the time
// a lock was taken, which has one-second resolution).
void age_lock(Repo& r, const std::string& target, int seconds) {
  Stmt st(r.store().db(), "UPDATE lock SET acquired = acquired - ? WHERE target = ?");
  st.bind(1, (long long)seconds).bind(2, target).run();
}
// A lock as queue_for_lock is given it.
LockInfo from_offer(const LockInfo& l) { return l; }
void expire_lock(Repo& r, const std::string& target) {
  Stmt st(r.store().db(), "UPDATE lock SET expires = 1 WHERE target = ?");
  st.bind(1, target).run();
}
}  // namespace

TEST(write_needs_lock_key_and_original_text) {
  fs::path dir = temp_dir("lock_keys");
  {
    auto r = Repo::init(dir, "keys");
    r->set_agent("alice");
    store_test_code(*r, "calc.py", "def one():\n    return 1\n\ndef two():\n    return 2\n");
    commit(*r, "initial");
    McpServer mcp(*r);
    std::string one = "def one():\n    return 1\n", nine = "def one():\n    return 9\n";
    std::string target = resolve_name(*r, "one").lineage;

    // No key, no write: the answer says what a write needs.
    auto bare = tool_call(mcp, "hs_edit_def", {{"name", "one"}, {"code", nine}, {"reason", "no lock"}});
    CHECK(bare.error && bare.says("missing argument: key") && bare.says("hs_lock"));
    auto unlocked = tool_call(mcp, "hs_edit_def", {{"name", "one"}, {"key", "lk_made_up"}, {"original", one}, {"code", nine}, {"reason", "no lock"}});
    CHECK(unlocked.error && unlocked.says("you do not hold a lock on calc.py:one"));

    // Locking gives the key, how long the lock lasts, and the original text.
    auto locked = tool_call(mcp, "hs_lock", {{"names", {"one"}}});
    CHECK(!locked.error && locked.value[0]["locked"] == "calc.py:one");
    std::string key = locked.value[0]["key"];
    long long lasts = locked.value[0]["expires_in_seconds"];
    CHECK(key.rfind("lk_", 0) == 0 && lasts > 290 && lasts <= 300);
    CHECK(locked.value[0]["original"] == one);
    CHECK(locked.value[0]["next"].get<std::string>().find("You hold this lock for") != std::string::npos);
    CHECK(locked.value[0]["next"].get<std::string>().find("within that time") != std::string::npos);
    // Locking again changes nothing: the same key, the same end.
    auto relock = tool_call(mcp, "hs_lock", {{"names", {"one"}}});
    CHECK(relock.value[0]["key"] == key && relock.value[0]["until"] == locked.value[0]["until"]);
    CHECK(relock.value[0]["expires_in_seconds"].get<long long>() <= lasts && !relock.value[0].contains("renewable"));

    // The wrong key, or text that is not the stored text: refused, nothing stored.
    auto wrong_key = tool_call(mcp, "hs_edit_def", {{"name", "one"}, {"key", "lk_made_up"}, {"original", one}, {"code", nine}, {"reason", "x"}});
    CHECK(wrong_key.error && wrong_key.says("not the key of the lock you hold"));
    auto wrong_text = tool_call(mcp, "hs_edit_def", {{"name", "one"}, {"key", key}, {"original", "def one():\n    return 5\n"}, {"code", nine}, {"reason", "x"}});
    CHECK(wrong_text.error && wrong_text.says("is not the text stored now") && wrong_text.says("no longer valid"));
    CHECK(wrong_text.says("treat the lock as expired") && wrong_text.says("merge") && wrong_text.says("must be preserved"));
    CHECK(render_def(r->store(), resolve_name(*r, "one").hash) == one);

    // Key, original and new text: stored. Line endings and indentation of the original do not matter.
    auto stored = tool_call(mcp, "hs_edit_def", {{"name", "one"}, {"key", key}, {"original", "  def one():\r\n      return 1\r\n"}, {"code", nine}, {"reason", "nine"}});
    CHECK(!stored.error && stored.value["stored"].size() == 1);
    CHECK(render_def(r->store(), resolve_name(*r, "one").hash) == nine);
    // The same write again is based on text that is gone.
    auto again = tool_call(mcp, "hs_edit_def", {{"name", "one"}, {"key", key}, {"original", one}, {"code", "def one():\n    return 7\n"}, {"reason", "x"}});
    CHECK(again.error && again.says("is not the text stored now"));
    CHECK(tool_call(mcp, "hs_lock", {{"names", {"one"}}}).value[0]["original"] == nine);

    // The lock runs out: its key stops working, and a new lock has a new key.
    age_lock(*r, target, 120);
    std::string old_key = lock_key(*lock_on(*r, target));
    expire_lock(*r, target);
    auto expired = tool_call(mcp, "hs_edit_def", {{"name", "one"}, {"key", old_key}, {"original", nine}, {"code", one}, {"reason", "x"}});
    CHECK(expired.error && expired.says("you do not hold a lock") && expired.says("lock calc.py:one again"));
    auto relocked = tool_call(mcp, "hs_lock", {{"names", {"one"}}});
    CHECK(relocked.value[0]["key"] != old_key);
    auto stale = tool_call(mcp, "hs_edit_def", {{"name", "one"}, {"key", old_key}, {"original", nine}, {"code", one}, {"reason", "x"}});
    CHECK(stale.error && stale.says("from an earlier lock"));
    CHECK(render_def(r->store(), resolve_name(*r, "one").hash) == nine);

    // Deleting is a write too.
    CHECK(tool_call(mcp, "hs_delete_def", {{"name", "one"}}).error);
    CHECK(tool_call(mcp, "hs_delete_def", {{"name", "one"}, {"key", relocked.value[0]["key"]}, {"original", one}}).error);
    CHECK(!tool_call(mcp, "hs_delete_def", {{"name", "one"}, {"key", relocked.value[0]["key"]}, {"original", nine}}).error);
    CHECK(throws([&] { resolve_name(*r, "one"); }));

    // Files that are not parsed source: created with an empty original, changed under the file's lock.
    auto made = tool_call(mcp, "hs_write_blob", {{"file", "docs/notes.md"}, {"original", ""}, {"code", "first\n"}, {"reason", "notes"}});
    CHECK(!made.error && made.value["key"].get<std::string>().rfind("lk_", 0) == 0);
    CHECK(tool_call(mcp, "hs_write_blob", {{"file", "docs/notes.md"}, {"original", "first\n"}, {"code", "second\n"}, {"reason", "x"}}).error);
    auto file_lock = tool_call(mcp, "hs_lock", {{"names", {"file:docs/notes.md"}}});
    CHECK(file_lock.value[0]["original"] == "first\n" && file_lock.value[0]["key"] == made.value["key"]);
    CHECK(tool_call(mcp, "hs_write_blob", {{"file", "docs/notes.md"}, {"key", made.value["key"]}, {"original", "other\n"}, {"code", "second\n"}, {"reason", "x"}}).error);
    CHECK(!tool_call(mcp, "hs_write_blob", {{"file", "docs/notes.md"}, {"key", made.value["key"]}, {"original", "first\n"}, {"code", "second\n"}, {"reason", "second"}}).error);
    CHECK(editor_document(*r, "docs/notes.md")["code"] == "second\n");
  }
  fs::remove_all(dir);
}

TEST(locked_by_another_agent_queues_and_delays) {
  fs::path dir = temp_dir("lock_queue");
  {
    auto r = Repo::init(dir, "queue");
    r->set_agent("alice");
    store_test_code(*r, "calc.py", "def two():\n    return 2\n");
    commit(*r, "initial");
    McpServer mcp(*r);
    std::string two = "def two():\n    return 2\n";
    IndexRow row = resolve_name(*r, "two");

    r->set_agent("bob");
    LockInfo bobs = acquire_lock(*r, row.lineage, row.qname);

    // A write under someone else's lock: told to lock again, which queues, and
    // to look again soon - not to sit out what is left on the lock.
    r->set_agent("alice");
    auto write = tool_call(mcp, "hs_edit_def", {{"name", "two"}, {"key", lock_key(bobs)}, {"original", two}, {"code", "def two():\n    return 3\n"}, {"reason", "x"}});
    CHECK(write.error && write.says("locked by bob") && write.says("hs delay --retest-in 30 ") && write.says("puts you in the queue"));
    try {
      require_lock_key(*r, row.lineage, row.qname, lock_key(bobs));
      CHECK(false);
    } catch (WriteRefused& e) {
      CHECK(e.reason == "locked" && e.wait_seconds == 30);
    }
    CHECK(render_def(r->store(), row.hash) == two);

    // Locking it: in the queue, with the wait and the delay command to run.
    auto first = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(!first.error && first.value[0]["locked"] == false && first.value[0]["queued"] == true);
    CHECK(first.value[0]["locked_by"] == "bob" && first.value[0]["position"] == 1 && first.value[0]["ahead"] == 0);
    long long left = first.value[0]["lock_expires_in_seconds"];
    CHECK(left > 290 && left <= 300);
    // Next in line: it looks again after [locks] retry_seconds, not when the lock ends.
    CHECK(first.value[0]["estimated_wait_seconds"] == left && first.value[0]["retest_in_seconds"] == 30);
    CHECK(first.value[0]["asked"] == 1);
    CHECK(first.value[0]["run"].get<std::string>().rfind("hs delay --retest-in 30 --lock \"calc.py:two\" --agent \"alice\" --project \"", 0) == 0);
    std::string next = first.value[0]["next"];
    CHECK(next.find("You are in the queue for the lock: position 1") != std::string::npos);
    CHECK(next.find("call hs_lock for two again immediately") != std::string::npos);
    CHECK(next.find("A lock is never extended, so you wait at most") != std::string::npos);
    CHECK(next.find("it takes the lock for you then") != std::string::npos);
    CHECK(next.find("look again in 30 seconds") != std::string::npos && next.find("twice as long") != std::string::npos);

    // The next agent waits for the lock and for the one ahead of it.
    r->set_agent("carol");
    auto second = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(second.value[0]["position"] == 2 && second.value[0]["ahead"] == 1);
    long long left2 = second.value[0]["lock_expires_in_seconds"];
    CHECK(second.value[0]["estimated_wait_seconds"] == left2 + 300 + 120);
    // Further back: when the lock has run its time and a little more, which is
    // over the longest single delay here ([locks] max_delay, 240 seconds).
    CHECK(second.value[0]["asked"] == 0);
    CHECK(second.value[0]["retest_in_seconds"] == 240 && second.value[0]["run"].get<std::string>().rfind("hs delay --retest-in 240 ", 0) == 0);
    CHECK(second.value[0]["next"].get<std::string>().find("when the lock in the way has run its time") != std::string::npos);
    CHECK(second.value[0]["next"].get<std::string>().find("1 request is ahead of yours") != std::string::npos);

    // Trying again keeps the place and tells the holder nothing new.
    r->set_agent("bob");
    size_t told = inbox(*r, true).size();
    r->set_agent("alice");
    auto retry = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(retry.value[0]["request"] == first.value[0]["request"] && retry.value[0]["position"] == 1);
    // Still held, still next: the wait is twice as long.
    CHECK(retry.value[0]["asked"] == 2 && retry.value[0]["retest_in_seconds"] == 60);
    r->set_agent("bob");
    CHECK(told == 2 && inbox(*r, true).empty());

    // Released: the first in the queue holds it, with its own key; the old key is no good.
    release_lock(*r, row.lineage);
    r->set_agent("alice");
    auto mine = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(mine.value[0]["locked"] == "calc.py:two" && mine.value[0]["original"] == two);
    CHECK(!tool_call(mcp, "hs_edit_def", {{"name", "two"}, {"key", mine.value[0]["key"]}, {"original", two}, {"code", "def two():\n    return 3\n"}, {"reason", "three"}}).error);
    r->set_agent("carol");
    auto waiting = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(waiting.value[0]["locked_by"] == "alice" && waiting.value[0]["position"] == 1);

    // With a need, the change goes to the holder instead (no queue, no delay).
    auto asked = tool_call(mcp, "hs_lock", {{"names", {"two"}}, {"need", "two() must return 4 instead of 3, because the report totals depend on it"}});
    CHECK(!asked.error && asked.value[0]["checked_out"] == false && asked.value[0]["request"]["kind"] == "change");
  }
  fs::remove_all(dir);
}

TEST(lock_wait_is_capped_by_max_delay) {
  fs::path dir = temp_dir("lock_delay");
  {
    auto r = Repo::init(dir, "delay");
    CHECK(r->config().lock_minutes == 5 && r->config().lock_max_delay == 240);
    write_file(r->hs_dir() / "config.toml", read_file(r->hs_dir() / "config.toml") + "\n[locks]\nminutes = 1\nmax_delay = 20\n");
    r = Repo::open(r->root());
    CHECK(r->config().lock_minutes == 1 && r->config().lock_max_delay == 20);
    store_test_code(*r, "a.py", "def f():\n    return 1\n");
    IndexRow row = resolve_name(*r, "f");
    r->set_agent("holder");
    LockInfo held = acquire_lock(*r, row.lineage, row.qname);
    CHECK(lock_seconds_left(held) > 50 && lock_seconds_left(held) <= 60);
    CHECK(lock_terms(*r, held).find("That time is fixed: nothing renews or extends it") != std::string::npos);
    r->set_agent("waiter");
    LockWait wait = queue_for_lock(*r, row.lineage, row.qname, held);
    CHECK(wait.position == 1 && wait.estimate_seconds == wait.held_seconds_left);
    CHECK(wait.told == 30 && wait.retest_in == 20);
    CHECK(wait.command.rfind("hs delay --retest-in 20 --lock \"a.py:f\" --agent \"waiter\"", 0) == 0);
    CHECK(wait.instructions("try again").find("One delay is at most 20 seconds") != std::string::npos);
    // The lease runs out while the waiter is in the queue: it is handed the lock.
    expire_lock(*r, row.lineage);
    LockInfo got = acquire_lock(*r, row.lineage, row.qname);
    CHECK(got.holder == "waiter" && lock_key(got) != lock_key(held));
    CHECK(require_lock_key(*r, row.lineage, row.qname, lock_key(got)).holder == "waiter");
    // A lock on a class covers a write to its methods.
    CHECK(delay_command(0) == "hs delay --retest-in 1");
  }
  fs::remove_all(dir);
}

TEST(scratch_edits_are_stored_under_their_lock) {
  fs::path dir = temp_dir("scratch_keys");
  {
    auto r = Repo::init(dir, "scratch");
    r->set_agent("alice");
    store_test_code(*r, "calc.py", "def one():\n    return 1\n");
    commit(*r, "initial");
    IndexRow row = resolve_name(*r, "one");
    std::vector<LockInfo> locks;
    auto files = open_for_edit(*r, {"one"}, &locks);
    CHECK(files.size() == 1 && locks.size() == 1);
    std::string text = read_file(files[0]);
    CHECK(text.find(" key=" + lock_key(locks[0])) != std::string::npos);
    // The lock is lost and retaken: the section's key is from the earlier lock.
    age_lock(*r, row.lineage, 300);
    std::string old_key = lock_key(*lock_on(*r, row.lineage));
    size_t at = text.find(" key=");
    text = text.substr(0, at) + " key=" + old_key + text.substr(text.find('\n', at));
    size_t body = text.find("return 1");
    text.replace(body, 8, "return 5");
    write_file(files[0], text);
    release_lock(*r, row.lineage);
    acquire_lock(*r, row.lineage, row.qname);
    auto refused = apply_scratch(*r, "five");
    CHECK(refused.size() == 1 && !refused[0].outcome.ok && refused[0].outcome.error.find("from an earlier lock") != std::string::npos);
    CHECK(render_def(r->store(), resolve_name(*r, "one").hash) == "def one():\n    return 1\n");
    // Opening it again gives the section the key of the lock held now.
    open_for_edit(*r, {"one"});
    std::string reopened = read_file(files[0]);
    CHECK(reopened.find(" key=" + lock_key(*lock_on(*r, row.lineage))) != std::string::npos);
    CHECK(reopened.find("return 5") != std::string::npos);
    auto done = apply_scratch(*r, "five");
    CHECK(done.size() == 1 && done[0].outcome.ok);
    CHECK(render_def(r->store(), resolve_name(*r, "one").hash) == "def one():\n    return 5\n");
  }
  fs::remove_all(dir);
}

TEST(hub_lock_keys_and_queue) {
  fs::path dir = temp_dir("hub_keys");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    autolink_tests(*a);
    commit(*a, "import");
    mark_verified(*a);
    push(*a, hub);
    auto b = Repo::init(dir / "b", "demo");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    pull(*b, hub);
    IndexRow mul = resolve_name(*a, "mul");

    // The hub gives the lock; its key is the same wherever it is worked out, for as long as the lock is held.
    LockInfo held = acquire_lock(*a, mul.lineage, mul.qname);
    std::string key = lock_key(held);
    CHECK(lock_key(acquire_lock(*a, mul.lineage, mul.qname)) == key);
    CHECK(lock_key(*lock_on(*a, mul.lineage)) == key);
    CHECK(require_lock_key(*a, mul.lineage, mul.qname, key).holder == "agent-a");
    bool seen = false;
    for (auto& l : current_locks(*b)) seen = seen || (l.holder == "agent-a" && lock_key(l) == key);
    CHECK(seen);

    // B is refused with the time left on A's lock, queues, and is told how long to wait.
    try {
      require_lock_key(*b, mul.lineage, mul.qname, key);
      CHECK(false);
    } catch (WriteRefused& e) {
      CHECK(e.reason == "locked" && e.wait_seconds > 0 && std::string(e.what()).find("hs delay --retest-in ") != std::string::npos);
    }
    LockWait wait = queue_for_lock(*b, mul.lineage, mul.qname, held);
    CHECK(wait.position == 1 && wait.ahead == 0 && wait.estimate_seconds == wait.held_seconds_left);
    CHECK(wait.retest_in == 30 && wait.tries == 1 && wait.watches);  // the hub keeps the count
    wait = queue_for_lock(*b, mul.lineage, mul.qname, held);
    CHECK(wait.retest_in == 60 && wait.tries == 2 && wait.position == 1);

    // A releases: the hub hands the lock to B. A's key is dead, though A's store has not heard.
    release_lock(*a, mul.lineage);
    LockInfo handed = acquire_lock(*b, mul.lineage, mul.qname);
    CHECK(handed.holder == "agent-b");
    CHECK(require_lock_key(*b, mul.lineage, mul.qname, lock_key(handed)).holder == "agent-b");
    try {
      require_lock_key(*a, mul.lineage, mul.qname, key);
      CHECK(false);
    } catch (WriteRefused& e) {
      CHECK(e.reason == "locked");
    }
    // The hub loses B's lock (broken by force): B's store still shows it, the hub decides.
    CHECK(lock_on(*b, mul.lineage).has_value());
    svc.handle("demo", "unlock", {{"target", mul.lineage}, {"agent", "agent-b"}, {"force", true}});
    try {
      require_lock_key(*b, mul.lineage, mul.qname, lock_key(handed));
      CHECK(false);
    } catch (WriteRefused& e) {
      CHECK(e.reason == "not_locked");
    }
    CHECK(!lock_on(*b, mul.lineage).has_value());

    // The layout of a file is locked on the hub like anything else, for the
    // hub's short time: the other store's move waits, then goes through.
    json order = lock_layout(*a, "calc/ops.py");
    CHECK(order["locked"] == "layout:calc/ops.py" && order["expires_in_seconds"].get<long long>() <= 30 &&
          order["expires_in_seconds"].get<long long>() > 20);
    bool on_hub = false;
    json hub_locks = svc.handle("demo", "locks", {});
    for (auto& l : hub_locks["locks"])
      on_hub = on_hub || (l["target"] == "layout:calc/ops.py" && l["holder"] == "agent-a");
    CHECK(on_hub);
    LayoutMove up;
    up.blocks = {"calc/ops.py:mul"};
    up.before = "calc/ops.py:add";
    json waits = move_blocks(*b, {up}, "b arranges");
    CHECK(waits.value("queued", false) && waits["locked_by"] == "agent-a" && waits["retest_in_seconds"] == 7);
    json moved = move_blocks(*a, {up}, "a arranges", MoveLock{order["key"].get<std::string>(), true});
    CHECK(moved.value("moved", false) && moved["layout_lock"]["released"] == true);
    moved = move_blocks(*b, {up}, "b arranges");  // handed to b by the hub: taken for the call, and let go
    CHECK(moved.value("moved", false) && moved["layout_lock"]["released"] == true);
    bool left_over = false;
    hub_locks = svc.handle("demo", "locks", {});
    for (auto& l : hub_locks["locks"]) left_over = left_over || l["target"] == "layout:calc/ops.py";
    CHECK(!left_over);
    // A lock the hub handed to an agent that no longer wants it: its store has
    // not heard of it, and it can still let it go.
    lock_layout(*a, "calc/ops.py");
    CHECK(lock_layout(*b, "calc/ops.py").value("queued", false));
    release_lock(*a, "layout:calc/ops.py");
    hub_locks = svc.handle("demo", "locks", {});
    bool offered = false;
    for (auto& l : hub_locks["locks"])
      offered = offered || (l["target"] == "layout:calc/ops.py" && l["holder"] == "agent-b" && l["acquired"] == 0 &&
                            l["expires"].get<long long>() - now_seconds() <= 30);  // it waits no longer than the lock lasts
    CHECK(offered);
    CHECK(release_lock(*b, "layout:calc/ops.py"));
    CHECK(svc.handle("demo", "locks", {})["locks"].empty());
    set_lock_transport_override(nullptr);
  }
  fs::remove_all(dir);
}

// ---- a lock lasts a fixed time: nothing renews it ------------------------------

TEST(lock_time_is_fixed) {
  fs::path dir = temp_dir("lock_contended");
  {
    auto r = Repo::init(dir, "contended");
    r->set_agent("alice");
    store_test_code(*r, "calc.py", "def two():\n    return 2\n");
    commit(*r, "initial");
    McpServer mcp(*r);
    std::string two = "def two():\n    return 2\n", three = "def two():\n    return 3\n", thirty = "def two():\n    return 30\n";
    IndexRow row = resolve_name(*r, "two");
    Stmt shorten(r->store().db(), "UPDATE lock SET expires = ? WHERE target = ?");
    auto set_expiry = [&](long long t) {
      shorten.bind(1, t).bind(2, row.lineage).run();
      shorten.reset();
    };

    // Nobody is waiting, and still nothing renews the lock: not a tool call, not locking it again.
    auto first = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(first.value[0]["waiting"] == 0 && !first.value[0].contains("renewable"));
    CHECK(first.value[0]["next"].get<std::string>().find("That time is fixed: nothing renews or extends it") != std::string::npos);
    age_lock(*r, row.lineage, 200);
    std::string key = lock_key(*lock_on(*r, row.lineage));
    long long soon = now_seconds() + 120;
    set_expiry(soon);
    tool_call(mcp, "hs_view", {{"name", "two"}});
    CHECK(lock_on(*r, row.lineage)->expires == soon);
    auto same = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(same.value[0]["key"] == key && same.value[0]["expires_in_seconds"].get<long long>() <= 120);
    CHECK(lock_on(*r, row.lineage)->expires == soon);

    // Bob queues for it, and alice is told when hers runs out.
    r->set_agent("bob");
    auto queued = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(queued.value[0]["queued"] == true && queued.value[0]["position"] == 1);
    long long wait = queued.value[0]["estimated_wait_seconds"];
    CHECK(wait > 110 && wait <= 120);
    CHECK(queued.value[0]["next"].get<std::string>().find("A lock is never extended, so you wait at most") != std::string::npos);
    r->set_agent("alice");
    bool told = false;
    for (auto& e : inbox(*r, true))
      told = told || (e.kind == "request_new" && describe_event(e).find("A lock is never extended: yours runs out at") != std::string::npos);
    CHECK(told);
    tool_call(mcp, "hs_view", {{"name", "two"}});
    CHECK(lock_on(*r, row.lineage)->expires == soon);
    // Locking it again: the same key, the same time, and who gets it next.
    auto again = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(again.value[0]["key"] == key && again.value[0]["waiting"] == 1);
    CHECK(again.value[0]["expires_in_seconds"].get<long long>() <= 120);
    CHECK(again.value[0]["next"].get<std::string>().find("1 other agent is waiting for it: when you are done, or when the time is up, it goes to the first in the queue") != std::string::npos);
    CHECK(lock_on(*r, row.lineage)->expires == soon);
    CHECK(tool_call(mcp, "hs_locks", json::object()).value[0]["waiting"] == 1);
    // A write under it is stored, and reminds the holder that others wait.
    auto wrote = tool_call(mcp, "hs_edit_def", {{"name", "two"}, {"key", key}, {"original", two}, {"code", three}, {"reason", "alice: three"}});
    CHECK(!wrote.error && wrote.value["lock"]["waiting"] == 1 && !wrote.value["lock"].contains("renewable"));
    CHECK(lock_on(*r, row.lineage)->expires == soon);

    // Its time runs out: the lock goes to bob. Alice's key is dead; locking again puts her behind carol.
    r->set_agent("carol");
    CHECK(tool_call(mcp, "hs_lock", {{"names", {"two"}}}).value[0]["position"] == 2);
    expire_lock(*r, row.lineage);
    r->set_agent("alice");
    auto late = tool_call(mcp, "hs_edit_def", {{"name", "two"}, {"key", key}, {"original", three}, {"code", "def two():\n    return 4\n"}, {"reason", "late"}});
    CHECK(late.error && late.says("locked by bob") && late.says("back of the queue"));
    auto requeued = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(requeued.value[0]["queued"] == true && requeued.value[0]["locked_by"] == "bob");
    CHECK(requeued.value[0]["position"] == 2 && requeued.value[0]["ahead"] == 1);

    // Bob gets the text as alice left it, changes it and lets go; then carol; then alice again.
    r->set_agent("bob");
    CHECK(lock_turn(*r, row.lineage, row.qname) == LockTurn::mine);
    auto bobs = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    CHECK(bobs.value[0]["locked"] == "calc.py:two" && bobs.value[0]["waiting"] == 2 && bobs.value[0]["original"] == three);
    CHECK(!tool_call(mcp, "hs_edit_def", {{"name", "two"}, {"key", bobs.value[0]["key"]}, {"original", three}, {"code", thirty}, {"reason", "bob: thirty"}}).error);
    release_lock(*r, row.lineage);
    r->set_agent("alice");
    CHECK(lock_turn(*r, row.lineage, row.qname) == LockTurn::waiting);
    r->set_agent("carol");
    CHECK(lock_turn(*r, row.lineage, row.qname) == LockTurn::mine);
    release_lock(*r, row.lineage);
    r->set_agent("alice");
    CHECK(lock_turn(*r, row.lineage, row.qname) == LockTurn::mine);
    auto back = tool_call(mcp, "hs_lock", {{"names", {"two"}}});
    std::string new_key = back.value[0]["key"];
    CHECK(new_key != key && back.value[0]["original"] == thirty && back.value[0]["waiting"] == 0);
    CHECK(back.value[0]["recent_changes"][0]["by"] == "bob" && back.value[0]["recent_changes"][0]["why"] == "bob: thirty");
    CHECK(back.value[0]["recent_changes"][1]["by"] == "alice");
    // Her old version over bob's: refused. Merged into the text as it is now: stored.
    auto over = tool_call(mcp, "hs_edit_def", {{"name", "two"}, {"key", new_key}, {"original", three}, {"code", "def two():\n    return 4\n"}, {"reason", "x"}});
    CHECK(over.error && over.says("is not the text stored now") && over.says("merge"));
    CHECK(!tool_call(mcp, "hs_edit_def", {{"name", "two"}, {"key", new_key}, {"original", thirty}, {"code", "def two():\n    return 34\n"}, {"reason", "merged"}}).error);
    CHECK(lock_turn(*r, "file:nothing.md", "nothing.md") == LockTurn::free);
  }
  fs::remove_all(dir);
}

TEST(hub_lock_time_is_fixed) {
  fs::path dir = temp_dir("hub_contended");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    struct ClearTransport { ~ClearTransport() { set_lock_transport_override(nullptr); } } clear_transport;
    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    autolink_tests(*a);
    commit(*a, "import");
    mark_verified(*a);
    push(*a, hub);
    auto b = Repo::init(dir / "b", "demo");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    pull(*b, hub);
    Repo* shared = backend->project("demo", false)->native_repo();
    IndexRow mul = resolve_name(*a, "mul");
    Stmt shorten(shared->store().db(), "UPDATE lock SET expires = ? WHERE target = ?");
    auto set_expiry = [&](long long t) {
      shorten.bind(1, t).bind(2, mul.lineage).run();
      shorten.reset();
    };

    // The hub gives the lock, for the time the hub's project is set to.
    std::string head;
    LockInfo held = acquire_lock(*a, mul.lineage, mul.qname, &head);
    CHECK(held.waiting == 0 && head == *a->head_commit());
    CHECK(lock_seconds_left(held) > 290 && lock_seconds_left(held) <= 300);
    // Nobody is waiting, and nothing renews it: locking it again gives the same end, and this store's copy follows the hub.
    long long soon = now_seconds() + 200;
    set_expiry(soon);
    LockInfo same = acquire_lock(*a, mul.lineage, mul.qname);
    CHECK(same.expires == soon && lock_key(same) == lock_key(held));
    CHECK(lock_on(*shared, mul.lineage)->expires == soon && lock_on(*a, mul.lineage)->expires == soon);

    // B queues on the hub.
    try {
      acquire_lock(*b, mul.lineage, mul.qname);
      CHECK(false);
    } catch (LockedError& e) {
      LockWait w = queue_for_lock(*b, mul.lineage, mul.qname, e.held);
      CHECK(w.position == 1 && w.estimate_seconds > 190 && w.estimate_seconds <= 200);
    }
    LockInfo again = acquire_lock(*a, mul.lineage, mul.qname);
    CHECK(again.waiting == 1 && again.expires == soon && lock_key(again) == lock_key(held));
    CHECK(lock_terms(*a, again).find("1 other agent is waiting for it") != std::string::npos);
    CHECK(lock_on(*shared, mul.lineage)->expires == soon && lock_on(*a, mul.lineage)->expires == soon);
    // A push carries the holder's locks: that does not extend it either.
    coordination(*a)->sync_locks("agent-a", {LockRec{mul.lineage, mul.qname, "agent-a", "", 0, now_seconds() + 5000}});
    CHECK(lock_on(*shared, mul.lineage)->expires == soon);

    // The time runs out: the hub hands it to B, wherever A's store thinks it is.
    Stmt expire(shared->store().db(), "UPDATE lock SET expires = 1 WHERE target = ?");
    expire.bind(1, mul.lineage).run();
    CHECK(lock_turn(*b, mul.lineage, mul.qname) == LockTurn::mine);
    CHECK(lock_turn(*a, mul.lineage, mul.qname) == LockTurn::waiting);
    // A's stale list of its locks (a push) does not take it back.
    coordination(*a)->sync_locks("agent-a", {LockRec{mul.lineage, mul.qname, "agent-a", "", held.acquired, now_seconds() + 900}});
    CHECK(lock_on(*shared, mul.lineage)->holder == "agent-b");
    // A locks again: in the queue, behind nobody but the holder.
    try {
      acquire_lock(*a, mul.lineage, mul.qname);
      CHECK(false);
    } catch (LockedError& e) {
      LockWait w = queue_for_lock(*a, mul.lineage, mul.qname, e.held);
      CHECK(e.held.holder == "agent-b" && w.position == 1);
    }

    // B changes mul, commits and pushes. The lock stays B's until the change is
    // on the hub: the push passes it to A, not the commit.
    LockInfo bs = acquire_lock(*b, mul.lineage, mul.qname);
    CHECK(bs.waiting == 1);
    std::string old_code = render_def(b->store(), mul.hash);
    Namespace ns = b->work_ns();
    auto edit = replace_def(*b, ns, mul.qname, old_code + "    # checked by b\n", mul.hash, "b: note");
    CHECK(edit.ok);
    commit_edits(*b, ns, {&edit}, "b: note");
    auto done = commit(*b, "b changes mul");
    CHECK(done.locks_released == 0 && done.locks_kept_for_push == 1);
    CHECK(lock_on(*shared, mul.lineage)->holder == "agent-b");
    mark_verified(*b);
    push(*b, hub);
    CHECK(lock_on(*shared, mul.lineage)->holder == "agent-a" && lock_on(*shared, mul.lineage)->acquired == 0);
    CHECK(!lock_on(*b, mul.lineage) || lock_on(*b, mul.lineage)->holder != "agent-b");

    // A's store has not pulled: the lock answer says so, and after the pull gives B's text to merge into.
    McpServer ma(*a);
    auto got = tool_call(ma, "hs_lock", {{"names", {"mul"}}});
    CHECK(got.value[0]["hub_ahead"] == true && got.value[0]["next"].get<std::string>().find("hs_pull") != std::string::npos);
    CHECK(got.value[0]["key"] != lock_key(held) || held.acquired == now_seconds());
    pull(*a, hub);
    got = tool_call(ma, "hs_lock", {{"names", {"mul"}}});
    CHECK(!got.value[0].contains("hub_ahead"));
    CHECK(got.value[0]["original"].get<std::string>().find("# checked by b") != std::string::npos);
    CHECK(got.value[0]["recent_changes"][0]["by"] == "agent-b");

    // A commit keeps only the locks that cover work the hub does not have; undoing the work lets go of those too.
    IndexRow add = resolve_name(*a, "calc/ops.py:add");
    acquire_lock(*a, add.lineage, add.qname);
    Namespace na = a->work_ns();
    auto ea = replace_def(*a, na, mul.qname, render_def(a->store(), resolve_name(*a, "mul").hash) + "    # and by a\n", "", "a: note");
    CHECK(ea.ok);
    commit_edits(*a, na, {&ea}, "a: note");
    long long before_edit = history(*a, 1)[0].id - 1;
    auto kept = commit(*a, "a changes mul");
    CHECK(kept.locks_kept_for_push == 1 && kept.locks_released == 1);
    CHECK(lock_on(*shared, mul.lineage)->holder == "agent-a" && !lock_on(*shared, add.lineage));
    rollback(*a, before_edit);
    CHECK(!lock_on(*shared, mul.lineage) && !lock_on(*a, mul.lineage));

    // A lock list from a push that names a lock the hub no longer has: a new hold, a new key.
    acquire_lock(*a, mul.lineage, mul.qname);
    release_lock(*a, mul.lineage);
    coordination(*a)->sync_locks("agent-a", {LockRec{mul.lineage, mul.qname, "agent-a", "", 12345, 0}});
    CHECK(lock_on(*shared, mul.lineage)->holder == "agent-a" && lock_on(*shared, mul.lineage)->acquired != 12345);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST(the_hub_project_sets_how_long_a_lock_lasts) {
  fs::path dir = temp_dir("hub_lock_time");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    struct ClearTransport { ~ClearTransport() { set_lock_transport_override(nullptr); } } clear_transport;
    Repo* shared = backend->project("demo", false)->native_repo();
    auto hub_minutes = [&](int minutes) {
      fs::path config = shared->hs_dir() / "config.toml";
      write_file(config, read_file(config) + "\n[locks]\nminutes = " + std::to_string(minutes) + "\n");
    };
    // This store's own setting is not the one that counts.
    auto a = Repo::init(dir / "a", "demo");
    write_file(a->hs_dir() / "config.toml", read_file(a->hs_dir() / "config.toml") + "\n[locks]\nminutes = 30\n");
    a = Repo::open(a->root());
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    store_test_code(*a, "calc.py", "def one():\n    return 1\n\ndef two():\n    return 2\n");
    commit(*a, "initial");
    mark_verified(*a);
    push(*a, hub);
    IndexRow one = resolve_name(*a, "one"), two = resolve_name(*a, "two");
    CHECK(a->config().lock_minutes == 30 && coordination(*a)->lock_times().minutes == 5);

    // One minute on the hub: that is how long a lock lasts.
    hub_minutes(1);
    LockInfo first = acquire_lock(*a, one.lineage, one.qname);
    CHECK(lock_seconds_left(first) > 50 && lock_seconds_left(first) <= 60);
    // The setting is read again when it changes, without a restart. A lock already taken keeps its end.
    hub_minutes(2);
    CHECK(coordination(*a)->lock_times().minutes == 2);
    LockInfo second = acquire_lock(*a, two.lineage, two.qname);
    CHECK(lock_seconds_left(second) > 110 && lock_seconds_left(second) <= 120);
    CHECK(acquire_lock(*a, one.lineage, one.qname).expires == first.expires);
    // Another agent is told to wait by the hub's times, not its own.
    auto b = Repo::init(dir / "b", "demo");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    pull(*b, hub);
    b->set_agent("agent-c");
    try {
      acquire_lock(*b, two.lineage, two.qname);
      CHECK(false);
    } catch (LockedError& e) {
      queue_for_lock(*b, two.lineage, two.qname, e.held);
    }
    b->set_agent("agent-b");
    try {
      acquire_lock(*b, two.lineage, two.qname);
      CHECK(false);
    } catch (LockedError& e) {
      LockWait w = queue_for_lock(*b, two.lineage, two.qname, e.held);
      CHECK(w.position == 2 && w.estimate_seconds == w.held_seconds_left + 120 + 120);
    }
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST(handed_over_lock_must_be_taken) {
  fs::path dir = temp_dir("lock_claim");
  {
    auto r = Repo::init(dir, "claim");
    store_test_code(*r, "a.py", "def f():\n    return 1\n");
    IndexRow row = resolve_name(*r, "f");
    r->set_agent("holder");
    LockInfo held = acquire_lock(*r, row.lineage, row.qname);
    r->set_agent("gone");
    LockWait first = queue_for_lock(*r, row.lineage, row.qname, held);
    CHECK(first.claim_seconds == 120 && first.instructions("lock it again").find("for 120 seconds at least") != std::string::npos);
    r->set_agent("waiting");
    LockWait second = queue_for_lock(*r, row.lineage, row.qname, held);
    CHECK(second.position == 2 && second.estimate_seconds == second.held_seconds_left + 300 + 120);

    // Released: handed to the first in the queue, who has the claim time to take it.
    r->set_agent("holder");
    release_lock(*r, row.lineage);
    auto handed = lock_on(*r, row.lineage);
    CHECK(handed && handed->holder == "gone" && handed->acquired == 0);
    CHECK(lock_seconds_left(*handed) > 110 && lock_seconds_left(*handed) <= 120);
    // Looking at it is not taking it.
    r->set_agent("gone");
    CHECK(lock_turn(*r, row.lineage, row.qname) == LockTurn::mine);
    CHECK(lock_on(*r, row.lineage)->acquired == 0 && lock_seconds_left(*lock_on(*r, row.lineage)) <= 120);
    bool told = false;
    for (auto& e : inbox(*r, true))
      told = told || (e.kind == "lock_granted" && describe_event(e).find("within 120 seconds") != std::string::npos);
    CHECK(told);

    // It never takes it: the lock passes to the next, who takes it and gets a whole lease.
    expire_lock(*r, row.lineage);
    r->set_agent("waiting");
    CHECK(lock_turn(*r, row.lineage, row.qname) == LockTurn::mine);
    LockInfo taken = acquire_lock(*r, row.lineage, row.qname);
    CHECK(taken.holder == "waiting" && taken.acquired != 0 && lock_seconds_left(taken) > 290);
    // Its time started when it was taken, and taking it again does not move the end.
    CHECK(acquire_lock(*r, row.lineage, row.qname).expires == taken.expires);
    CHECK(require_lock_key(*r, row.lineage, row.qname, lock_key(taken)).holder == "waiting");
    // The one that went away starts again at the back.
    r->set_agent("gone");
    try {
      acquire_lock(*r, row.lineage, row.qname);
      CHECK(false);
    } catch (LockedError& e) {
      CHECK(e.held.holder == "waiting" && queue_for_lock(*r, row.lineage, row.qname, e.held).position == 1);
    }
    // Asking the holder for the change instead gives up the place in the queue.
    Need need;
    need.text = "f must return 2 instead of 1, because the callers now count from two";
    try {
      acquire_lock(*r, row.lineage, row.qname);
      CHECK(false);
    } catch (LockedError& e) {
      Request asked = request_from_blocked_checkout(*r, e, need);
      CHECK(asked.kind == "change");
    }
    RequestFilter mine;
    mine.agent = "gone";
    mine.role = "requester";
    int queued = 0;
    for (auto& q : coordination(*r)->requests(mine)) queued += q.kind == "lock" && q.is_open();
    CHECK(queued == 0);
  }
  fs::remove_all(dir);
}

// ---- when a waiting agent looks again -------------------------------------------

TEST(lock_wait_schedule) {
  // The schedule by itself.
  LockTimes t;
  LockRec held{"lineage", "a.py:f", "holder", "", now_seconds(), now_seconds() + 300};
  CHECK(lock_retest_seconds(t, held, 0, 1, 0) == 30 && lock_retest_seconds(t, held, 0, 2, 0) == 60);
  CHECK(lock_retest_seconds(t, held, 0, 3, 0) == 120 && lock_retest_seconds(t, held, 0, 4, 0) == 240);
  long long capped = lock_retest_seconds(t, held, 0, 5, 0);  // never past the end of the lock
  CHECK(capped > 290 && capped <= 300 && lock_retest_seconds(t, held, 0, 30, 0) == capped);
  long long back = lock_retest_seconds(t, held, 2, 0, 7);  // further back: what is left, and the random part
  CHECK(back > 297 && back <= 307);
  for (int i = 0; i < 200; ++i) {
    long long j = lock_retest_jitter(t, held);
    CHECK(j >= 1 && j <= 30);
  }
  t.retry_seconds = 10;
  CHECK(lock_retest_seconds(t, held, 0, 1, 0) == 10 && lock_retest_seconds(t, held, 0, 3, 0) == 40);
  // A layout lock: a short window, and a short first look.
  t = LockTimes{};
  CHECK(t.window("layout:a.py") == 30 && t.window("lineage") == 300 && t.window("file:a.py") == 300);
  CHECK(t.first_retry("layout:a.py") == 7 && t.first_retry("lineage") == 30);
  LockRec order{"layout:a.py", "a.py#layout", "holder", "", now_seconds(), now_seconds() + 30};
  CHECK(lock_retest_seconds(t, order, 0, 1, 0) == 7 && lock_retest_seconds(t, order, 0, 2, 0) == 14);
  CHECK(lock_retest_seconds(t, order, 0, 3, 0) == 28);
  long long ends = lock_retest_seconds(t, order, 0, 4, 0);  // never past the end of the lock
  CHECK(ends > 25 && ends <= 30);
  for (int i = 0; i < 100; ++i) CHECK(lock_retest_jitter(t, order) >= 1 && lock_retest_jitter(t, order) <= 5);
  t.layout_seconds = 120;
  CHECK(t.window("layout:a.py") == 120 && t.first_retry("layout:a.py") == 30);
  t = LockTimes{};
  CHECK(t.claim("lineage") == 120 && t.claim("layout:a.py") == 30 && t.offer_grace("lineage") == 30 &&
        t.offer_grace("layout:a.py") == 7);
  t.layout_seconds = 8;
  CHECK(t.window("layout:a.py") == 8 && t.first_retry("layout:a.py") == 5);

  fs::path dir = temp_dir("lock_schedule");
  {
    auto r = Repo::init(dir, "schedule");
    write_file(r->hs_dir() / "config.toml", read_file(r->hs_dir() / "config.toml") + "\n[locks]\nmax_delay = 1000\n");
    r = Repo::open(r->root());
    store_test_code(*r, "a.py", "def f():\n    return 1\n");
    IndexRow row = resolve_name(*r, "f");
    r->set_agent("holder");
    LockInfo lock = acquire_lock(*r, row.lineage, row.qname);

    // Next in line: 30 seconds, then twice as long each time it asks, never past the end.
    r->set_agent("next");
    LockWait w = queue_for_lock(*r, row.lineage, row.qname, lock);
    CHECK(w.position == 1 && w.tries == 1 && w.retest_in == 30 && w.told == 30);
    w = queue_for_lock(*r, row.lineage, row.qname, lock);
    CHECK(w.tries == 2 && w.retest_in == 60);
    CHECK(w.instructions("try again").find("you have now asked 2 times") != std::string::npos);
    w = queue_for_lock(*r, row.lineage, row.qname, lock);
    CHECK(w.tries == 3 && w.retest_in == 120);
    w = queue_for_lock(*r, row.lineage, row.qname, lock);
    CHECK(w.tries == 4 && w.retest_in == 240);
    w = queue_for_lock(*r, row.lineage, row.qname, lock);
    CHECK(w.tries == 5 && w.retest_in == w.held_seconds_left && w.retest_in > 290);

    // Further back: what is left on the lock, plus 1 to 30 seconds. Asking again does not shorten it.
    r->set_agent("back");
    for (int i = 0; i < 3; ++i) {
      LockWait b = queue_for_lock(*r, row.lineage, row.qname, lock);
      CHECK(b.position == 2 && b.ahead == 1 && b.tries == 0);
      CHECK(b.retest_in > b.held_seconds_left && b.retest_in <= b.held_seconds_left + 30);
      CHECK(b.instructions("try again").find("picked at random") != std::string::npos);
    }

    // The holder lets go: the lock waits for the next in line until the moment
    // it was told to look again (it had been told to wait almost the whole lock).
    r->set_agent("holder");
    release_lock(*r, row.lineage);
    auto offer = lock_on(*r, row.lineage);
    CHECK(offer && offer->holder == "next" && offer->acquired == 0);
    CHECK(lock_seconds_left(*offer) > 290 && lock_seconds_left(*offer) <= 331);
    // The one behind is now next, behind another hold: it starts at the first step.
    r->set_agent("back");
    LockWait b = queue_for_lock(*r, row.lineage, row.qname, from_offer(*offer));
    CHECK(b.position == 1 && b.tries == 1 && b.retest_in == 30);
    b = queue_for_lock(*r, row.lineage, row.qname, from_offer(*offer));
    CHECK(b.tries == 2 && b.retest_in == 60);
    // The offer is taken: a new hold in the way, so the count starts again.
    r->set_agent("next");
    LockInfo taken = acquire_lock(*r, row.lineage, row.qname);
    CHECK(taken.holder == "next" && taken.acquired != 0);
    r->set_agent("back");
    b = queue_for_lock(*r, row.lineage, row.qname, taken);
    CHECK(b.tries == 1 && b.retest_in == 30);
    // Nothing is kept for requests that are over.
    r->set_agent("next");
    release_lock(*r, row.lineage);
    r->set_agent("back");
    acquire_lock(*r, row.lineage, row.qname);
    r->set_agent("third");
    queue_for_lock(*r, row.lineage, row.qname, *lock_on(*r, row.lineage));
    Stmt kept(r->store().db(), "SELECT count(*) FROM lock_wait");
    CHECK(kept.step() && kept.integer(0) == 1);
  }
  fs::remove_all(dir);
}

// A hub from before wait_for_lock: the queue as it keeps it, and the first step every time.
TEST(lock_wait_without_a_count) {
  fs::path dir = temp_dir("lock_oldhub");
  {
    auto r = Repo::init(dir, "old");
    store_test_code(*r, "a.py", "def f():\n    return 1\n");
    IndexRow row = resolve_name(*r, "f");
    struct Plain : Coordination {
      std::unique_ptr<Coordination> in;
      std::vector<LockRec> locks() override { return in->locks(); }
      std::optional<LockRec> acquire(const LockRec& l) override { return in->acquire(l); }
      bool release(const std::string& t, const std::string& h, bool f) override { return in->release(t, h, f); }
      void sync_locks(const std::string& h, const std::vector<LockRec>& k) override { in->sync_locks(h, k); }
      LockTimes lock_times() override { return in->lock_times(); }
      WorkItem put_work(const WorkItem& w) override { return in->put_work(w); }
      std::optional<WorkItem> work(const std::string& id) override { return in->work(id); }
      std::vector<WorkItem> works(bool c) override { return in->works(c); }
      Request add_request(const Request& q) override { return in->add_request(q); }
      std::optional<Request> request(long long id) override { return in->request(id); }
      std::vector<Request> requests(const RequestFilter& f) override { return in->requests(f); }
      Request update_request(long long id, const std::string& a, const std::string& b, const std::string& c,
                             const std::string& d) override { return in->update_request(id, a, b, c, d); }
      int land(const std::vector<std::string>& c, const std::string& v = "") override { return in->land(c, v); }
      std::vector<Event> events(const std::string& a, long long after, int limit) override { return in->events(a, after, limit); }
      long long last_event() override { return in->last_event(); }
      Subscription subscribe(const std::string& a, const std::string& u) override { return in->subscribe(a, u); }
      bool unsubscribe(const std::string& a, const std::string& u) override { return in->unsubscribe(a, u); }
      std::vector<Subscription> subscriptions() override { return in->subscriptions(); }
      void set_subscription_cursor(long long id, long long after) override { in->set_subscription_cursor(id, after); }
    } plain;
    plain.in = sql_coordination(r->store(), LockTimes{});
    CHECK(!plain.acquire(LockRec{row.lineage, row.qname, "holder", "", 0, 0}));
    Request q;
    q.kind = "lock", q.target = row.lineage, q.name = row.qname, q.requester = "next";
    LockQueue one = plain.wait_for_lock(q), again = plain.wait_for_lock(q);
    CHECK(one.ahead == 0 && one.tries == 1 && one.retest_in == 30 && one.held.holder == "holder");
    CHECK(again.request.id == one.request.id && again.tries == 1 && again.retest_in == 30);
    q.requester = "back";
    LockQueue far = plain.wait_for_lock(q);
    CHECK(far.ahead == 1 && far.tries == 0 && far.retest_in > 290 && far.retest_in <= 330);
    // The form it travels in.
    LockQueue round = LockQueue::from_json(far.to_json());
    CHECK(round.ahead == 1 && round.retest_in == far.retest_in && round.held.holder == "holder" &&
          round.times.layout_seconds == 30 && round.request.id == far.request.id);
    json served = coord_dispatch(*plain.in, {{"method", "wait_for_lock"}, {"request", q.to_json()}});
    CHECK(served["ahead"] == 1 && served["held"]["holder"] == "holder");
    json times = coord_dispatch(*plain.in, {{"method", "lock_times"}});
    CHECK(times["layout_seconds"] == 30 && times["retry_seconds"] == 30 && times["minutes"] == 5);
    q.requester = "nobody", q.target = "free", q.name = "a.py:free";
    CHECK(throws([&] { plain.wait_for_lock(q); }));
  }
  fs::remove_all(dir);
}

// ---- the layout lock: the order of one file's blocks ------------------------------

TEST(layout_lock_orders_the_movers) {
  fs::path dir = temp_dir("layout_lock");
  {
    auto a = Repo::init(dir, "layout");
    CHECK(a->config().lock_layout_seconds == 30 && a->config().lock_retry_seconds == 30);
    CHECK(read_file(a->hs_dir() / "config.toml").find("layout_seconds = 30") != std::string::npos);
    store_test_code(*a, "shop.py", "def first():\n    return 1\n\n\ndef second():\n    return 2\n\n\ndef third():\n    return 3\n");
    store_test_code(*a, "other.py", "def one():\n    return 1\n\n\ndef two():\n    return 2\n");
    commit(*a, "base");
    auto b = Repo::open(dir);
    a->set_agent("a"), b->set_agent("b");
    auto move = [&](Repo& r, const std::string& block, const std::string& before, const MoveLock& lock = {}) {
      LayoutMove m;
      m.blocks = {block};
      m.before = before;
      return move_blocks(r, {m}, "arranging", lock);
    };
    auto order = [&](Repo& r) {
      std::string text = stored_text(r, "shop.py");
      std::vector<std::pair<size_t, std::string>> at = {{text.find("def first"), "1"}, {text.find("def second"), "2"},
                                                        {text.find("def third"), "3"}};
      std::sort(at.begin(), at.end());
      return at[0].second + at[1].second + at[2].second;
    };
    CHECK(order(*a) == "123");

    // One move without a lock: the layout lock is taken for the call and let go.
    json j = move(*a, "shop.py:second", "shop.py:first");
    CHECK(j.value("moved", false) && order(*a) == "213");
    CHECK(j["layout_lock"]["name"] == "layout:shop.py" && j["layout_lock"]["released"] == true &&
          j["layout_lock"]["held"] == false);
    CHECK(list_locks(*a).empty());

    // Taken for several moves: a key, the short window, and the layout as it is.
    json mine = lock_layout(*a, "layout:shop.py");
    CHECK(mine["locked"] == "layout:shop.py" && mine["file"] == "shop.py" && mine["layout"].size() >= 3);
    CHECK(mine["expires_in_seconds"].get<long long>() > 20 && mine["expires_in_seconds"].get<long long>() <= 30);
    std::string key = mine["key"];
    CHECK(mine["next"].get<std::string>().find("release the lock the moment the order is right") != std::string::npos);
    CHECK(lock_layout(*a, "shop.py")["key"] == key);  // again: the same hold, the same end
    auto held = lock_on(*a, "layout:shop.py");
    CHECK(held && held->holder == "a" && held->name == "shop.py#layout" && lock_shown(held->target, held->name) == "layout:shop.py");

    // Another agent's move in that file: queued, told to look again soon, nothing moved.
    json wait = move(*b, "shop.py:third", "shop.py:second");
    CHECK(wait.value("queued", false) && !wait.value("moved", true) && order(*b) == "213");
    CHECK(wait["locked_by"] == "a" && wait["position"] == 1 && wait["name"] == "layout:shop.py");
    CHECK(wait["retest_in_seconds"] == 7 && wait["asked"] == 1);
    CHECK(wait["run"].get<std::string>().find("--lock \"layout:shop.py\"") != std::string::npos);
    CHECK(wait["next"].get<std::string>().rfind("Not moved. layout:shop.py is locked by a", 0) == 0);
    CHECK(move(*b, "shop.py:third", "shop.py:second")["retest_in_seconds"] == 14);  // asked again: twice as long
    CHECK(lock_turn(*b, "layout:shop.py", "shop.py#layout") == LockTurn::waiting);
    // Its lock, too: queued the same way.
    json wait2 = lock_layout(*b, "shop.py");
    CHECK(wait2.value("queued", false) && wait2["request"] == wait["request"]);
    // The whole file is not to be had while its layout is held, and the other way round.
    try {
      acquire_lock(*b, "file:shop.py", "shop.py");
      CHECK(false);
    } catch (LockedError& e) {
      CHECK(e.held.target == "layout:shop.py");
    }
    // Content is another matter: b locks and changes a block of that file meanwhile.
    IndexRow third = resolve_name(*b, "shop.py:third");
    LockInfo on_third = acquire_lock(*b, third.lineage, third.qname);
    Namespace nb = b->work_ns();
    EditOutcome eb = replace_def(*b, nb, "shop.py:third", "def third():\n    return 33\n", "", "b edits while a holds the layout");
    CHECK(eb.ok);
    commit_edits(*b, nb, {&eb});
    release_lock(*b, third.lineage);
    (void)on_third;
    // And the layout of another file is free.
    LayoutMove elsewhere;
    elsewhere.blocks = {"other.py:two"};
    elsewhere.before = "other.py:one";
    CHECK(move_blocks(*b, {elsewhere}, "").value("moved", false));

    // The holder moves under its key, and keeps the lock until it says it is done.
    j = move(*a, "shop.py:third", "shop.py:second", MoveLock{key, false});
    CHECK(j.value("moved", false) && order(*a) == "321" && stored_text(*a, "shop.py").find("return 33") != std::string::npos);
    CHECK(j["layout_lock"]["held"] == true && j["layout_lock"]["waiting"] == 1);
    CHECK(j["layout_lock"]["note"].get<std::string>().find("Release it the moment the order is right") != std::string::npos);
    // A key that is not the key of this hold is refused.
    try {
      move(*a, "shop.py:first", "shop.py:third", MoveLock{"lk_notthekey", false});
      CHECK(false);
    } catch (WriteRefused& e) {
      CHECK(e.reason == "stale_key" && order(*a) == "321");
    }
    j = move(*a, "shop.py:first", "shop.py:third", MoveLock{key, true});
    CHECK(j.value("moved", false) && order(*a) == "132" && j["layout_lock"]["released"] == true);
    // Released: it went to the one that waited, and the old key is dead.
    auto offer = lock_on(*a, "layout:shop.py");
    CHECK(offer && offer->holder == "b" && offer->acquired == 0);
    // It waits to be taken about as long as a layout lock lasts, not the two minutes of a
    // block: here until the moment b was last told to look again (28 seconds) and 7 more.
    CHECK(lock_seconds_left(*offer) > 25 && lock_seconds_left(*offer) <= 35);
    CHECK(wait2["next"].get<std::string>().find("for 30 seconds at least") != std::string::npos);
    try {
      move(*a, "shop.py:first", "shop.py:second", MoveLock{key, false});
      CHECK(false);
    } catch (WriteRefused& e) {
      CHECK(e.reason == "not_locked");
    }
    // a, without a key, waits its turn behind b now.
    CHECK(move(*a, "shop.py:third", "shop.py:first").value("queued", false));
    // b's move takes what it was handed, moves, and lets go: on to a.
    j = move(*b, "shop.py:second", "shop.py:third");
    CHECK(j.value("moved", false) && order(*b) == "123" && j["layout_lock"]["released"] == true);
    CHECK(lock_on(*a, "layout:shop.py") && lock_on(*a, "layout:shop.py")->holder == "a");
    CHECK(move(*a, "shop.py:third", "shop.py:first").value("moved", false) && order(*a) == "312");
    CHECK(list_locks(*a).empty());

    // A move that fails does not leave its lock behind.
    CHECK(throws([&] { move(*a, "shop.py:nothing", "shop.py:first"); }));
    LayoutMove bad;
    bad.blocks = {"shop.py:first"};
    CHECK(throws([&] { move_blocks(*a, {bad}, ""); }) && list_locks(*a).empty());

    // Whoever has the whole file has its layout with it: no second lock, and it is not let go.
    LockInfo whole = acquire_lock(*a, "file:shop.py", "shop.py");
    j = move(*a, "shop.py:first", "shop.py:third");
    CHECK(j.value("moved", false) && j["layout_lock"]["held"] == true && !lock_on(*a, "layout:shop.py"));
    CHECK(move(*a, "shop.py:first", "shop.py:second", MoveLock{lock_key(whole), true})["layout_lock"]["held"] == true);
    CHECK(lock_on(*a, "file:shop.py").has_value());
    release_lock(*a, "file:shop.py");

    // A layout lock its agent forgot goes with the commit; it runs out by itself otherwise.
    lock_layout(*a, "shop.py");
    CHECK(lock_on(*a, "layout:shop.py").has_value());
    commit(*a, "arranged");
    CHECK(!lock_on(*a, "layout:shop.py"));
    lock_layout(*a, "shop.py");
    expire_lock(*a, "layout:shop.py");
    CHECK(!lock_on(*a, "layout:shop.py") && move(*b, "shop.py:first", "shop.py:third").value("moved", false));

    // Not a file, or not one split into blocks: no lock.
    CHECK(throws([&] { lock_layout(*a, "nowhere.py"); }));
    CHECK(layout_path("layout:pkg\\mod.py") == "pkg/mod.py");

    // Its own time, set where the other lock times are.
    write_file(a->hs_dir() / "config.toml", read_file(a->hs_dir() / "config.toml") + "\n[locks]\nlayout_seconds = 20\nretry_seconds = 8\n");
    auto c = Repo::open(dir);
    c->set_agent("c");
    CHECK(c->config().lock_layout_seconds == 20 && coordination(*c)->lock_times().layout_seconds == 20);
    json quick = lock_layout(*c, "shop.py");
    CHECK(quick["expires_in_seconds"].get<long long>() > 15 && quick["expires_in_seconds"].get<long long>() <= 20);
    IndexRow first = resolve_name(*c, "shop.py:first");
    CHECK(lock_seconds_left(acquire_lock(*c, first.lineage, first.qname)) > 290);  // blocks keep theirs
    auto d = Repo::open(dir);
    d->set_agent("d");
    CHECK(move(*d, "shop.py:first", "shop.py:third")["retest_in_seconds"] == 5);
    try {
      acquire_lock(*d, first.lineage, first.qname);
      CHECK(false);
    } catch (LockedError& e) {
      CHECK(queue_for_lock(*d, first.lineage, first.qname, e.held).retest_in == 8);
    }
  }
  fs::remove_all(dir);
}

TEST(layout_lock_through_the_tools) {
  fs::path dir = temp_dir("layout_tools");
  {
    auto r = Repo::init(dir, "tools");
    store_test_code(*r, "shop.py", "def first():\n    return 1\n\n\ndef second():\n    return 2\n");
    commit(*r, "base");
    McpServer mcp(*r);
    r->set_agent("alice");
    auto got = tool_call(mcp, "hs_lock", {{"names", {"layout:shop.py"}}});
    CHECK(!got.error && got.value[0]["locked"] == "layout:shop.py" && got.value[0]["layout"].is_array());
    std::string key = got.value[0]["key"];
    auto locks = tool_call(mcp, "hs_locks", json::object());
    CHECK(!locks.error && locks.text.find("layout:shop.py") != std::string::npos);

    r->set_agent("bob");
    auto blocked = tool_call(mcp, "hs_move", {{"blocks", {"second"}}, {"before", "first"}});
    CHECK(!blocked.error && blocked.value["queued"] == true && blocked.value["moved"] == false);
    CHECK(blocked.value["next"].get<std::string>().find("Then make the move again (with done") != std::string::npos);
    auto asked = tool_call(mcp, "hs_lock", {{"names", {"layout:shop.py"}}});
    CHECK(!asked.error && asked.value[0]["queued"] == true && asked.value[0]["locked_by"] == "alice");

    r->set_agent("alice");
    auto moved = tool_call(mcp, "hs_move", {{"blocks", {"second"}}, {"before", "first"}, {"key", key}});
    CHECK(!moved.error && moved.value["moved"] == true && moved.value["layout_lock"]["held"] == true);
    auto stale = tool_call(mcp, "hs_move", {{"blocks", {"first"}}, {"before", "second"}, {"key", "lk_old"}});
    CHECK(stale.error && stale.says("not the key of the layout lock"));
    auto done = tool_call(mcp, "hs_move", {{"blocks", {"first"}}, {"before", "second"}, {"key", key}, {"done", true}});
    CHECK(!done.error && done.value["layout_lock"]["released"] == true);
    // Released by hand, too.
    r->set_agent("bob");
    auto bobs = tool_call(mcp, "hs_lock", {{"names", {"layout:shop.py"}}});
    CHECK(!bobs.error && bobs.value[0]["locked"] == "layout:shop.py");
    auto freed = tool_call(mcp, "hs_unlock", {{"names", {"layout:shop.py"}}});
    CHECK(!freed.error && freed.value[0]["was_locked"] == true && !lock_on(*r, "layout:shop.py"));
    // The tools say so.
    std::string tools = mcp.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}})["result"].dump();
    CHECK(tools.find("layout:<path>") != std::string::npos && tools.find("Release your layout lock after this move") != std::string::npos);
  }
  fs::remove_all(dir);
}

// ---- a commit takes only what its agent wrote ---------------------------------

namespace {
// One definition rewritten in the working state, as the repo's current agent.
void rewrite(Repo& r, const std::string& name, const std::string& code) {
  Namespace ns = r.work_ns();
  auto e = replace_def(r, ns, resolve_name(r, name).qname, code, "", "test");
  if (!e.ok) throw std::runtime_error(e.error);
  commit_edits(r, ns, {&e});
}
void add_code(Repo& r, const std::string& file, const std::string& container, const std::string& code) {
  Namespace ns = r.work_ns();
  auto e = add_def(r, ns, file, container, "", code, "test");
  if (!e.ok) throw std::runtime_error(e.error);
  commit_edits(r, ns, {&e});
}
std::string file_at(Repo& r, const Hash& ns_hash, const std::string& file) {
  Namespace ns = load_namespace(r.store(), ns_hash);
  auto it = ns.files.find(file);
  return it == ns.files.end() ? "<no file>" : render_entry(r.store(), it->second);
}
std::string head_file(Repo& r, const std::string& file) { return file_at(r, r.head_ns_hash(), file); }
std::string work_file(Repo& r, const std::string& file) { return file_at(r, r.work_ns_hash(), file); }
bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
std::string error_of(const std::function<void()>& f) {
  try {
    f();
  } catch (std::exception& e) {
    return e.what();
  }
  return "";
}
}  // namespace

TEST(commit_takes_only_what_its_agent_wrote) {
  fs::path dir = temp_dir("scope");
  {
    auto r = Repo::init(dir, "scope");
    r->set_agent("alice");
    store_test_code(*r, "calc.py", "def one():\n    return 1\n\n\ndef two():\n    return 2\n\n\ndef three():\n    return 3\n");
    commit(*r, "initial");

    // Two agents change different definitions in the one working state.
    rewrite(*r, "one", "def one():\n    return 11\n");
    r->set_agent("bob");
    rewrite(*r, "two", "def two():\n    return 22\n");
    add_code(*r, "calc.py", "", "def four():\n    return 4\n");
    auto changes = work_changes(*r);
    CHECK(changes.size() == 3);
    for (auto& c : changes) CHECK(c.by == (c.name == "calc.py:one" ? "alice" : "bob"));

    // Alice's commit holds her change and nothing of Bob's; his work stays, uncommitted.
    r->set_agent("alice");
    Hash work_before = r->work_ns_hash();
    auto ca = commit(*r, "one returns 11");
    std::string head = head_file(*r, "calc.py");
    CHECK(has(head, "return 11") && has(head, "return 2\n") && has(head, "return 3\n"));
    CHECK(!has(head, "return 22") && !has(head, "def four"));
    CHECK(ca.diff.defs.size() == 1 && ca.diff.defs[0].new_name == "calc.py:one");
    CHECK(ca.left.size() == 2 && ca.left[0].by == "bob");
    CHECK(r->work_ns_hash() == work_before);
    CHECK(has(work_file(*r, "calc.py"), "return 22") && has(work_file(*r, "calc.py"), "def four"));
    // The commit keeps every definition's identity: nothing reads as removed and added again.
    {
      Namespace h = load_namespace(r->store(), r->head_ns_hash()), w = r->work_ns();
      for (auto q : {"calc.py:one", "calc.py:two", "calc.py:three"}) CHECK(h.lineage.count(q) && h.lineage[q] == w.lineage[q]);
      CHECK(!h.lineage.count("calc.py:four"));
    }
    // She has nothing more: the rest is Bob's, and the refusal says so.
    std::string none = error_of([&] { commit(*r, "again"); });
    CHECK(has(none, "nothing of yours to commit") && has(none, "2 of bob") && has(none, "you are alice"));
    // Naming someone else's change does not take it either.
    std::string his = error_of([&] { commit(*r, "take two", false, {"two"}); });
    CHECK(has(his, "last written by bob") && has(his, "lock it"));

    // Bob commits the one he considers final, by name; his other change stays uncommitted.
    r->set_agent("bob");
    CHECK(has(error_of([&] { commit(*r, "x", false, {"one"}); }), "has no uncommitted change"));
    auto cb = commit(*r, "two returns 22", false, {"two"});
    head = head_file(*r, "calc.py");
    CHECK(has(head, "return 11") && has(head, "return 22") && !has(head, "def four"));
    CHECK(cb.left.size() == 1 && cb.left[0].name == "calc.py:four" && cb.left[0].by == "bob");
    // The rest: now everything is committed, and HEAD is the working state itself.
    auto cb2 = commit(*r, "four");
    CHECK(cb2.left.empty());
    CHECK(r->head_ns_hash() == r->work_ns_hash());
    CHECK(work_changes(*r).empty());
  }
  fs::remove_all(dir);
}

TEST(commit_puts_a_class_together_per_method) {
  fs::path dir = temp_dir("scope_class");
  {
    auto r = Repo::init(dir, "scope_class");
    r->set_agent("alice");
    store_test_code(*r, "calc.py",
                    "class Calc:\n    def a(self):\n        return 1\n\n    def b(self):\n        return 2\n\n\ndef last():\n    return 9\n");
    commit(*r, "initial");

    rewrite(*r, "Calc.a", "def a(self):\n    return 10\n");
    r->set_agent("bob");
    rewrite(*r, "Calc.b", "def b(self):\n    return 20\n");
    add_code(*r, "calc.py", "Calc", "def c(self):\n    return 3\n");
    Namespace ns = r->work_ns();
    auto gone = delete_def(*r, ns, "calc.py:last");
    CHECK(gone.ok);
    commit_edits(*r, ns, {&gone});

    // Alice's method inside the class, without Bob's method change, his new method or his deletion.
    r->set_agent("alice");
    commit(*r, "a returns 10");
    std::string head = head_file(*r, "calc.py");
    CHECK(has(head, "        return 10\n") && has(head, "        return 2\n") && has(head, "def last"));
    CHECK(!has(head, "return 20") && !has(head, "def c"));
    CHECK(has(head, "class Calc:\n    def a(self):\n        return 10\n\n    def b(self):\n        return 2\n"));
    {
      Namespace h = load_namespace(r->store(), r->head_ns_hash()), w = r->work_ns();
      for (auto q : {"calc.py:Calc", "calc.py:Calc.a", "calc.py:Calc.b"}) CHECK(h.lineage.count(q) && h.lineage[q] == w.lineage[q]);
      CHECK(h.lineage.count("calc.py:last") && !h.lineage.count("calc.py:Calc.c"));
    }
    // Bob's turn brings HEAD to the working state exactly.
    r->set_agent("bob");
    auto cb = commit(*r, "b returns 20, c added, last removed");
    CHECK(cb.left.empty());
    CHECK(head_file(*r, "calc.py") == work_file(*r, "calc.py"));
    CHECK(r->head_ns_hash() == r->work_ns_hash());
  }
  fs::remove_all(dir);
}

TEST(a_change_inside_another_agents_new_code_waits_for_it) {
  fs::path dir = temp_dir("scope_new");
  {
    auto r = Repo::init(dir, "scope_new");
    r->set_agent("alice");
    store_test_code(*r, "calc.py", "def one():\n    return 1\n");
    commit(*r, "initial");

    // Bob adds a class and a new file; Alice adds a method to his class and a function to his file.
    r->set_agent("bob");
    add_code(*r, "calc.py", "", "class Box:\n    def get(self):\n        return 1\n");
    store_test_code(*r, "extra.py", "def e1():\n    return 1\n");
    r->set_agent("alice");
    add_code(*r, "calc.py", "Box", "def put(self):\n    return 2\n");
    add_code(*r, "extra.py", "", "def e2():\n    return 2\n");
    rewrite(*r, "one", "def one():\n    return 11\n");

    // Her commit cannot hold what sits inside his uncommitted class and file: it says so and leaves it.
    auto ca = commit(*r, "one returns 11");
    std::string head = head_file(*r, "calc.py");
    CHECK(has(head, "return 11") && !has(head, "class Box"));
    CHECK(head_file(*r, "extra.py") == "<no file>");
    int hers_left = 0;
    for (auto& c : ca.left) hers_left += c.by == "alice";
    CHECK(hers_left == 2);
    // His commit takes his class without her method, and his file without her function.
    r->set_agent("bob");
    commit(*r, "Box and extra");
    head = head_file(*r, "calc.py");
    CHECK(has(head, "class Box") && has(head, "def get") && !has(head, "def put"));
    CHECK(has(head_file(*r, "extra.py"), "def e1") && !has(head_file(*r, "extra.py"), "def e2"));
    // Now hers fit.
    r->set_agent("alice");
    auto ca2 = commit(*r, "put and e2");
    CHECK(ca2.left.empty() && r->head_ns_hash() == r->work_ns_hash());
  }
  fs::remove_all(dir);
}

TEST(verify_and_locks_follow_what_a_commit_takes) {
  fs::path dir = temp_dir("scope_verify");
  {
    auto r = Repo::init(dir, "scope_verify");
    r->set_agent("alice");
    store_test_code(*r, "calc.py", "def one():\n    return 1\n\n\ndef two():\n    return 2\n\n\ndef three():\n    return 3\n");
    commit(*r, "initial");
    IndexRow one = resolve_name(*r, "one"), two = resolve_name(*r, "two"), three = resolve_name(*r, "three");

    acquire_lock(*r, one.lineage, one.qname);
    acquire_lock(*r, three.lineage, three.qname);
    rewrite(*r, "one", "def one():\n    return 11\n");
    rewrite(*r, "three", "def three():\n    return 33\n");
    r->set_agent("bob");
    rewrite(*r, "two", "def two():\n    return 22\n");

    // Verification is of the state the commit takes: HEAD plus the named change, not the whole working state.
    r->set_agent("alice");
    json v = verify(*r, false, {"one"});
    CHECK(v["status"] == "passed");
    CHECK(v["left_uncommitted"].size() == 2);
    CHECK(verification_status(*r, r->work_ns_hash()).empty());
    auto c = commit(*r, "one returns 11", false, {"one"});
    Hash committed = load_commit(r->store(), c.commit).ns;
    CHECK(verification_status(*r, committed) == "passed");
    CHECK(committed != r->work_ns_hash());
    // Her lock over the committed definition is released; the one over her uncommitted change stays.
    CHECK(!lock_on(*r, one.lineage));
    CHECK(lock_on(*r, three.lineage) && lock_on(*r, three.lineage)->holder == "alice");
    CHECK(c.left.size() == 2);

    // An abandoned change is taken over by locking it and naming it.
    CHECK(has(error_of([&] { commit(*r, "take two", false, {"two"}); }), "last written by bob"));
    acquire_lock(*r, two.lineage, two.qname);
    auto c2 = commit(*r, "two returns 22 (taken over from bob)", false, {"two"});
    CHECK(has(head_file(*r, "calc.py"), "return 22") && !has(head_file(*r, "calc.py"), "return 33"));
    CHECK(c2.left.size() == 1 && c2.left[0].name == "calc.py:three");

    // The MCP tools: status says whose each change is, hs_commit takes names and reports what it left.
    r->set_agent("bob");
    rewrite(*r, "two", "def two():\n    return 222\n");
    r->set_agent("alice");
    McpServer mcp(*r);
    auto status = tool_call(mcp, "hs_status", json::object());
    CHECK(!status.error && status.value["yours"].size() == 1 && status.value["yours"][0]["name"] == "calc.py:three");
    CHECK(status.value["not_yours"].size() == 1 && status.value["not_yours"][0]["by"] == "bob");
    auto done = tool_call(mcp, "hs_commit", {{"message", "three returns 33"}, {"names", {"calc.py:three"}}});
    CHECK(!done.error && done.value["left_uncommitted"].size() == 1 && done.value["left_uncommitted"][0]["by"] == "bob");
    CHECK(has(head_file(*r, "calc.py"), "return 33") && !has(head_file(*r, "calc.py"), "return 222"));
    auto nothing = tool_call(mcp, "hs_commit", {{"message", "again"}});
    CHECK(nothing.error && nothing.says("nothing of yours to commit"));
  }
  fs::remove_all(dir);
}

TEST(a_rollback_belongs_to_the_agent_that_made_it) {
  fs::path dir = temp_dir("scope_rollback");
  {
    auto r = Repo::init(dir, "scope_rollback");
    r->set_agent("alice");
    store_test_code(*r, "calc.py", "def one():\n    return 1\n");
    commit(*r, "initial");
    long long first = history(*r, 1)[0].id;
    rewrite(*r, "one", "def one():\n    return 11\n");
    commit(*r, "one returns 11");
    // Bob goes back to the first state: undoing Alice's committed change is his change now.
    r->set_agent("bob");
    rollback(*r, first);
    auto changes = work_changes(*r);
    CHECK(changes.size() == 1 && changes[0].by == "bob");
    auto c = commit(*r, "back to 1");
    CHECK(c.left.empty() && has(head_file(*r, "calc.py"), "return 1\n"));
  }
  fs::remove_all(dir);
}

// The hub locks per project, and only what a step changes: while something
// holds one project's lock (an agent's test run, say), other projects carry on,
// and clone-style object reads of the same project don't wait either. A pull
// stores its objects batch by batch, and one that was cut short leaves nothing
// the next pull skips.
TEST(hub_locks_per_project) {
  fs::path dir = temp_dir("hub_locks");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("one", "create", {});
    svc.handle("two", "create", {});
    InProcessHub hub(svc, "one");
    set_lock_transport_override(&hub);
    auto a = Repo::init(dir / "a", "one");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/one");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    commit(*a, "import");
    mark_verified(*a);
    push(*a, hub);
    std::string head = svc.handle("one", "refs", {})["branches"]["main"];

    auto held = svc.lock_state("one");
    auto other_project = std::async(std::launch::async, [&] { return svc.handle("two", "refs", {}); });
    auto reachable = std::async(std::launch::async, [&] { return svc.handle("one", "reachable", {{"from", head}}); });
    auto objects = std::async(std::launch::async, [&] { return svc.handle("one", "get_objects", {{"hashes", {head}}}); });
    auto same_project = std::async(std::launch::async, [&] { return svc.handle("one", "refs", {}); });
    auto ready = [](auto& f, int ms) { return f.wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready; };
    bool others_ran = ready(other_project, 5000) && ready(reachable, 5000) && ready(objects, 5000);
    bool change_waited = !ready(same_project, 300);
    held.unlock();
    CHECK(others_ran);
    CHECK(change_waited);
    CHECK(ready(same_project, 5000) && same_project.get()["branches"]["main"] == head);
    CHECK(reachable.get()["hashes"].size() > 10);
    CHECK(objects.get()["objects"].size() == 1);

    // B cloned before A's next commit; a pull of it was cut short after
    // storing just the new commit. The next pull fetches what that one lacks.
    auto b = Repo::init(dir / "b", "one");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/one");
    pull(*b, hub);
    Namespace ns = a->work_ns();
    auto e = add_def(*a, ns, "calc/ops.py", "", "", "def cube(a):\n    return a * a * a\n");
    commit_edits(*a, ns, {&e});
    auto c = commit(*a, "cube");
    mark_verified(*a);
    push(*a, hub);
    Object partial = a->store().must_get(c.commit);
    b->store().put(partial.kind, partial.body);
    auto pl = pull(*b, hub);
    CHECK(starts_with(pl["result"].get<std::string>(), "fast-forward"));
    CHECK(b->work_ns_hash() == a->work_ns_hash());
    CHECK(render_def(b->store(), resolve_name(*b, "cube").hash) == "def cube(a):\n    return a * a * a\n");
    set_lock_transport_override(nullptr);
  }
  fs::remove_all(dir);
}

// [import] ignore: a multi-line list with an exception; folder imports skip,
// and every way of writing a file into the store refuses, what it names.
TEST(import_ignore_is_enforced_everywhere) {
  fs::path dir = temp_dir("import_ignore");
  {
    Repo::init(dir / "p", "ig");
    std::string cfg = read_file(dir / "p/.hs/config.toml");
    cfg.replace(cfg.find("[import]"), 8,
                "[import]\nignore = [\n  \"*.npz\",        # arrays\n  \"out/**\",\n  \"!out/**/*.md\",\n]\n");
    write_file(dir / "p/.hs/config.toml", cfg);
    auto r = Repo::open(dir / "p");
    r->set_agent("importer");
    CHECK(r->config().ignore.size() == 3);
    CHECK(import_ignored(r->config(), "a/b/x.npz") == "*.npz");
    CHECK(import_ignored(r->config(), "x.npz") == "*.npz");
    CHECK(import_ignored(r->config(), "out/run1/data.bin") == "out/**");
    CHECK(import_ignored(r->config(), "out/run1/notes.md").empty());
    CHECK(import_ignored(r->config(), "src/x.py").empty());
    CHECK(import_ignored(r->config(), "layout/out.txt").empty());

    fs::path src = dir / "src";
    write_file(src / "calc.py", "def f():\n    return 1\n");
    write_file(src / "w.npz", "x");
    write_file(src / "out/r/data.bin", "y");
    write_file(src / "out/r/notes.md", "# notes\n");
    import_path(*r, src);
    Namespace ns = r->work_ns();
    CHECK(ns.files.count("calc.py") && ns.files.count("out/r/notes.md"));
    CHECK(!ns.files.count("w.npz") && !ns.files.count("out/r/data.bin"));
    // With a prefix the patterns match the stored path.
    write_file(dir / "lone/a.txt", "a");
    import_path(*r, dir / "lone", "out");
    CHECK(!r->work_ns().files.count("out/a.txt"));
    // A single file that a pattern names is refused.
    CHECK(throws([&] { import_path(*r, src / "w.npz"); }));

    McpServer mcp(*r);
    Hash before = r->work_ns_hash();
    auto one = tool_call(mcp, "hs_import_file", {{"file", "data/x.npz"}, {"base", ""}, {"encoding", "base64"},
                                                 {"content", base64_encode("abc")}, {"reason", "t"}});
    CHECK(one.error && one.says("[import] ignore") && one.says("*.npz"));
    auto batch = tool_call(mcp, "hs_import_files",
                           {{"files", json::array({{{"file", "ok.py"}, {"base", ""}, {"encoding", "utf8"}, {"content", "x = 1\n"}},
                                                   {{"file", "y.npz"}, {"base", ""}, {"encoding", "base64"}, {"content", base64_encode("b")}}})},
                            {"reason", "t"}});
    CHECK(batch.error && batch.says("y.npz") && batch.says("nothing imported"));
    CHECK(r->work_ns_hash() == before && !r->work_ns().files.count("ok.py"));
    auto blob = tool_call(mcp, "hs_write_blob", {{"file", "out/r/log.txt"}, {"original", ""}, {"code", "x"}, {"reason", "t"}});
    CHECK(blob.error && blob.says("out/**"));
    auto md = tool_call(mcp, "hs_write_blob", {{"file", "out/r/more.md"}, {"original", ""}, {"code", "x"}, {"reason", "t"}});
    CHECK(!md.error && r->work_ns().files.count("out/r/more.md"));
    auto code = tool_call(mcp, "hs_add_def", {{"file", "out/gen.py"}, {"code", "def g():\n    pass\n"}, {"reason", "t"}});
    CHECK(code.says("[import] ignore") && !r->work_ns().files.count("out/gen.py"));
  }
  fs::remove_all(dir);
}

static Hash file_hash(Repo& r, const std::string& path) { return r.work_ns().files.at(path).hash; }

// Purge: old versions of matching files go, with a record of who, when and
// why; the current version, and the same bytes under another path, stay.
TEST(cleanup_purges_old_versions_and_keeps_current) {
  fs::path dir = temp_dir("cleanup_purge");
  {
    auto r = Repo::init(dir / "p", "c");
    r->set_agent("cleaner");
    Store& s = r->store();
    fs::path src = dir / "src";
    write_file(src / "calc.py", "def add(a, b):\n    return a + b\n");
    write_file(src / "keep.bin", std::string("same\0", 5));
    write_file(src / "run/copy.bin", std::string("same\0", 5));  // the same bytes under a matching path
    write_file(src / "run/out.bin", std::string("v1\0", 3));
    import_path(*r, src);
    commit(*r, "first");
    Hash v1 = file_hash(*r, "run/out.bin"), same = file_hash(*r, "keep.bin");
    write_file(src / "run/out.bin", std::string("v2\0", 3));
    import_path(*r, src);
    commit(*r, "second");
    Hash v2 = file_hash(*r, "run/out.bin");
    write_file(src / "run/out.bin", std::string("v3\0", 3));
    import_path(*r, src);
    commit(*r, "third");
    Hash v3 = file_hash(*r, "run/out.bin");

    CleanupRequest q;
    q.paths = {"run/**"};
    q.unreachable = false;
    json plan = cleanup_plan(*r, q);
    CHECK(plan["purge"]["objects"] == 2);
    CHECK(plan["purge"]["still_present"]["count"] == 2);
    CHECK(plan["purge"]["history_steps"].get<int>() >= 2);
    CHECK(throws([&] { cleanup_apply(*r, q, plan["confirm"]); }));  // no reason
    q.reason = "drop old run outputs";
    CHECK(throws([&] { cleanup_apply(*r, q, "000000000000"); }));  // not the plan's token
    CleanupRequest other = q;
    other.unreachable = true;
    CHECK(throws([&] { cleanup_apply(*r, other, plan["confirm"]); }));  // other options: another plan
    json done = cleanup_apply(*r, q, plan["confirm"]);
    CHECK(done["deleted"] == 2 && done["action"] == "purge");
    CHECK(!s.has(v1) && !s.has(v2) && s.has(v3) && s.has(same));
    auto t = s.tombstone(v1);
    CHECK(t && t->kind == "blob" && t->reason == "drop old run outputs" && t->action == "purge");
    std::string msg;
    try {
      s.must_get(v1);
    } catch (const PurgedObject& e) {
      msg = e.what();
    }
    CHECK(msg.find("deleted by cleaner") != std::string::npos && msg.find("drop old run outputs") != std::string::npos);
    CHECK(throws([&] { cleanup_apply(*r, q, plan["confirm"]); }));  // done: the plan is different now

    json recs = deletion_records(s);
    CHECK(recs.size() == 1 && recs[0]["status"] == "done" && recs[0]["objects"] == 2);
    CHECK(recs[0]["actor"]["name"] == "cleaner" && recs[0]["actor"]["method"] == "declared" &&
          recs[0]["actor"]["verified"] == false);
    CHECK(recs[0]["reason"] == "drop old run outputs" && recs[0]["scope"]["paths"][0] == "run/**");
    bool logged = false;
    for (auto& e : history(*r, 5))
      if (e.step == "cleanup" && e.message.find("cleaner") != std::string::npos) logged = true;
    CHECK(logged);

    // The first commit still renders, without the deleted content; the current state renders whole.
    Commit c3 = load_commit(s, *r->head_commit());
    Hash c1 = load_commit(s, c3.parents[0]).parents[0];
    RenderResult old = render_to(*r, dir / "old", load_commit(s, c1).ns);
    CHECK(old.purged == 1 && old.purged_paths.size() == 1 && old.purged_paths[0] == "run/out.bin");
    CHECK(fs::exists(dir / "old/calc.py") && read_file(dir / "old/run/copy.bin") == std::string("same\0", 5));
    CHECK(!fs::exists(dir / "old/run/out.bin"));
    RenderResult now = render_to(*r, dir / "now");
    CHECK(now.purged == 0 && read_file(dir / "now/run/out.bin") == std::string("v3\0", 3));
    CHECK(!flatten(s, load_commit(s, c1).ns.empty() ? Namespace{} : load_namespace(s, load_commit(s, c1).ns)).empty());
  }
  fs::remove_all(dir);
}

// Unreachable objects go; the authority decides who may; a pull in progress
// holds a cleanup off.
TEST(cleanup_unreachable_and_who_may) {
  fs::path dir = temp_dir("cleanup_gc");
  {
    Repo::init(dir / "p", "g");
    std::string cfg = read_file(dir / "p/.hs/config.toml");
    cfg.replace(cfg.find("keep = 500"), 10, "keep = 2  ");
    write_file(dir / "p/.hs/config.toml", cfg);
    auto r = Repo::open(dir / "p");
    r->set_agent("gc-agent");
    Store& s = r->store();
    write_file(dir / "src/calc.py", "def add(a, b):\n    return a + b\n");
    import_path(*r, dir / "src");
    commit(*r, "code");
    write_file(dir / "big/huge.bin", std::string(5000, '\0'));
    import_path(*r, dir / "big", "scratch");
    Hash huge = file_hash(*r, "scratch/huge.bin");
    remove_files(*r, {"scratch"});
    for (int i = 0; i < 3; ++i) {
      write_file(dir / "more/n.txt", "step " + std::to_string(i));
      import_path(*r, dir / "more");
    }
    // The step that held huge.bin is no longer in the history: nothing retains it.
    CleanupRequest q;
    json plan = cleanup_plan(*r, q);
    CHECK(plan["unreachable"]["objects"].get<long long>() >= 1 && plan["unreachable"]["by_kind"]["blob"].get<long long>() >= 1);
    CHECK(plan["purge"]["objects"] == 0);
    q.reason = "drop leftovers";

    // Who may: a local store lets anyone (the record says the name was only declared) ...
    CHECK(local_authority().refusal(*r, r->actor(), "cleanup").empty());
    // ... a hub wants an orchestrator, checked.
    CHECK(!hub_authority().refusal(*r, Actor::declared("anyone"), "cleanup").empty());
    Actor worker, orch;
    worker.name = "FEAT-1", worker.method = "access_key", worker.verified = true, worker.role = "worker", worker.key_id = "k1";
    orch.name = "ork", orch.method = "access_key", orch.verified = true, orch.role = "orchestrator", orch.key_id = "k2";
    CHECK(!hub_authority().refusal(*r, worker, "cleanup").empty());
    CHECK(hub_authority().refusal(*r, orch, "cleanup").empty());
    r->set_authority(&hub_authority());
    CHECK(throws([&] { cleanup_apply(*r, q, plan["confirm"]); }));
    CHECK(deletion_records(s).empty());
    r->set_authority(nullptr);

    // A pull storing objects holds it off.
    s.set_ref("inflight/test", std::to_string(now_seconds()));
    CHECK(throws([&] { cleanup_apply(*r, q, plan["confirm"]); }));
    s.delete_ref("inflight/test");

    r->set_actor(orch);
    json done = cleanup_apply(*r, q, plan["confirm"]);
    CHECK(done["action"] == "gc" && done["deleted"].get<long long>() >= 1 && !s.has(huge));
    CHECK(s.tombstone(huge).has_value());
    json recs = deletion_records(s);
    CHECK(recs[0]["actor"]["verified"] == true && recs[0]["actor"]["role"] == "orchestrator" && recs[0]["actor"]["key"] == "k2");
    // Everything retained is still whole.
    RenderResult now = render_to(*r, dir / "now");
    CHECK(now.purged == 0 && fs::exists(dir / "now/calc.py") && fs::exists(dir / "now/n.txt"));
    // Every step still in the history can be rolled back to: what it replaced is kept.
    for (auto& e : history(*r, 10)) {
      Namespace then = work_rows_at(*r, e.id);
      for (auto& [path, entry] : then.files) CHECK(s.has(entry.hash));
    }
    // Recording the cleanup is itself a step: with keep = 2 it pushes the oldest
    // step out, and what only that step kept is unreachable from then on. A few
    // more runs take that, and then nothing is left over.
    size_t runs = 1;
    for (; runs < 5; ++runs) {
      json again = cleanup_plan(*r, CleanupRequest{});
      if (again["unreachable"]["objects"] == 0) break;
      CleanupRequest more;
      more.reason = "again";
      cleanup_apply(*r, more, again["confirm"]);
    }
    CHECK(cleanup_plan(*r, CleanupRequest{})["unreachable"]["objects"] == 0);
    CHECK(deletion_records(s).size() == runs);

    // A setting that isn't one refuses rather than guessing.
    std::string c2 = read_file(dir / "p/.hs/config.toml");
    write_file(dir / "p/.hs/config.toml", c2 + "\n[cleanup]\nwho = \"everyone\"\n");
    auto r2 = Repo::open(dir / "p");
    CHECK(r2->config().cleanup_who == "everyone");
    CHECK(!local_authority().refusal(*r2, orch, "cleanup").empty());
  }
  fs::remove_all(dir);
}

// On a hub: the hub's authority, its deletion records over the API, clients
// learning of the deletions on a pull, and pushes around deleted history.
TEST(hub_cleanup_reaches_clients) {
  fs::path dir = temp_dir("hub_cleanup");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);

    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    fs::path src = dir / "src";
    write_file(src / "calc.py", "def add(a, b):\n    return a + b\n");
    write_file(src / "data/r.bin", std::string("r1\0", 3));
    import_path(*a, src);
    commit(*a, "one");
    Hash v1 = file_hash(*a, "data/r.bin");
    mark_verified(*a);
    push(*a, hub);
    write_file(src / "data/r.bin", std::string("r2\0", 3));
    import_path(*a, src);
    commit(*a, "two");
    Hash v2 = file_hash(*a, "data/r.bin");
    mark_verified(*a);
    push(*a, hub);
    remove_files(*a, {"data"});
    commit(*a, "three: no data");
    mark_verified(*a);
    push(*a, hub);

    Workspace* ws = svc.workspace("demo");
    auto own = ws->connect("hub-console");
    CHECK(own.has_value());
    Repo& h = *own->repo;
    h.set_authority(&hub_authority());
    CleanupRequest q;
    q.paths = {"data/**"};
    q.unreachable = false;
    q.reason = "binaries do not belong in the store";
    json plan = cleanup_plan(h, q);
    CHECK(plan["purge"]["objects"] == 2);
    h.set_actor(Actor::declared("someone"));
    CHECK(throws([&] { cleanup_apply(h, q, plan["confirm"]); }));
    Actor orch;
    orch.name = "ork", orch.method = "access_key", orch.verified = true, orch.role = "orchestrator", orch.key_id = "k9";
    orch.issued_by = "user:admin";
    h.set_actor(orch);
    CHECK(cleanup_apply(h, q, plan["confirm"])["deleted"] == 2);
    json d = svc.handle("demo", "deletions", {});
    CHECK(d["deletions"].size() == 1 && d["deletions"][0]["actor"]["name"] == "ork" &&
          d["deletions"][0]["actor"]["issued_by"] == "user:admin");

    // A fresh clone learns what the hub deleted, and by whom.
    auto b = Repo::init(dir / "b", "demo");
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    json pr = pull(*b, hub);
    CHECK(pr["purged_on_hub"] == 2);
    auto t = b->store().tombstone(v1);
    CHECK(t && t->action == "hub" && t->describe().find("ork") != std::string::npos);
    CHECK(b->store().tombstone(v2).has_value() && b->store().refs_with_prefix("inflight/").empty());
    json brecs = deletion_records(b->store());
    CHECK(brecs.size() == 1 && brecs[0]["action"] == "hub" && brecs[0]["actor"]["name"] == "ork" && brecs[0]["objects"] == 2);
    Commit head = load_commit(b->store(), *b->head_commit());
    Hash first = load_commit(b->store(), head.parents[0]).parents[0];
    CHECK(render_to(*b, dir / "b-old", load_commit(b->store(), first).ns).purged == 1);
    CHECK(fs::exists(dir / "b-old/calc.py"));

    // Both clients still push: their new commits never need what the hub deleted.
    write_file(src / "calc.py", "def add(a, b):\n    return b + a\n");
    import_path(*a, src);
    commit(*a, "four");
    mark_verified(*a);
    CHECK(!throws([&] { push(*a, hub); }));
    CHECK(!throws([&] { pull(*b, hub); }));

    // A new state with bytes the hub deleted: the client still has them and
    // uploads them again, so the hub's state is whole.
    write_file(src / "data/r.bin", std::string("r1\0", 3));
    import_path(*a, src);
    CHECK(file_hash(*a, "data/r.bin") == v1);
    commit(*a, "five: r1 again");
    mark_verified(*a);
    CHECK(!throws([&] { push(*a, hub); }));
    auto e = Repo::init(dir / "e", "demo");
    e->set_agent("agent-e");
    set_remote(*e, "origin", "http://unused/demo");
    pull(*e, hub);
    CHECK(e->store().has(v1) && render_to(*e, dir / "d-now").purged == 0);
    CHECK(read_file(dir / "d-now/data/r.bin") == std::string("r1\0", 3));

    // History deleted here and never pushed can't be pushed: the hub lacks it.
    svc.handle("demo2", "create", {});
    InProcessHub hub2(svc, "demo2");
    auto c = Repo::init(dir / "c", "demo2");
    c->set_agent("agent-c");
    set_remote(*c, "origin", "http://unused/demo2");
    write_file(dir / "csrc/data/x.bin", std::string("x\0", 2));
    write_file(dir / "csrc/calc.py", "def add(a, b):\n    return a + b\n");
    import_path(*c, dir / "csrc");
    commit(*c, "with data");
    remove_files(*c, {"data"});
    commit(*c, "without");
    CleanupRequest cq;
    cq.paths = {"data/**"};
    cq.unreachable = false;
    cq.reason = "local only";
    cleanup_apply(*c, cq, cleanup_plan(*c, cq)["confirm"]);
    mark_verified(*c);
    std::string why;
    try {
      push(*c, hub2);
    } catch (std::exception& e) {
      why = e.what();
    }
    CHECK(why.find("deleted by agent-c") != std::string::npos && why.find("on the hub first") != std::string::npos);
    set_lock_transport_override(nullptr);
  }
  fs::remove_all(dir);
}

// ---- requirements: what was asked, as entries the code is built from ----------

namespace {
// A requirement written fully enough to be recorded.
json req_item(const std::string& title, int difficulty = 2, json depends = json::array()) {
  return {{"title", title},
          {"statement", "The calculator must " + title + ", so that callers get a correct result for every input."},
          {"checks", json::array({{{"text", "calling it with the documented inputs returns the documented outputs"}}})},
          {"brief", "The code is in calc/ops.py. To " + title + ": change the function there, keep its signature and "
                    "the other functions as they are, and run tests/test_ops.py to prove it."},
          {"difficulty", difficulty},
          {"difficulty_why", "one function in one file, nothing to decide"},
          {"depends", depends}};
}
bool needs_requirement(const std::function<void()>& f) {
  try {
    f();
  } catch (RequirementNeeded&) {
    return true;
  } catch (std::exception&) {
  }
  return false;
}
std::string refusal(const std::function<void()>& f) {
  try {
    f();
  } catch (std::exception& e) {
    return e.what();
  }
  return "";
}
json req_row(const json& list, const std::string& id) {
  for (auto& r : list["requirements"])
    if (r["id"] == id) return r;
  return nullptr;
}
bool has_event(const std::vector<Event>& events, const std::string& kind) {
  for (auto& e : events)
    if (e.kind == kind) return true;
  return false;
}
}  // namespace

// A prompt is recorded as it was given, with the requirements it breaks down
// into. One too thin for another agent to work from is refused, whole.
TEST(requirements_recorded_from_a_prompt) {
  fs::path dir = temp_dir("req_record");
  {
    auto r = Repo::init(dir / "p", "demo");
    r->set_agent("planner");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    const auto npos = std::string::npos;

    json thin = json::array({{{"title", "mul"}, {"statement", "fix it"}, {"brief", "see chat"}, {"difficulty", 9}}});
    std::string why = refusal([&] { record_requirements(*r, "make mul faster", "rich", "chat", thin); });
    CHECK(why.find("nothing was stored") != npos && why.find("checks:") != npos && why.find("brief:") != npos);
    CHECK(why.find("difficulty: a number from 1 to 5") != npos && why.find("statement:") != npos);
    CHECK(requirements(*r, {{"op", "list"}, {"all", true}})["requirements"].empty());
    // One good and one thin: neither is stored.
    json mixed = json::array({req_item("make mul faster"), thin[0]});
    CHECK(throws([&] { record_requirements(*r, "make mul faster", "rich", "chat", mixed); }));
    CHECK(requirements(*r, {{"op", "list"}, {"all", true}})["requirements"].empty());
    // Every requirement comes from a prompt.
    CHECK(throws([&] { record_requirements(*r, "", "rich", "chat", json::array({req_item("make mul faster")})); }));

    json items = json::array({req_item("make mul faster"), req_item("let add accept floats", 3, json::array({"#1"})),
                              req_item("document the calculator", 1)});
    items[2]["kind"] = "chore";
    json rec = record_requirements(*r, "Please make mul faster, then let add take floats. Document it.", "rich", "chat", items);
    CHECK(rec["prompt"] == 1 && rec["requirements"].size() == 3);
    CHECK(rec["requirements"][0]["id"] == "REQ-1" && rec["requirements"][1]["depends"][0] == "REQ-1");
    CHECK(rec["requirements"][0]["priority"] == 1 && rec["requirements"][2]["priority"] == 0);  // feature, chore

    json v = requirement_view(*r, "REQ-2");
    CHECK(v["prompt"]["text"].get<std::string>().find("let add take floats") != npos && v["prompt"]["author"] == "rich");
    CHECK(v["prompt"]["recorder"] == "planner" && v["requirement"]["recorder"] == "planner");
    CHECK(v["requirement"]["status"] == "open" && v["requirement"]["difficulty"] == 3);
    CHECK(v["requirement"]["next_work"] == "build" && v["state"] == "open: to build");
    CHECK(v["depends"][0]["id"] == "REQ-1" && v["depends"][0]["status"] == "open");
    CHECK(requirement_text(v).find("depends on: REQ-1") != npos);

    json l = requirements(*r, {{"op", "list"}});
    CHECK(l["policy"]["require"] == "off" && l["requirements"].size() == 3);
    CHECK(req_row(l, "REQ-1")["ready"] == true && req_row(l, "REQ-2")["ready"] == false);
    CHECK(req_row(l, "REQ-2")["waiting_on"][0].get<std::string>().find("REQ-1") != npos);
    CHECK(describe_requirement(req_row(l, "REQ-2")).find("waits for REQ-1") != npos);

    // Dependencies must exist and must not go round.
    json cyc = json::array({req_item("first of a circle", 2, json::array({"#2"})),
                            req_item("second of a circle", 2, json::array({"#1"}))});
    CHECK(refusal([&] { record_requirements(*r, "P-1", "", "", cyc); }).find("through the others") != npos);
    CHECK(throws([&] { record_requirements(*r, "P-1", "", "", json::array({req_item("x y", 2, json::array({"REQ-99"}))})); }));
    CHECK(throws([&] { record_requirements(*r, "P-7", "", "", json::array({req_item("make sub faster")})); }));  // no such prompt
    // More requirements for a prompt recorded before; an id of one's own.
    json more = json::array({req_item("make sub faster too")});
    more[0]["id"] = "FEAT-9";
    json added = record_requirements(*r, "P-1", "", "", more);
    CHECK(added["prompt"] == 1 && added["requirements"][0]["id"] == "FEAT-9");
    CHECK(throws([&] { record_requirements(*r, "P-1", "", "", more); }));  // the id is taken
    CHECK(requirements(*r, {{"op", "list"}, {"prompt", 1}})["requirements"].size() == 4);

    // Amending: the result must still be a work order; what changed is on the pad.
    CHECK(throws([&] { requirements(*r, {{"op", "amend"}, {"id", "REQ-3"}, {"fields", {{"brief", "tbd"}}}}); }));
    CHECK(throws([&] { requirements(*r, {{"op", "amend"}, {"id", "REQ-1"}, {"fields", {{"depends", json::array({"REQ-2"})}}}}); }));
    json am = requirements(*r, {{"op", "amend"}, {"id", "REQ-3"}, {"fields", {{"difficulty", 2}, {"priority", 5}}}});
    CHECK(am["requirement"]["difficulty"] == 2 && am["requirement"]["priority"] == 5);
    CHECK(am["pad"].dump().find("amended by planner: difficulty, priority") != npos);
    // Dropped ones are finished business: listed only when asked for.
    CHECK(throws([&] { requirements(*r, {{"op", "drop"}, {"id", "FEAT-9"}}); }));  // a reason is needed
    requirements(*r, {{"op", "drop"}, {"id", "FEAT-9"}, {"reason", "sub is fast enough already"}});
    CHECK(requirements(*r, {{"op", "list"}})["requirements"].size() == 3);
    CHECK(requirements(*r, {{"op", "list"}, {"all", true}})["requirements"].size() == 4);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// Served to agents asking for work; locked for the one that takes it for as
// long as it keeps it open; resumed, with its scratch pad, by the next.
TEST(requirement_claimed_kept_open_and_resumed) {
  fs::path dir = temp_dir("req_claim");
  {
    auto r = Repo::init(dir / "p", "demo");
    r->set_agent("planner");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    const auto npos = std::string::npos;
    json items = json::array({req_item("make mul faster"), req_item("let add accept floats", 2, json::array({"#1"})),
                              req_item("stop div dividing by zero", 4)});
    items[2]["kind"] = "bug";  // goes first, but it is hard
    record_requirements(*r, "Make mul faster, let add take floats, and fix the crash in div.", "rich", "chat", items);

    // An agent that takes nothing harder than 3 is given the feature, not the bug.
    r->set_agent("agent-a");
    json c = claim_requirement(*r, "", 0, 3);
    CHECK(c["requirement"]["id"] == "REQ-1" && c["requirement"]["status"] == "claimed");
    CHECK(c["requirement"]["holder"] == "agent-a" && c["resumed"] == false && c["requirement"]["attempts"] == 1);
    CHECK(c["work"] == "build" && c["next"].get<std::string>().find("BUILD") != npos);
    CHECK(c["next"].get<std::string>().find("scratch pad") != npos);
    CHECK(c["prompt"]["text"].get<std::string>().find("fix the crash in div") != npos);
    // It is the agent's work item: its locks say what they are for.
    CHECK(current_work_id(*r) == "REQ-1" && coordination(*r)->work("REQ-1")->title == "make mul faster");
    IndexRow mul = resolve_name(*r, "mul");
    CHECK(acquire_lock(*r, mul.lineage, mul.qname).work == "REQ-1");
    // One requirement at a time; asking again gives the same one back.
    CHECK(refusal([&] { claim_requirement(*r, "REQ-3"); }).find("one requirement at a time") != npos);
    json again = claim_requirement(*r, "");
    CHECK(again["requirement"]["id"] == "REQ-1" && again["resumed"] == true && again["requirement"]["attempts"] == 1);

    // Nobody else is given it, and what depends on it waits.
    r->set_agent("agent-b");
    CHECK(refusal([&] { claim_requirement(*r, "REQ-1"); }).find("held by agent-a") != npos);
    CHECK(refusal([&] { claim_requirement(*r, "REQ-2"); }).find("depends on REQ-1") != npos);
    json none = claim_requirement(*r, "", 0, 3);
    CHECK(none["none"] == true && none["waiting"][0]["id"] == "REQ-2");
    CHECK(none["held_by_others"] == 1 && none["outside_difficulty"] == 1);
    CHECK(throws([&] { check_requirement(*r, "REQ-1", 1, true, "it works, I saw it myself"); }));  // not the holder

    // The holder works: a change saved (not committed), and the pad kept current.
    r->set_agent("agent-a");
    Namespace ns = r->work_ns();
    auto e = replace_def(*r, ns, mul.qname, "def mul(a, b):\n    return b * a\n", "", "faster");
    CHECK(e.ok);
    commit_edits(*r, ns, {&e});
    requirements(*r, {{"op", "note"}, {"text", "plan: swap the operands in mul. Saved in the store, not committed. "
                                               "Next: run tests/test_ops.py"}});
    CHECK(throws([&] { requirements(*r, {{"op", "note"}, {"text", "  "}}); }));
    // Every sign of work renews the claim: here, what each lock and save asks.
    r->store().exec("UPDATE requirement SET expires = expires - 1500 WHERE id = 'REQ-1'");
    long long before = requirement_view(*r, "REQ-1")["requirement"]["expires"].get<long long>();
    CHECK(requirement_gate(*r).held == "REQ-1");
    CHECK(requirement_view(*r, "")["requirement"]["expires"].get<long long>() >= before + 1400);
    r->store().exec("UPDATE requirement SET expires = expires - 1500 WHERE id = 'REQ-1'");
    CHECK(requirements(*r, {{"op", "keep"}})["expires_in_seconds"] == 1800);

    // The agent goes away. Its claim lapses; the next agent is given the
    // requirement with all it left.
    r->store().exec("UPDATE requirement SET expires = 1 WHERE id = 'REQ-1'");
    r->set_agent("agent-b");
    json got = claim_requirement(*r, "", 0, 3);
    CHECK(got["requirement"]["id"] == "REQ-1" && got["requirement"]["attempts"] == 2);
    CHECK(got["requirement"]["last_holder"] == "agent-a" && got["resumed"] == false);
    CHECK(got["pad"].dump().find("swap the operands in mul") != npos && got["pad"].dump().find("lapsed") != npos);
    CHECK(got["left_uncommitted"]["by"] == "agent-a" && got["left_uncommitted"].dump().find("mul") != npos);
    CHECK(got["next"].get<std::string>().find("worked on before") != npos);
    CHECK(current_work_id(*r) == "REQ-1" && coordination(*r)->work("REQ-1")->owner == "agent-b");
    // The one before no longer holds it.
    r->set_agent("agent-a");
    CHECK(requirement_gate(*r).held.empty());
    CHECK(throws([&] { requirements(*r, {{"op", "keep"}}); }));
    // Whoever recorded it is told.
    r->set_agent("planner");
    auto lapsed = inbox(*r, true);
    CHECK(has_event(lapsed, "requirement_lapsed") && describe_event(lapsed.back()).find("lapsed") != npos);

    // Giving it up needs a handoff note; it is open again and no longer the agent's work item.
    r->set_agent("agent-b");
    CHECK(throws([&] { release_requirement(*r, "", "", false); }));
    json rel = release_requirement(*r, "", "nothing more done: mul is swapped in the store by agent-a, tests not run yet", false);
    CHECK(rel["requirement"]["status"] == "open" && rel["pad"].dump().find("handoff: nothing more done") != npos);
    CHECK(r->store().ref("workitem/agent-b").value_or("").empty());

    // Blocked on a question for a person: nobody is given it until it is answered.
    claim_requirement(*r, "REQ-1");
    CHECK(throws([&] { requirements(*r, {{"op", "block"}, {"question", "?"}}); }));
    json bl = requirements(*r, {{"op", "block"}, {"question", "Should mul keep accepting strings (\"ab\" * 2)? The swap changes that."}});
    CHECK(bl["requirement"]["status"] == "blocked" && bl["requirement"]["holder"] == "");
    r->set_agent("agent-c");
    CHECK(claim_requirement(*r, "", 0, 3)["blocked"] == 1);
    CHECK(refusal([&] { claim_requirement(*r, "REQ-1"); }).find("waiting for an answer") != npos);
    r->set_agent("planner");
    auto asked = inbox(*r, true);
    CHECK(has_event(asked, "requirement_blocked") && describe_event(asked.back()).find("hs req unblock REQ-1") != npos);
    CHECK(throws([&] { requirements(*r, {{"op", "unblock"}, {"id", "REQ-1"}}); }));  // the answer is needed
    json ub = requirements(*r, {{"op", "unblock"}, {"id", "REQ-1"}, {"answer", "No: numbers only, strings may fail."}});
    CHECK(ub["requirement"]["status"] == "open" && ub["pad"].dump().find("numbers only") != npos);
    r->set_agent("agent-c");
    CHECK(claim_requirement(*r, "", 0, 3)["requirement"]["attempts"] == 4);
    // An orchestrator can take it from an agent that is known to be gone.
    r->set_agent("planner");
    CHECK(throws([&] { release_requirement(*r, "REQ-1", "", true); }));
    CHECK(release_requirement(*r, "REQ-1", "agent-c was stopped by its orchestrator before it began", true)["requirement"]["status"] == "open");
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// With [requirements] require = "block" nothing changes the project unless
// the agent holds a requirement, and what it commits is recorded under it:
// implemented, by whom, when and in which commit; landed once verified.
TEST(requirements_gate_changes_and_record_them) {
  fs::path dir = temp_dir("req_gate");
  {
    auto r = Repo::init(dir / "p", "demo");
    r->set_agent("planner");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    CHECK(read_file(r->hs_dir() / "config.toml").find("[requirements]") != std::string::npos);
    write_file(r->hs_dir() / "config.toml", read_file(r->hs_dir() / "config.toml") +
                                                "\n[requirements]\nrequire = \"block\"\nclaim_minutes = 10\n");
    r = Repo::open(r->root());
    const auto npos = std::string::npos;

    r->set_agent("agent-a");
    IndexRow mul = resolve_name(*r, "mul");
    std::string why = refusal([&] { acquire_lock(*r, mul.lineage, mul.qname); });
    CHECK(why.find("needs a requirement") != npos && why.find("hs req next") != npos && why.find("Nothing was changed") != npos);
    CHECK(needs_requirement([&] { acquire_lock(*r, mul.lineage, mul.qname); }));
    Hash untouched = r->work_ns_hash();
    {
      Namespace ns = r->work_ns();
      auto e = replace_def(*r, ns, mul.qname, "def mul(a, b):\n    return b * a\n", "", "faster");
      CHECK(e.ok && needs_requirement([&] { commit_edits(*r, ns, {&e}); }));
    }
    LayoutMove up;
    up.blocks = {mul.qname};
    up.up = 1;
    CHECK(needs_requirement([&] { move_blocks(*r, {up}, "", MoveLock{}); }));
    CHECK(needs_requirement([&] { commit_work(*r, "nothing"); }));
    CHECK(needs_requirement([&] { link_tests(*r, mul.qname, {"tests/test_ops.py:test_mul"}); }));
    CHECK(r->work_ns_hash() == untouched);
    {  // a note is kept beside the code and changes none of it
      Namespace ns = r->work_ns();
      add_note(*r, ns, mul.qname, 1, 1, "the operands commute");
      CHECK(!throws([&] { r->set_work_ns(ns, "note", "note on mul"); }));
    }

    // Recording what was asked is always possible; then an agent takes one.
    r->set_agent("planner");
    json items = json::array({req_item("make mul faster"), req_item("let add accept floats", 2, json::array({"#1"}))});
    items[0]["checks"].push_back({{"text", "the existing test of mul still passes after the change"},
                                  {"test", "tests/test_ops.py:test_mul"}});
    record_requirements(*r, "Make mul faster, then let add take floats.", "rich", "chat", items);
    r->set_agent("agent-a");
    json c = claim_requirement(*r, "");
    long long left = c["requirement"]["expires_in_seconds"].get<long long>();
    CHECK(c["requirement"]["id"] == "REQ-1" && left > 500 && left <= 600);  // claim_minutes = 10
    LockInfo held = acquire_lock(*r, mul.lineage, mul.qname);
    CHECK(held.work == "REQ-1");
    Namespace ns = r->work_ns();
    auto e = replace_def(*r, ns, mul.qname, "def mul(a, b):\n    return b * a\n", "", "faster");
    commit_edits(*r, ns, {&e}, "faster mul");

    // What is handed on is what is committed; a build is finished with a commit made for it.
    CHECK(refusal([&] { finish_requirement(*r, "", "done", false); }).find("uncommitted change") != npos);
    auto wc = commit_work(*r, "mul: operands swapped");
    CHECK(wc.requirement == "REQ-1" && wc.warning.empty());
    json v = requirement_view(*r, "");  // the one it holds
    CHECK(v["changes"].size() == 1 && v["changes"][0]["commit"] == wc.result.commit);
    CHECK(v["changes"][0]["names"].dump().find("mul") != npos && v["changes"][0]["summary"] == "mul: operands swapped");
    // The builder does not judge its own work.
    CHECK(refusal([&] { check_requirement(*r, "", 1, true, "mul(2, 3) == 6 in a Python shell"); }).find("judged by its evaluator") != npos);
    json built = finish_requirement(*r, "", "swapped the operands", false);
    CHECK(built["done"] == "build" && built["requirement"]["status"] == "open" && built["requirement"]["built_by"] == "agent-a");
    CHECK(built["requirement"]["next_work"] == "tests" && built["requirement"]["implemented"] == 0);
    CHECK(built["next"].get<std::string>().find("tests are still to be written") != npos);
    CHECK(r->store().ref("workitem/agent-a").value_or("").empty());
    // The gate is shut again until it takes the next piece of work.
    IndexRow add = resolve_name(*r, "add");
    CHECK(requirement_gate(*r).held.empty() && needs_requirement([&] { acquire_lock(*r, add.lineage, add.qname); }));
  }
  {
    // "warn": the commit goes through and says it was made for no requirement.
    auto r = Repo::init(dir / "w", "demo");
    r->set_agent("agent-a");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    auto off = commit_work(*r, "import");
    CHECK(off.warning.empty() && off.requirement.empty());  // "off": nothing said
    write_file(r->hs_dir() / "config.toml", read_file(r->hs_dir() / "config.toml") + "\n[requirements]\nrequire = \"warn\"\n");
    r = Repo::open(r->root());
    r->set_agent("agent-a");
    IndexRow mul = resolve_name(*r, "mul");
    acquire_lock(*r, mul.lineage, mul.qname);
    Namespace ns = r->work_ns();
    auto e = replace_def(*r, ns, mul.qname, "def mul(a, b):\n    return b * a\n", "", "faster");
    commit_edits(*r, ns, {&e});
    auto wc = commit_work(*r, "mul: operands swapped");
    CHECK(wc.warning.find("for no requirement") != std::string::npos && wc.requirement.empty());
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// A requirement is three pieces of work handed out one by one: it is built,
// its tests are written (by the builder or another agent), and an agent that
// did neither runs those tests and judges every check. Not passed: it goes
// back with the findings. Passed: it is implemented.
TEST(requirement_built_tested_and_evaluated) {
  fs::path dir = temp_dir("req_stages");
  {
    auto r = Repo::init(dir / "p", "demo");
    r->set_agent("planner");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    const std::string config = read_file(r->hs_dir() / "config.toml") + "\n[requirements]\nrequire = \"block\"\n";
    // How the tests of this project "run": every one passes, or every one fails.
    auto tests_pass = [&](bool pass, const char* agent) {
      write_file(r->hs_dir() / "config.toml", config + "\n[tests]\npython = \"" + (pass ? "echo {tests}" : "exit 1") + "\"\n");
      r = Repo::open(r->root());
      r->set_agent(agent);
    };
    tests_pass(true, "planner");
    const auto npos = std::string::npos;
    json items = json::array({req_item("make mul faster"), req_item("let add accept floats", 2, json::array({"#1"}))});
    items[0]["checks"].push_back({{"text", "the existing test of mul still passes after the change"}});
    record_requirements(*r, "Make mul faster, then let add take floats.", "rich", "chat", items);

    // agent-a builds it.
    r->set_agent("agent-a");
    json c = claim_requirement(*r, "");
    CHECK(c["work"] == "build" && c["requirement"]["id"] == "REQ-1");
    IndexRow mul = resolve_name(*r, "mul");
    auto change_mul = [&](const std::string& body, const std::string& message) {
      IndexRow now = resolve_name(*r, "mul");
      acquire_lock(*r, now.lineage, now.qname);
      Namespace ns = r->work_ns();
      auto e = replace_def(*r, ns, now.qname, "def mul(a, b):\n    return " + body + "\n", "", "faster");
      commit_edits(*r, ns, {&e}, message);
      return commit_work(*r, message);
    };
    CHECK(refusal([&] { finish_requirement(*r, "", "nothing yet", false); }).find("no change on record") != npos);
    change_mul("b * a", "mul: operands swapped");
    json built = finish_requirement(*r, "", "swapped the operands", false);
    CHECK(built["done"] == "build" && built["requirement"]["next_work"] == "tests");

    // An agent that only evaluates finds nothing yet; the next agent that asks writes the tests.
    r->set_agent("agent-c");
    json early = claim_requirement(*r, "", 0, 0, {"evaluate"});
    CHECK(early["none"] == true && early["other_work"] == 1);
    CHECK(throws([&] { claim_requirement(*r, "", 0, 0, {"review"}); }));  // no such kind of work
    r->set_agent("agent-b");
    json t = claim_requirement(*r, "");
    CHECK(t["work"] == "tests" && t["requirement"]["id"] == "REQ-1" && t["next"].get<std::string>().find("WRITE ITS TESTS") != npos);
    CHECK(t["state"].get<std::string>().find("to write its tests") != npos && t["state"].get<std::string>().find("built by agent-a") != npos);
    CHECK(refusal([&] { finish_requirement(*r, "", "", false); }).find("while a check has none") != npos);
    CHECK(refusal([&] { set_requirement_tests(*r, "", 1, {"calc/ops.py:mul"}); }).find("not a test definition") != npos);
    CHECK(refusal([&] { set_requirement_tests(*r, "", 1, {"tests/test_ops.py:test_nothing"}); }).find("not in the store") != npos);
    CHECK(throws([&] { set_requirement_tests(*r, "", 3, {"test_mul"}); }));  // there is no third check
    set_requirement_tests(*r, "", 1, {"test_mul"});
    json named = set_requirement_tests(*r, "", 2, {"tests/test_ops.py:test_mul", "tests/test_ops.py:test_add"});
    CHECK(named["requirement"]["checks"][0]["tests"][0] == "tests/test_ops.py:test_mul");
    CHECK(named["requirement"]["checks"][1]["tests"].size() == 2 && named["pad"].dump().find("named the tests of check 2") != npos);
    CHECK(throws([&] { check_requirement(*r, "", 1, true, ""); }));  // nor does who wrote the tests judge
    json tested = finish_requirement(*r, "", "the existing tests of mul and add show both checks", false);
    CHECK(tested["done"] == "tests" && tested["requirement"]["tests_by"] == "agent-b");
    CHECK(tested["requirement"]["next_work"] == "evaluate" && tested["requirement"]["status"] == "open");
    CHECK(tested["next"].get<std::string>().find("That cannot be you") != npos);

    // It is evaluated as everyone gets it: once its commits are on the shared branch.
    r->set_agent("agent-c");
    json wait = claim_requirement(*r, "");
    CHECK(wait["none"] == true && wait["waiting"][0]["waiting_on"][0].get<std::string>().find("not on the shared branch") != npos);
    land_verified(*r);  // what a passing hs verify does (with a hub: an accepted push)
    // And not by who built it or wrote its tests.
    for (const char* worker : {"agent-a", "agent-b"}) {
      r->set_agent(worker);
      CHECK(refusal([&] { claim_requirement(*r, "REQ-1"); }).find("did neither") != npos);
      json none = claim_requirement(*r, "");
      CHECK(none["none"] == true && none["waiting"][0]["waiting_on"][0].get<std::string>().find("did neither") != npos);
    }
    tests_pass(false, "agent-c");
    json e = claim_requirement(*r, "", 0, 0, {"evaluate"});
    CHECK(e["work"] == "evaluate" && e["next"].get<std::string>().find("EVALUATE") != npos);
    // An evaluator changes nothing, and judges only what it ran itself.
    std::string no = refusal([&] { acquire_lock(*r, mul.lineage, mul.qname); });
    CHECK(no.find("to evaluate it") != npos && needs_requirement([&] { acquire_lock(*r, mul.lineage, mul.qname); }));
    CHECK(refusal([&] { check_requirement(*r, "", 1, true, ""); }).find("not run by you") != npos);
    CHECK(refusal([&] { finish_requirement(*r, "", "", false); }).find("no verdict") != npos);
    CHECK(throws([&] { set_requirement_tests(*r, "", 1, {"test_add"}); }));
    json ran = run_requirement_tests(*r, "");
    CHECK(ran["results"].size() == 2 && ran["results"][0]["status"] == "failed" && ran["pad"].dump().find("not passed: ") != npos);
    CHECK(ran["requirement"]["run"]["tests/test_ops.py:test_mul"]["status"] == "failed");
    CHECK(refusal([&] { check_requirement(*r, "", 1, true, "looks right to me"); }).find("cannot pass") != npos);
    CHECK(throws([&] { check_requirement(*r, "", 1, false, ""); }));  // a failure needs what was found
    check_requirement(*r, "", 1, false, "test_mul fails: mul(4, 3) returned 7, expected 12");
    json judged = check_requirement(*r, "", 2, false, "test_mul and test_add both fail in my run");
    CHECK(judged["requirement"]["checks"][0]["met"] == false && judged["requirement"]["checks"][0]["by"] == "agent-c");
    CHECK(requirement_text(judged).find("[FAILED]") != npos && requirement_text(judged).find("[failed]") != npos);
    std::string fails = refusal([&] { finish_requirement(*r, "", "", false); });
    CHECK(fails.find("does not pass") != npos && fails.find("hs req reject") != npos);
    CHECK(throws([&] { reject_requirement(*r, "", "", "mul(4, 3) returned 7 where 12 is expected"); }));  // back to what?
    CHECK(throws([&] { reject_requirement(*r, "", "build", "bad"); }));                                // what was found?
    json back = reject_requirement(*r, "", "build", "mul(4, 3) returns 7 where test_mul expects 12: the swap is not a product");
    CHECK(back["requirement"]["status"] == "open" && back["requirement"]["next_work"] == "build");
    CHECK(back["requirement"]["round"] == 2 && back["requirement"]["tests_by"] == "agent-b");
    CHECK(back["requirement"]["checks"][0].value("time", 0LL) == 0 && back["requirement"]["run"].empty());
    CHECK(back["pad"].dump().find("evaluation 1 did not pass") != npos && back["pad"].dump().find("[FAILED]") != npos);
    CHECK(back["state"].get<std::string>().find("after 1 evaluation(s) that did not pass") != npos);

    // The builder is told, and whoever takes it builds from the findings.
    r->set_agent("agent-a");
    auto told = inbox(*r, true);
    CHECK(has_event(told, "requirement_rejected") && describe_event(told.back()).find("returns 7") != npos);
    json again = claim_requirement(*r, "");
    CHECK(again["work"] == "build" && again["next"].get<std::string>().find("sent it back") != npos);
    CHECK(refusal([&] { finish_requirement(*r, "", "it was right", false); }).find("since it was sent back") != npos);
    change_mul("a * b", "mul: a product again");
    json rebuilt = finish_requirement(*r, "", "one multiplication", false);
    CHECK(rebuilt["requirement"]["next_work"] == "evaluate");  // its tests stand
    land_verified(*r);

    // The same evaluator may look again; this time the tests pass.
    tests_pass(true, "agent-c");
    json e2 = claim_requirement(*r, "");
    CHECK(e2["work"] == "evaluate" && e2["requirement"]["round"] == 2);
    json ran2 = run_requirement_tests(*r, "");
    CHECK(ran2["results"].size() == 2 && ran2["results"][0]["status"] == "passed" && ran2["results"][1]["status"] == "passed");
    check_requirement(*r, "", 1, true, "");
    json ok = check_requirement(*r, "", 2, true, "test_mul compares mul(4, 3) with 12: it shows the check");
    CHECK(ok["requirement"]["checks"][0]["evidence"].get<std::string>().find("passed: tests/test_ops.py:test_mul (run by agent-c)") != npos);
    CHECK(ok["requirement"]["checks"][1]["evidence"].get<std::string>().find("it shows the check") != npos);
    json done = finish_requirement(*r, "", "both checks hold", false);
    CHECK(done["done"] == "evaluate" && done["requirement"]["status"] == "implemented");
    CHECK(done["requirement"]["implemented_by"] == "agent-a" && done["requirement"]["tests_by"] == "agent-b");
    CHECK(done["requirement"]["evaluated_by"] == "agent-c" && done["requirement"]["landed"].get<long long>() > 0);
    CHECK(done["requirement"]["implemented"].get<long long>() > 0 && !done["requirement"]["commit"].get<std::string>().empty());
    CHECK(done["state"].get<std::string>().find("built by agent-a, tests by agent-b, evaluated by agent-c") != npos);
    CHECK(coordination(*r)->work("REQ-1")->status == "done");
    r->set_agent("planner");
    CHECK(has_event(inbox(*r, true), "requirement_implemented"));

    // What depends on it is served from here.
    r->set_agent("agent-b");
    json next = claim_requirement(*r, "");
    CHECK(next["requirement"]["id"] == "REQ-2" && next["work"] == "build" && next["depends"][0]["landed"] == true);
    // Found wrong later: reopened, to be built, tested and evaluated again.
    r->set_agent("planner");
    CHECK(throws([&] { requirements(*r, {{"op", "reopen"}, {"id", "REQ-1"}}); }));
    json ro = requirements(*r, {{"op", "reopen"}, {"id", "REQ-1"}, {"reason", "mul(\"ab\", 2) now fails; it must not"}});
    CHECK(ro["requirement"]["status"] == "open" && ro["requirement"]["next_work"] == "build" && ro["requirement"]["landed"] == 0);
    CHECK(ro["pad"].dump().find("reopened by planner") != npos && ro["changes"].size() == 2);  // the history stays
  }
  {
    // One agent on its own project ([requirements] evaluator = "any") does all
    // three; having named the tests while building, the tests are done with it.
    auto r = Repo::init(dir / "solo", "demo");
    r->set_agent("solo");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    write_file(r->hs_dir() / "config.toml", read_file(r->hs_dir() / "config.toml") +
                                                "\n[requirements]\nevaluator = \"any\"\n[tests]\npython = \"echo {tests}\"\n");
    r = Repo::open(r->root());
    r->set_agent("solo");
    record_requirements(*r, "Make mul faster.", "rich", "chat", json::array({req_item("make mul faster")}));
    CHECK(requirements(*r, {{"op", "list"}})["policy"]["evaluator"] == "any");
    claim_requirement(*r, "");
    set_requirement_tests(*r, "", 1, {"test_mul"});
    json built = finish_requirement(*r, "", "mul is one loop of additions already: nothing faster wanted", true);
    CHECK(built["requirement"]["tests_by"] == "solo" && built["requirement"]["next_work"] == "evaluate");
    CHECK(built["pad"].dump().find("Its tests are written too") != std::string::npos);
    CHECK(claim_requirement(*r, "")["work"] == "evaluate");
    run_requirement_tests(*r, "");
    check_requirement(*r, "", 1, true, "");
    CHECK(finish_requirement(*r, "", "", false)["requirement"]["status"] == "implemented");
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// With a hub, the hub keeps the requirements and its setting is the one that
// counts; it refuses a push that brings a commit recorded under none. A hub
// from before requirements is worked with as before.
TEST(requirements_over_hub) {
  fs::path dir = temp_dir("req_hub");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    struct ClearTransport { ~ClearTransport() { set_lock_transport_override(nullptr); forget_requirement_gate(); } } clear_transport;
    Repo* shared = backend->project("demo", false)->native_repo();
    const std::string base_config = read_file(shared->hs_dir() / "config.toml");
    auto hub_requires = [&](const std::string& mode) {
      write_file(shared->hs_dir() / "config.toml", base_config + "\n[requirements]\nrequire = \"" + mode + "\"\n# " +
                                                       new_uuid() + "\n");
      forget_requirement_gate();
    };
    const auto npos = std::string::npos;

    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("agent-a");
    set_remote(*a, "origin", "http://unused/demo");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    commit(*a, "import");
    mark_verified(*a);
    push(*a, hub);
    auto b = Repo::init(dir / "b", "demo");
    // A clone's own setting plays no part.
    write_file(b->hs_dir() / "config.toml", read_file(b->hs_dir() / "config.toml") + "\n[requirements]\nrequire = \"block\"\n");
    b = Repo::open(b->root());
    b->set_agent("agent-b");
    set_remote(*b, "origin", "http://unused/demo");
    pull(*b, hub);
    IndexRow mul = resolve_name(*a, "mul");
    CHECK(requirement_gate(*b).require == "off");

    // A change made and committed while the hub asked for nothing...
    acquire_lock(*a, mul.lineage, mul.qname);
    Namespace ns = a->work_ns();
    auto e = replace_def(*a, ns, mul.qname, "def mul(a, b):\n    return b * a\n", "", "faster");
    commit_edits(*a, ns, {&e});
    auto wc = commit_work(*a, "mul: operands swapped");
    // ...is refused by the push once the hub builds only from requirements.
    hub_requires("block");
    mark_verified(*a);
    std::string why = refusal([&] { push(*a, hub); });
    CHECK(why.find("not recorded under a requirement") != npos && why.find(short_hash(wc.result.commit)) != npos);
    IndexRow addb = resolve_name(*b, "add");
    CHECK(needs_requirement([&] { acquire_lock(*b, addb.lineage, addb.qname); }));

    // Recorded on the hub, claimed, and the commit recorded under it: accepted.
    record_requirements(*a, "Make mul faster.", "rich", "chat", json::array({req_item("make mul faster")}));
    {
      Stmt on_hub(shared->store().db(), "SELECT COUNT(*) FROM requirement");
      Stmt here(a->store().db(), "SELECT COUNT(*) FROM requirement");
      CHECK(on_hub.step() && on_hub.integer(0) == 1 && here.step() && here.integer(0) == 0);
    }
    CHECK(requirements(*b, {{"op", "list"}})["policy"]["require"] == "block");
    claim_requirement(*a, "REQ-1");
    CHECK(refusal([&] { claim_requirement(*b, "REQ-1"); }).find("held by agent-a") != npos);
    requirements(*a, {{"op", "change"}, {"commit", wc.result.commit}, {"summary", "mul: operands swapped"}});
    CHECK(!throws([&] { push(*a, hub); }));
    // Built by one agent, its tests named by another, and evaluated by a third:
    // the hub hands each piece out, and knows who did which.
    json built = finish_requirement(*a, "", "swapped the operands", false);
    CHECK(built["done"] == "build" && built["next"].get<std::string>().find("hs_push") != npos);
    json row = req_row(requirements(*b, {{"op", "list"}}), "REQ-1");
    CHECK(row["next_work"] == "tests" && row["built_by"] == "agent-a" && row["ready"] == true);
    json t = claim_requirement(*b, "");
    CHECK(t["work"] == "tests" && t["requirement"]["id"] == "REQ-1");
    set_requirement_tests(*b, "", 1, {"test_mul"});
    CHECK(finish_requirement(*b, "", "test_mul shows it", false)["requirement"]["next_work"] == "evaluate");
    // Its change is on the hub already, so it can be evaluated at once - not by them.
    CHECK(claim_requirement(*a, "")["none"] == true && claim_requirement(*b, "")["none"] == true);
    row = req_row(requirements(*a, {{"op", "list"}}), "REQ-1");
    CHECK(row["ready"] == false && row["waiting_on"][0].get<std::string>().find("did neither") != npos);
    b->set_agent("agent-c");
    forget_requirement_gate();
    json ev = claim_requirement(*b, "");
    CHECK(ev["work"] == "evaluate" && ev["requirement"]["holder"] == "agent-c");
    CHECK(needs_requirement([&] { acquire_lock(*b, addb.lineage, addb.qname); }));  // an evaluator changes nothing
    release_requirement(*b, "", "evaluation not begun: the tests were not run yet", false);
    b->set_agent("agent-b");
    forget_requirement_gate();

    // A hub from before requirements: locks and saves work as before, and
    // asking for requirements says what is missing.
    struct OldHub : HubTransport {
      HubTransport& hub;
      explicit OldHub(HubTransport& h) : hub(h) {}
      nlohmann::json call(const std::string& op, const nlohmann::json& req) override {
        if (op == "coord" && req.value("method", "") == "req") throw std::runtime_error("unknown coordination call req");
        return hub.call(op, req);
      }
    } old(hub);
    hub_requires("off");
    set_lock_transport_override(&old);
    forget_requirement_gate();
    CHECK(requirement_gate(*b).require == "off" && requirement_gate(*b).held.empty());
    CHECK(!throws([&] { acquire_lock(*b, addb.lineage, addb.qname); }));
    CHECK(refusal([&] { requirements(*b, {{"op", "list"}}); }).find("does not keep requirements yet") != npos);
    release_lock(*b, addb.lineage);
    set_lock_transport_override(&hub);
    forget_requirement_gate();
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// On a hub with access keys a worker key is for one piece of work: the
// requirement it claims is that one, and a replacement agent with a new key
// for it carries on with the claim and the pad.
TEST(requirements_with_worker_keys) {
  fs::path dir = temp_dir("req_keys");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    struct Clear { ~Clear() { set_lock_transport_override(nullptr); set_access_key(""); forget_requirement_gate(); } } clear;
    Access& acc = svc.access();
    auto a = Repo::init(dir / "a", "demo");
    a->set_agent("planner");
    set_remote(*a, "origin", "http://unused/demo");
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    commit(*a, "import");
    mark_verified(*a);
    push(*a, hub);
    acc.add_user("rich", "correct horse battery");
    auto orch = acc.issue_orchestrator("demo", "rich", 30, "ork-1");

    // Recording changes the project's requirements: it needs a key; reading does not.
    json items = json::array({req_item("make mul faster"), req_item("stop div dividing by zero")});
    items[1]["kind"] = "bug";  // would be served first
    CHECK(throws([&] { record_requirements(*a, "Make mul faster; fix div.", "rich", "chat", items); }));
    CHECK(!throws([&] { requirements(*a, {{"op", "list"}}); }));
    set_access_key(orch.text);
    record_requirements(*a, "Make mul faster; fix div.", "rich", "chat", items);

    // A key issued for a requirement needs no title: the work item is the requirement.
    std::string wkey = svc.handle("demo", "issue_key", {{"work", "REQ-1"}}, orch.text)["text"];
    CHECK(coordination(*a)->work("REQ-1")->title == "make mul faster");
    set_access_key(wkey);
    auto w1 = Repo::init(dir / "w1", "demo");
    w1->set_agent("claude-7f3a");
    set_remote(*w1, "origin", "http://unused/demo");
    pull(*w1, hub);
    apply_access_key(*w1);
    forget_requirement_gate();
    json c = claim_requirement(*w1, "");  // "the next one" is the one its key is for
    CHECK(c["requirement"]["id"] == "REQ-1" && c["requirement"]["holder"] == "REQ-1");
    CHECK(refusal([&] { claim_requirement(*w1, "REQ-2"); }).find("your key is for REQ-1 only") != std::string::npos);
    CHECK(throws([&] { requirements(*w1, {{"op", "drop"}, {"id", "REQ-2"}, {"reason", "not mine to drop"}}); }));
    requirements(*w1, {{"op", "note"}, {"text", "found: mul is called by square and cube; both have tests"}});

    // The agent is replaced; the new one has a new key for the same work.
    std::string wkey2 = svc.handle("demo", "issue_key", {{"work", "REQ-1"}}, orch.text)["text"];
    set_access_key(wkey2);
    auto w2 = Repo::init(dir / "w2", "demo");
    w2->set_agent("claude-91bc");
    set_remote(*w2, "origin", "http://unused/demo");
    pull(*w2, hub);
    apply_access_key(*w2);
    forget_requirement_gate();
    json c2 = claim_requirement(*w2, "");
    CHECK(c2["requirement"]["id"] == "REQ-1" && c2["resumed"] == true);
    CHECK(c2["pad"].dump().find("called by square and cube") != std::string::npos);
    CHECK(requirement_gate(*w2).held == "REQ-1");

    // Every agent with a key for REQ-1 acts as REQ-1, so it is the key that
    // tells who built it from who may evaluate it.
    set_requirement_tests(*w2, "", 1, {"test_mul"});
    json built = finish_requirement(*w2, "", "mul needs no change: it is as fast as its callers need", true);
    CHECK(built["requirement"]["built_by"] == "REQ-1" && built["requirement"]["next_work"] == "evaluate");
    CHECK(refusal([&] { claim_requirement(*w2, ""); }).find("did neither") != std::string::npos);  // the builder's key
    std::string wkey3 = svc.handle("demo", "issue_key", {{"work", "REQ-1"}}, orch.text)["text"];
    set_access_key(wkey3);
    forget_requirement_gate();
    json ev = claim_requirement(*w2, "");
    CHECK(ev["work"] == "evaluate" && ev["requirement"]["holder"] == "REQ-1");
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// The same through the MCP tools an agent calls.
TEST(requirements_mcp_tools) {
  fs::path dir = temp_dir("req_mcp");
  {
    auto r = Repo::init(dir / "p", "demo");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    write_file(r->hs_dir() / "config.toml", read_file(r->hs_dir() / "config.toml") +
                                                "\n[requirements]\nevaluator = \"any\"\n[tests]\npython = \"echo {tests}\"\n");
    r = Repo::open(r->root());
    r->set_agent("agent-m");
    McpServer mcp(*r);
    std::set<std::string> listed;
    for (auto& t : McpServer::tool_list()) listed.insert(t["name"].get<std::string>());
    for (const char* t : {"hs_requirements_record", "hs_requirements", "hs_requirement", "hs_requirement_claim",
                          "hs_requirement_note", "hs_requirement_update"})
      CHECK(listed.count(t));

    auto thin = tool_call(mcp, "hs_requirements_record",
                          {{"prompt", "make mul faster"}, {"requirements", json::array({{{"title", "mul"}}})}});
    CHECK(thin.error && thin.says("Write each requirement so an agent that never saw the conversation"));
    auto rec = tool_call(mcp, "hs_requirements_record",
                         {{"prompt", "Make mul faster."}, {"author", "rich"}, {"source", "chat"},
                          {"requirements", json::array({req_item("make mul faster")})}});
    CHECK(!rec.error && rec.value["requirements"][0]["id"] == "REQ-1" && rec.says("three pieces of work"));
    CHECK(tool_call(mcp, "hs_requirements", json::object()).value["requirements"][0]["next_work"] == "build");
    CHECK(tool_call(mcp, "hs_requirement", json::object()).error);  // it holds none yet

    // Build.
    auto got = tool_call(mcp, "hs_requirement_claim", {{"max_difficulty", 3}, {"work", json::array({"build", "tests"})}});
    CHECK(!got.error && got.value["work"] == "build" && got.says("stays yours for as long as you keep it open"));
    CHECK(!tool_call(mcp, "hs_requirement_note", {{"text", "mul has one caller; swapping the operands is safe"}}).error);
    auto view = tool_call(mcp, "hs_requirement", json::object());
    CHECK(!view.error && view.says("swapping the operands is safe") && view.value["requirement"]["holder"] == "agent-m");
    CHECK(tool_call(mcp, "hs_status", json::object()).value["work"]["id"] == "REQ-1");
    CHECK(!tool_call(mcp, "hs_requirement_update", {{"action", "keep"}}).error);
    CHECK(tool_call(mcp, "hs_requirement_update", {{"action", "check"}, {"check", 1}}).says("judged by its evaluator"));
    CHECK(tool_call(mcp, "hs_requirement_update", {{"action", "run"}}).error);  // the evaluator's
    auto built = tool_call(mcp, "hs_requirement_update",
                           {{"action", "done"}, {"no_change", true},
                            {"summary", "mul is one multiplication already: nothing faster to do"}});
    CHECK(!built.error && built.value["done"] == "build" && built.value["requirement"]["next_work"] == "tests");
    // Tests.
    CHECK(tool_call(mcp, "hs_requirement_claim", {{"work", json::array({"evaluate"})}}).value["none"] == true);
    CHECK(tool_call(mcp, "hs_requirement_claim", json::object()).value["work"] == "tests");
    CHECK(tool_call(mcp, "hs_requirement_update", {{"action", "done"}}).says("while a check has none"));
    auto named = tool_call(mcp, "hs_requirement_update",
                           {{"action", "tests"}, {"check", 1}, {"tests", json::array({"test_mul"})}});
    CHECK(!named.error && named.value["requirement"]["checks"][0]["tests"][0] == "tests/test_ops.py:test_mul");
    CHECK(tool_call(mcp, "hs_requirement_update", {{"action", "done"}}).value["requirement"]["next_work"] == "evaluate");
    // Evaluate.
    auto ev = tool_call(mcp, "hs_requirement_claim", {{"work", json::array({"evaluate"})}});
    CHECK(!ev.error && ev.value["work"] == "evaluate" && ev.says("EVALUATE"));
    CHECK(tool_call(mcp, "hs_requirement_update", {{"action", "check"}, {"check", 1}}).says("not run by you"));
    auto ran = tool_call(mcp, "hs_requirement_update", {{"action", "run"}});
    CHECK(!ran.error && ran.value["results"][0]["status"] == "passed");
    CHECK(tool_call(mcp, "hs_requirement_update", {{"action", "reject"}, {"to", "build"}}).error);  // without findings
    CHECK(!tool_call(mcp, "hs_requirement_update", {{"action", "check"}, {"check", 1}}).error);
    auto fin = tool_call(mcp, "hs_requirement_update", {{"action", "done"}, {"summary", "test_mul passes and shows it"}});
    CHECK(!fin.error && fin.value["requirement"]["status"] == "implemented" && fin.value["requirement"]["evaluated_by"] == "agent-m");
    auto none = tool_call(mcp, "hs_requirement_claim", json::object());
    CHECK(!none.error && none.value["none"] == true);
    auto all = tool_call(mcp, "hs_requirements", {{"all", true}});
    CHECK(all.value["requirements"][0]["status"] == "implemented" && all.value["requirements"][0]["implemented_by"] == "agent-m");
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}


#include "ops/program.h"

// [tests.path."<folder>"], [build] and [run] are read from the settings.
TEST(config_build_run_and_test_paths) {
  Config c = Repo::parse_config(
      "[tests]\ncpp = \"./all {tests}\"\n"
      "[tests.path.\"tools/sim/\"]\ncpp_build = \"make sim\"\ncpp = \"./sim {tests}\"  # its own\ncpp_join = \":\"\n"
      "[tests.path.\"tools\"]\ncpp = \"./tools {tests}\"\n"
      "[build]\ncommand = \"make all\"\n"
      "[run]\napp = \"../out/app --fast\"\ntool = \"../out/tool\"\n"
      "[history]\nkeep = 7\n");
  CHECK(c.test_command_cpp == "./all {tests}");
  CHECK(c.cpp_suites.size() == 2);
  if (c.cpp_suites.size() == 2) {
    CHECK(c.cpp_suites[0].path == "tools/sim" && c.cpp_suites[0].build == "make sim");
    CHECK(c.cpp_suites[0].command == "./sim {tests}" && c.cpp_suites[0].join == ":");
    CHECK(c.cpp_suites[1].path == "tools" && c.cpp_suites[1].command == "./tools {tests}" && c.cpp_suites[1].build.empty());
  }
  CHECK(c.build_command == "make all");
  CHECK(c.run_commands.size() == 2 && c.run_commands["app"] == "../out/app --fast" && c.run_commands["tool"] == "../out/tool");
  CHECK(c.history_keep == 7);  // a section after them is still read
  Config none = Repo::parse_config("[tests]\ncpp = \"x\"\n");
  CHECK(none.cpp_suites.empty() && none.build_command.empty() && none.run_commands.empty());
}

// A folder with a [tests.path] of its own builds and runs its C/C++ tests with
// its own commands. A failed build fails only that folder's tests. A folder
// with none uses [tests], which is not set here, so its tests are not run.
TEST(verify_cpp_tests_per_folder) {
  if (run_command(fs::current_path(), "g++ --version").code != 0) {
    std::cerr << "  (skipped: g++ not available)\n";
    return;
  }
  fs::path dir = temp_dir("verifycppfolders");
#ifdef _WIN32
  std::string run = ".\\one_tests.exe {tests}";  // cmd may not search the current folder
#else
  std::string run = "./one_tests.exe {tests}";
#endif
  {
    auto repo = Repo::init(dir, "t");
    for (const char* folder : {"one", "two", "three"}) import_path(*repo, fs::path(HS_FIXTURES) / "cpp_tests", folder);
    autolink_tests(*repo);
    commit(*repo, "import");
  }
  std::string cfg = read_file(dir / ".hs" / "config.toml");
  write_file(dir / ".hs" / "config.toml",
             cfg + "\n[tests.path.\"one\"]\ncpp_build = \"g++ -std=c++17 -o one_tests.exe one/tests/test_math.cpp\"\ncpp = \"" +
                 run + "\"\n[tests.path.\"two\"]\ncpp_build = \"g++ -std=c++17 -o two_tests.exe two/tests/no_such_file.cpp\"\ncpp = \"" +
                 run + "\"\n");
  auto repo = Repo::open(dir);
  auto r = verify(*repo, true);
  std::map<std::string, nlohmann::json> ran;
  for (auto& t : r["tests_run"]) ran[t["test"].get<std::string>()] = t;
  if (ran.size() != 6) std::cerr << r.dump(2) << "\n";
  CHECK(r["status"] == "failed");
  CHECK(ran.size() == 6);  // three of one, three of two, none of three
  for (auto& [name, t] : ran) {
    if (name.rfind("one/", 0) == 0) {
      CHECK(t["status"] == "passed");
    } else {
      CHECK(name.rfind("two/", 0) == 0 && t["status"] == "failed");
      CHECK(t.value("output", "").find("C++ build failed ([tests.path.\"two\"] cpp_build)") != std::string::npos);
    }
  }
  int build_failures = 0;
  bool other_build_failed = false;
  for (auto& f : r["failures"]) {
    if (f["name"] == "[tests.path.\"two\"] cpp_build") ++build_failures;
    if (f["name"] == "[tests] cpp_build" || f["name"] == "[tests.path.\"one\"] cpp_build") other_build_failed = true;
  }
  CHECK(build_failures == 1 && !other_build_failed);
  bool warned = false;
  for (auto& w : r["warnings"])
    warned = warned || (w["name"] == "three/tests/test_math.cpp" &&
                        w["problem"].get<std::string>().find("no test command") != std::string::npos);
  CHECK(warned);
  repo.reset();  // Windows does not remove a folder whose store is still open
  fs::remove_all(dir);
}

// hs build writes the project into .hs/build/tree and runs the [build] command
// there; hs run starts a [run] program in that tree with its arguments. The
// same over MCP (hs_build, hs_run).
TEST(build_and_run_programs) {
  if (run_command(fs::current_path(), "g++ --version").code != 0) {
    std::cerr << "  (skipped: g++ not available)\n";
    return;
  }
  fs::path dir = temp_dir("buildrun"), src = temp_dir("buildrunsrc");
  write_file(src / "app.cpp", "#include <cstdio>\n\nint main(int argc, char** argv) {\n"
                              "  for (int i = 1; i < argc; ++i) std::printf(\"arg[%s]\\n\", argv[i]);\n"
                              "  return argc - 1;\n}\n");
#ifdef _WIN32
  std::string app = "..\\app.exe";
#else
  std::string app = "../app.exe";
#endif
  {
    auto repo = Repo::init(dir, "t");
    import_path(*repo, src);
    commit(*repo, "import");
    bool refused = false;
    try {
      build_project(*repo);
    } catch (std::exception&) {
      refused = true;
    }
    CHECK(refused);  // no [build] command yet
  }
  std::string cfg = read_file(dir / ".hs" / "config.toml");
  auto configure = [&](const std::string& build) {
    write_file(dir / ".hs" / "config.toml",
               cfg + "\n[build]\ncommand = \"" + build + "\"\n[run]\napp = \"" + app + "\"\n");
    return Repo::open(dir);
  };
  {
    auto repo = configure("g++ -std=c++17 -o ../app.exe app.cpp");
    bool refused = false;
    try {
      run_named(*repo, "app", {});
    } catch (std::exception&) {
      refused = true;
    }
    CHECK(refused);  // nothing is built yet
    auto built = build_project(*repo);
    if (built["status"] != "passed") std::cerr << built.dump(2) << "\n";
    CHECK(built["status"] == "passed" && built["exit_code"] == 0 && built["written"] == 1);
    CHECK(fs::exists(build_tree(*repo) / "app.cpp") && fs::exists(dir / ".hs" / "build" / "app.exe"));
    CHECK(build_project(*repo)["written"] == 0);  // nothing changed, so no file is written again
    std::string seen;
    auto ran = run_named(*repo, "app", {"two words", "x"}, [&](std::string_view s) { seen += s; });
    CHECK(ran["status"] == "failed" && ran["exit_code"] == 2);  // the program returns how many arguments it got
    CHECK(seen == "arg[two words]\narg[x]\n" && ran["output"] == seen);
    CHECK(run_named(*repo, "app", {})["status"] == "passed");
    refused = false;
    try {
      run_named(*repo, "nothere", {});
    } catch (std::exception& e) {
      refused = std::string(e.what()).find("it has: app") != std::string::npos;
    }
    CHECK(refused);  // the refusal names the programs there are
    CHECK(run_programs(*repo).size() == 1 && run_programs(*repo)["app"] == app);

    McpServer mcp(*repo);
    auto listed = tool_call(mcp, "hs_run", nlohmann::json::object());
    CHECK(!listed.error && listed.value["programs"]["app"] == app);
    auto rebuilt = tool_call(mcp, "hs_build", nlohmann::json::object());
    CHECK(!rebuilt.error && rebuilt.value["status"] == "passed");
    auto over_mcp = tool_call(mcp, "hs_run", {{"name", "app"}, {"args", {"one"}}});
    CHECK(!over_mcp.error && over_mcp.value["exit_code"] == 1 && over_mcp.value["output"] == "arg[one]\n");
    auto unknown = tool_call(mcp, "hs_run", {{"name", "nothere"}});
    CHECK(unknown.error && unknown.says("no program 'nothere'"));
    std::string tools = mcp.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}})["result"].dump();
    CHECK(tools.find("\"hs_build\"") != std::string::npos && tools.find("\"hs_run\"") != std::string::npos);
  }
  {
    auto repo = configure("g++ -std=c++17 -o ../app.exe no_such_file.cpp");
    auto failed = build_project(*repo);
    CHECK(failed["status"] == "failed" && failed["exit_code"] != 0);
    CHECK(failed["output"].get<std::string>().find("no_such_file") != std::string::npos);
  }
  fs::remove_all(dir);
  fs::remove_all(src);
}


#include "ops/known.h"

// ---- known failures: tests a project knows cannot pass where it is worked on
namespace {

// A [tests] python command that fails every run naming a test with this word in its name.
std::string fails_tests_named(const std::string& word) {
#ifdef _WIN32
  return "echo {tests} | findstr /v " + word + " >nul";
#else
  return "echo {tests} | grep -v " + word + " > /dev/null";
#endif
}

}  // namespace

// A project brought in with its tests cannot be pushed until it passes
// verification, and some of its tests cannot pass on this machine. They are
// recorded with the reason; verification runs them and does not count them.
TEST(known_failures_do_not_fail_verification) {
  fs::path dir = temp_dir("known");
  {
    auto r = Repo::init(dir / "p", "demo");
    r->set_agent("agent-a");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    const std::string config = read_file(r->hs_dir() / "config.toml");
    auto tests_run_as = [&](const std::string& command) {
      write_file(r->hs_dir() / "config.toml", config + "\n[tests]\npython = \"" + command + "\"\n");
      r = Repo::open(r->root());
      r->set_agent("agent-a");
    };
    const auto npos = std::string::npos;
    const std::string mul = "tests/test_ops.py:test_mul", here = host_platform(), elsewhere = here == "windows" ? "macos" : "windows";
    const std::string why = "needs the multiply accelerator card, which only the lab machine has";
    auto stored_rules = [&] { return r->store().must_get(r->work_ns().files.at(kKnownFailuresFile).hash).body; };

    // Nothing is known: the one failing test fails the verification.
    tests_run_as(fails_tests_named("test_mul"));
    json v = verify(*r);
    CHECK(v["status"] == "failed" && v["tests_run"].size() == 4 && v["failures"].size() == 1 && v["failures"][0]["name"] == mul);
    CHECK(known_list(*r)["rules"].empty() && known_list(*r)["platform"] == here);

    // A known failure is a test, named, with a reason someone can check.
    CHECK(refusal([&] { known_add(*r, {mul}, "flaky"); }).find("say why the test cannot pass") != npos);
    CHECK(refusal([&] { known_add(*r, {"calc/ops.py:mul"}, why); }).find("not a test definition") != npos);
    CHECK(refusal([&] { known_add(*r, {"tests/nothing_*.py:*"}, why); }).find("matches no test") != npos);
    CHECK(refusal([&] { known_add(*r, {mul}, why, "amiga"); }).find("no platform") != npos);
    CHECK(refusal([&] { known_add_failing(*r, why, elsewhere); }).find("must include it") != npos);
    CHECK(known_list(*r)["rules"].empty() && !r->work_ns().files.count(kKnownFailuresFile));

    // Every test that failed in the run just made, recorded; the run counts for the state with the rule.
    json added = known_add_failing(*r, why, here);
    CHECK(added["tests"] == 1 && added["added"].size() == 1 && added["added"][0]["test"] == mul && added["added"][0]["on"] == here);
    CHECK(added["verification"] == "passed" && added["known_failures"] == 1 && added["next"].get<std::string>().find("Commit") != npos);
    CHECK(verification_status(*r, r->work_ns_hash()) == "passed");
    json rules = known_list(*r)["rules"];
    CHECK(rules.size() == 1 && rules[0]["tests"] == 1 && rules[0]["applies_here"] == true && rules[0]["by"] == "agent-a");
    CHECK(rules[0]["reason"] == why && stored_rules().find(mul) != npos && stored_rules()[0] == '#');
    CHECK(refusal([&] { known_add_failing(*r, why); }).find("not a known failure already") != npos);
    // It is a stored file: committed with the rest, and the commit is verified.
    auto c = commit(*r, "test_mul cannot pass here");
    CHECK(!c.commit.empty() && r->head_ns_hash() == r->work_ns_hash() && verification_status(*r, r->head_ns_hash()) == "passed");

    // A run from scratch: the test still runs, fails, and is not counted.
    v = verify(*r);
    CHECK(v["status"] == "passed" && v["tests_run"].size() == 4 && v["failures"].empty());
    CHECK(v["known_failures"].size() == 1 && v["known_failures"][0]["name"] == mul && v["known_failures"][0]["reason"] == why);
    CHECK(v["warnings"].dump().find("known failures here") != npos && !v.contains("known_now_passing"));
    // Every other failing test fails it as before.
    tests_run_as(fails_tests_named("test_"));
    v = verify(*r);
    CHECK(v["status"] == "failed" && v["failures"].size() == 3 && v["known_failures"].size() == 1);
    CHECK(v["failures"].dump().find(mul) == npos);

    // The same through the tools an agent calls.
    {
      McpServer mcp(*r);
      std::string tools = McpServer::tool_list().dump();
      CHECK(tools.find("\"hs_tests_known\"") != npos);
      auto listed = tool_call(mcp, "hs_tests_known", json::object());
      CHECK(!listed.error && listed.value["rules"].size() == 1 && listed.value["platform"] == here);
      auto failed = tool_call(mcp, "hs_verify", json::object());
      CHECK(!failed.error && failed.value["status"] == "failed" && failed.value["next"].get<std::string>().find("hs_tests_known") != npos);
      CHECK(tool_call(mcp, "hs_tests_known", {{"action", "add"}, {"tests", json::array({"test_add"})}}).error);  // no reason
      auto one = tool_call(mcp, "hs_tests_known", {{"action", "add"}, {"tests", json::array({"test_add"})}, {"reason", why}});
      CHECK(!one.error && one.value["added"][0]["test"] == "tests/test_ops.py:test_add" && one.value["verification"] == "failed");
      CHECK(one.value["failures"].size() == 2);
      auto off = tool_call(mcp, "hs_tests_known", {{"action", "remove"}, {"tests", json::array({"test_add"})}});
      CHECK(!off.error && off.value["removed"].size() == 1 && tool_call(mcp, "hs_tests_known", json::object()).value["rules"].size() == 1);
    }

    // A known failure that passes again is reported, and taken off.
    tests_run_as("echo {tests}");
    v = verify(*r);
    CHECK(v["status"] == "passed" && v["known_now_passing"].size() == 1 && v["known_now_passing"][0] == mul);
    CHECK(!v.contains("known_failures") && v["warnings"].dump().find("pass here now") != npos);
    json off = known_remove_passing(*r);
    CHECK(off["removed"].size() == 1 && off["narrowed"].empty() && off["verification"] == "passed");
    CHECK(known_list(*r)["rules"].empty());
    CHECK(refusal([&] { known_remove_passing(*r); }).find("nothing to take off") != npos);

    // Known everywhere, then seen to pass here: it stays known for the other platforms only.
    tests_run_as(fails_tests_named("test_mul"));
    CHECK(verify(*r)["status"] == "failed");
    json by_name = known_add(*r, {"test_mul"}, why);
    CHECK(by_name["added"][0]["test"] == mul && by_name["added"][0]["on"] == "" && by_name["verification"] == "passed");
    tests_run_as("echo {tests}");
    CHECK(verify(*r)["known_now_passing"].size() == 1);
    json narrowed = known_remove_passing(*r);
    CHECK(narrowed["narrowed"].size() == 1 && narrowed["removed"].empty());
    rules = known_list(*r)["rules"];
    CHECK(rules.size() == 1 && rules[0]["applies_here"] == false && rules[0]["on"].get<std::string>().find(here) == npos);
    CHECK(rules[0]["on"].get<std::string>().find(',') != npos);
    tests_run_as(fails_tests_named("test_mul"));
    v = verify(*r);  // a rule for another platform excuses nothing here
    CHECK(v["status"] == "failed" && v["failures"].size() == 1 && !v.contains("known_failures"));

    // A file all of whose tests fail gets one rule.
    tests_run_as("exit 1");
    CHECK(verify(*r)["failures"].size() == 4);
    CHECK(refusal([&] { known_add_failing(*r, why, "", {"calc/**"}); }).find("matches what you named (4 failed elsewhere)") != npos);
    json some = known_add_failing(*r, why, "", {"tests/test_ops.py:test_add*"});  // only these of the failing ones
    CHECK(some["tests"] == 2 && some["added"].size() == 2 && some["verification"] == "failed" && some["failures"].size() == 2);
    known_remove(*r, {"test_add", "test_add_negative"});
    json all = known_add_failing(*r, why);
    CHECK(all["tests"] == 4 && all["added"].size() == 1 && all["added"][0]["test"] == "tests/test_ops.py:*");
    CHECK(all["verification"] == "passed" && all["known_failures"] == 4);
    v = verify(*r);
    CHECK(v["status"] == "passed" && v["known_failures"].size() == 4 && v["tests_run"].size() == 4);
    json gone = known_remove(*r, {"tests/test_ops.py:*"});
    CHECK(gone["removed"].size() == 1 && gone["verification"] == "failed" && gone["failures"].size() == 4);
    CHECK(throws([&] { known_remove(*r, {"tests/test_ops.py:*"}); }));

    // A list that cannot be read excuses nothing.
    std::string text = stored_rules();
    LockInfo lock = acquire_lock(*r, std::string("file:") + kKnownFailuresFile, kKnownFailuresFile);
    put_blob_text(*r, kKnownFailuresFile, lock_key(lock), text, text + "tests/test_ops.py:* fails on Tuesdays\n", "written by hand");
    tests_run_as("echo {tests}");
    v = verify(*r);
    CHECK(v["status"] == "failed" && v["failures"].dump().find("is not a rule") != npos);
    CHECK(throws([&] { known_list(*r); }));
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

// Tests carry the environments they should pass in. A machine performs the
// tests that are for it, which must pass; the others it does not perform, and
// its verification names each of them and says why.
TEST(tests_pass_in_the_environments_they_are_for) {
  fs::path dir = temp_dir("testenv");
  {
    auto r = Repo::init(dir / "p", "demo");
    r->set_agent("agent-a");
    import_path(*r, fs::path(HS_FIXTURES) / "sample_project");
    commit(*r, "import");
    const std::string config = read_file(r->hs_dir() / "config.toml");
    auto set_up = [&](const std::string& command, const std::string& more = "") {
      write_file(r->hs_dir() / "config.toml", config + "\n[tests]\npython = \"" + command + "\"\n" + more);
      r = Repo::open(r->root());
      r->set_agent("agent-a");
    };
    const auto npos = std::string::npos;
    const std::string mul = "tests/test_ops.py:test_mul", here = host_platform();
    const std::string other = here == "windows" ? "macos" : "windows", third = here == "linux" ? "macos" : "linux";
    auto names_of = [](const json& list, const char* key) {
      std::set<std::string> out;
      for (auto& e : list) out.insert(e.value(key, ""));
      return out;
    };

    // No flags: this machine is its operating system, and every test must pass on it.
    set_up(fails_tests_named("test_mul"));
    json listed = env_list(*r);
    CHECK(listed["rules"].empty() && listed["machine"].size() == 1 && listed["machine"][0] == here);
    json v = verify(*r);
    CHECK(v["status"] == "failed" && v["tests_run"].size() == 4 && !v.contains("other_environments"));
    CHECK(v["environment"].size() == 1 && v["environment"][0] == here);

    // What a flag is: tests that exist, and environments by name.
    CHECK(refusal([&] { env_set(*r, {mul}, ""); }).find("say which environments") != npos);
    CHECK(refusal([&] { env_set(*r, {mul}, "win dows!"); }).find("not an environment name") != npos);
    CHECK(refusal([&] { env_set(*r, {mul}, "macos,windows,linux"); }).find("every operating system") != npos);
    CHECK(refusal([&] { env_set(*r, {"calc/ops.py:mul"}, other); }).find("not a test definition") != npos);
    CHECK(refusal([&] { env_set(*r, {"tests/none_*.py:*"}, other); }).find("matches no test") != npos);
    CHECK(!r->work_ns().files.count(kTestEnvironmentsFile));

    // A test for another system is not performed here, and the verification says so, with why.
    json set = env_set(*r, {"test_mul"}, other == "windows" ? "win" : "mac", "uses that system's accelerator");
    CHECK(set["added"][0]["test"] == mul && set["env"] == other && set["here"] == false && set["tests"] == 1);
    CHECK(set["effect"].get<std::string>().find("for " + other + "; this machine is " + here) != npos);
    CHECK(set["verification"] == "passed" && set["other_environments"] == 1);  // the run already made counts
    CHECK(verification_status(*r, r->work_ns_hash()) == "passed");
    commit(*r, "test_mul is for " + other);
    v = verify(*r);
    CHECK(v["status"] == "passed" && v["tests_run"].size() == 3 && v["failures"].empty());
    CHECK(v["other_environments"].size() == 1 && v["other_environments"][0]["name"] == mul && v["other_environments"][0]["env"] == other);
    CHECK(v["other_environments"][0]["why"] == "for " + other + "; this machine is " + here);
    CHECK(v["warnings"].dump().find("1 test(s) were not performed") != npos && v["warnings"].dump().find("1 for " + other) != npos);
    CHECK(!names_of(v["tests_run"], "test").count(mul));
    listed = env_list(*r);
    CHECK(listed["rules"].size() == 1 && listed["rules"][0]["here"] == false && listed["rules"][0]["tests"] == 1 && listed["not_run_here"] == 1);
    // A flag excuses nothing else: another test that fails still fails it.
    set_up(fails_tests_named("test_add"));
    v = verify(*r);
    CHECK(v["status"] == "failed" && v["failures"].size() == 2 && v["other_environments"].size() == 1);

    // A test that is for this machine is performed and must pass, whatever else it is for.
    set_up(fails_tests_named("test_mul"));
    json both = env_set(*r, {mul}, other + "," + here);
    CHECK(both["here"] == true && !both.contains("verification"));  // it was not run: that takes a run
    CHECK(both["next"].get<std::string>().find("Run hs verify") != npos && verification_status(*r, r->work_ns_hash()).empty());
    v = verify(*r);
    CHECK(v["status"] == "failed" && v["tests_run"].size() == 4 && v["failures"][0]["name"] == mul && !v.contains("other_environments"));
    CHECK(env_set(*r, {mul}, here)["here"] == true && verify(*r)["status"] == "failed");

    // What only some machines have, by a name: needed on top of the system.
    json needs = env_set(*r, {mul}, here + ",lab-data");
    CHECK(needs["here"] == false && needs["verification"] == "passed");
    v = verify(*r);
    CHECK(v["status"] == "passed" && v["other_environments"][0]["why"].get<std::string>().find("needs lab-data") != npos);
    set_up(fails_tests_named("test_mul"), "environments = [\"lab-data\"]\n");  // this machine declares it
    CHECK(env_list(*r)["machine"].size() == 2 && env_list(*r)["rules"][0]["here"] == true);
    v = verify(*r);
    CHECK(v["status"] == "failed" && v["tests_run"].size() == 4 && v["environment"].size() == 2);
    // The system is not a setting.
    set_up(fails_tests_named("test_mul"), "environments = [\"" + other + "\"]\n");
    CHECK(refusal([&] { env_list(*r); }).find("not a setting") != npos);
    v = verify(*r);
    CHECK(v["status"] == "failed" && v["failures"].dump().find("not a setting") != npos);
    set_up(fails_tests_named("test_mul"));

    // The most specific rule is a test's flag: its own before a glob.
    json whole = env_set(*r, {"tests/test_ops.py:*"}, other + "," + third);
    CHECK(whole["tests"] == 4 && whole["here"] == false);
    listed = env_list(*r);  // mul keeps its own rule (this system, with lab-data): 3 are the glob's
    CHECK(listed["rules"].size() == 2 && listed["not_run_here"] == 4);
    CHECK(env_set(*r, {mul}, here)["here"] == true);
    v = verify(*r);
    CHECK(v["status"] == "failed" && v["tests_run"].size() == 1 && v["tests_run"][0]["test"] == mul && v["other_environments"].size() == 3);
    // Asked for by name (the evaluator of a requirement): it is not performed either, and that is its result.
    json asked = run_tests(*r, {"test_add", "test_mul"});
    CHECK(asked["tests_run"].size() == 2);
    for (auto& t : asked["tests_run"])
      CHECK(t["status"] == (t["test"] == mul ? "failed" : "skipped") &&
            (t["test"] == mul || t["output"].get<std::string>().find("not performed on this machine") != npos));

    // The failing tests of a run, flagged in one go; then no flag at all again.
    env_clear(*r, {"tests/test_ops.py:*", "test_mul"});
    CHECK(env_list(*r)["rules"].empty() && throws([&] { env_clear(*r, {"test_mul"}); }));
    CHECK(verify(*r)["failures"].size() == 1);
    json failing = env_set(*r, {}, other, "", true);
    CHECK(failing["added"].size() == 1 && failing["added"][0]["test"] == mul && failing["verification"] == "passed");
    CHECK(refusal([&] { env_set(*r, {"calc/**"}, other, "", true); }).find("nothing to record") != npos);  // none fails now

    // Both kinds of rule together: one test is for elsewhere, one cannot pass here yet.
    set_up(fails_tests_named("test_"));
    v = verify(*r);
    CHECK(v["failures"].size() == 3 && v["other_environments"].size() == 1);
    json kn = known_add_failing(*r, "needs the calibration files, which are not in the store", "", {"tests/test_ops.py:test_add*"});
    CHECK(kn["tests"] == 2 && kn["verification"] == "failed" && kn["failures"].size() == 1 && kn["other_environments"] == 1);

    // The same through the tools an agent calls.
    {
      McpServer mcp(*r);
      CHECK(McpServer::tool_list().dump().find("\"hs_tests_env\"") != npos);
      auto l = tool_call(mcp, "hs_tests_env", json::object());
      CHECK(!l.error && l.value["rules"].size() == 1 && l.value["machine"][0] == here);
      CHECK(tool_call(mcp, "hs_tests_env", {{"action", "set"}, {"tests", json::array({"test_mul"})}}).error);  // no env
      auto s2 = tool_call(mcp, "hs_tests_env", {{"action", "set"}, {"tests", json::array({"TestCalculator.test_apply"})}, {"env", other}});
      CHECK(!s2.error && s2.value["here"] == false && s2.value["verification"] == "passed");
      auto vr = tool_call(mcp, "hs_verify", json::object());
      CHECK(!vr.error && vr.value["status"] == "passed" && vr.value["other_environments"].size() == 2 && vr.value["known_failures"].size() == 2);
      auto c2 = tool_call(mcp, "hs_tests_env", {{"action", "clear"}, {"tests", json::array({"TestCalculator.test_apply"})}});
      CHECK(!c2.error && c2.value["removed"].size() == 1 && !c2.value.contains("verification"));
    }

    // A list that cannot be read leaves no test out.
    std::string text = r->store().must_get(r->work_ns().files.at(kTestEnvironmentsFile).hash).body;
    LockInfo lock = acquire_lock(*r, std::string("file:") + kTestEnvironmentsFile, kTestEnvironmentsFile);
    put_blob_text(*r, kTestEnvironmentsFile, lock_key(lock), text, text + "{\"test\": \"tests/**\"}\n", "written by hand");
    v = verify(*r);
    CHECK(v["status"] == "failed" && v["failures"].dump().find("names no environment") != npos && v["tests_run"].size() == 4);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

#include "ops/owed.h"

// A push is verified on one machine. The tests it called for that are for
// another environment were not performed there: each is owed a run where it is
// for, the hub keeps the list, and a machine such a test is for runs it.
TEST(runs_left_out_by_a_push_are_owed_where_the_tests_are_for) {
  fs::path dir = temp_dir("owed");
  {
    auto backend = make_sqlite_backend(to_generic(dir / "hub"));
    HubService svc(*backend);
    svc.handle("demo", "create", {});
    InProcessHub hub(svc, "demo");
    set_lock_transport_override(&hub);
    struct ClearTransport { ~ClearTransport() { set_lock_transport_override(nullptr); forget_requirement_gate(); } } clear_transport;
    const auto npos = std::string::npos;
    const std::string mul_test = "tests/test_ops.py:test_mul", here = host_platform();

    // Two machines: a has nothing special; b has the lab.
    auto open_as = [&](std::unique_ptr<Repo>& r, const char* agent, const std::string& command, bool lab) {
      std::string config = read_file(r->hs_dir() / "config.toml");
      config = config.substr(0, config.find("\n# machine\n"));
      write_file(r->hs_dir() / "config.toml", config + "\n# machine\n[tests]\npython = \"" + command + "\"\n" +
                                                  (lab ? "environments = [\"lab\"]\n" : ""));
      r = Repo::open(r->root());
      r->set_agent(agent);
    };
    auto change_mul = [&](Repo& r, const std::string& body, const std::string& message) {
      IndexRow mul = resolve_name(r, "mul");
      acquire_lock(r, mul.lineage, mul.qname);
      Namespace ns = r.work_ns();
      auto e = replace_def(r, ns, mul.qname, "def mul(a, b):\n    return " + body + "\n", "", message);
      commit_edits(r, ns, {&e});
      return commit_work(r, message);
    };
    auto a = Repo::init(dir / "a", "demo");
    set_remote(*a, "origin", "http://unused/demo");
    open_as(a, "agent-a", "echo {tests}", false);
    import_path(*a, fs::path(HS_FIXTURES) / "sample_project");
    autolink_tests(*a);
    commit(*a, "import");
    env_set(*a, {"test_mul"}, "lab", "needs the lab's multiplier");
    commit(*a, "test_mul is for the lab");
    CHECK(pending_runs(*a)["total"] == 0 && pending_runs(*a)["available"] == true);

    // a's push could not perform it: the hub has it as owed, for the lab.
    json v = verify(*a);
    CHECK(v["status"] == "passed" && v["other_environments"].size() == 1 && !v.contains("owed_run"));
    json pushed = push(*a, hub);
    CHECK(pushed["owed"]["owed"] == 1);
    json pending = pending_runs(*a);
    CHECK(pending["total"] == 1 && pending["here"] == 0 && pending["environments"].size() == 1);
    json env = pending["environments"][0], owed = env["tests"][0];
    CHECK(env["env"] == "lab" && env["this_machine"] == false && env["count"] == 1);
    CHECK(owed["test"] == mul_test && owed["status"] == "pending" && owed["by"] == "agent-a" && owed["from"] == here);
    CHECK(owed["can_run_here"] == false && !owed.contains("run") && pending["next"].get<std::string>().find("None of them is for this machine") != npos);
    // Nothing is run on a machine it is not for, by a verification of anything.
    v = verify(*a);
    CHECK(v["tests_run"].empty() && !v.contains("owed_run"));

    // b can run it, once it has the push.
    auto b = Repo::init(dir / "b", "demo");
    set_remote(*b, "origin", "http://unused/demo");
    open_as(b, "agent-b", fails_tests_named("test_mul"), true);
    pending = pending_runs(*b);
    CHECK(pending["total"] == 1 && pending["here"] == 0 && pending["environments"][0]["tests"][0]["needs_pull"] == true);
    CHECK(pending["next"].get<std::string>().find("hs pull") != npos);
    pull(*b, hub);
    pending = pending_runs(*b);
    CHECK(pending["here"] == 1 && pending["environments"][0]["this_machine"] == true && pending["environments"][0]["tests"][0]["can_run_here"] == true);

    // b verifies with no change of its own: the owed test runs, fails, and that is not b's failure.
    inbox(*a, true);
    v = verify(*b);
    CHECK(v["status"] == "passed" && v["failures"].empty() && v["tests_run"].size() == 1);
    CHECK(v["tests_run"][0]["test"] == mul_test && v["tests_run"][0]["status"] == "failed" && v["tests_run"][0]["owed"] == true);
    CHECK(v["owed_run"].size() == 1 && v["owed_run"][0]["status"] == "failed" && v["owed_run"][0]["counted"] == false);
    CHECK(v["warnings"].dump().find("1 test run(s) owed to this environment were performed: 0 passed, 1 failed") != npos);
    // It is on record as failed there, and the agent that pushed is told.
    pending = pending_runs(*a);
    owed = pending["environments"][0]["tests"][0];
    CHECK(pending["total"] == 1 && pending["failed"] == 1 && owed["status"] == "failed" && owed["run"]["by"] == "agent-b");
    CHECK(owed["run"]["machine"].get<std::string>().find("lab") != npos);
    auto told = inbox(*a, true);
    CHECK(has_event(told, "test_failed_elsewhere"));
    std::string said = describe_event(told.back());
    CHECK(said.find(mul_test + " failed on ") != npos && said.find("run by agent-b") != npos && said.find("it is for lab") != npos);
    CHECK(inbox(*a, true).empty() || !has_event(inbox(*a, true), "test_failed_elsewhere"));
    verify(*b);  // failing again: told once
    CHECK(!has_event(inbox(*a, true), "test_failed_elsewhere"));

    // When b's own change reaches the test, it is b's test and counts.
    change_mul(*b, "a * b * 1", "mul: explicit");
    v = verify(*b);
    CHECK(v["status"] == "failed" && v["failures"].size() == 1 && v["failures"][0]["name"] == mul_test);
    CHECK(v["owed_run"][0]["counted"] == true && !v["tests_run"][0].contains("owed"));
    CHECK(throws([&] { push(*b, hub); }));
    // Passing, and pushed: the run is no longer owed.
    open_as(b, "agent-b", "echo {tests}", true);
    v = verify(*b);
    CHECK(v["status"] == "passed" && v["owed_run"][0]["status"] == "passed");
    CHECK(v["warnings"].dump().find("these results stand once it is pushed") != npos);
    CHECK(pending_runs(*b)["total"] == 1);  // b's commit is not on the hub yet: it stands when it is pushed
    json b_pushed = push(*b, hub);
    CHECK(b_pushed["owed"]["settled"] == 1 && pending_runs(*a)["total"] == 0);

    // Owed again by a's next push; b, with nothing of its own, settles it by verifying what was pushed.
    pull(*a, hub);
    change_mul(*a, "b * a", "mul: operands swapped");
    CHECK(verify(*a)["status"] == "passed");
    CHECK(push(*a, hub)["owed"]["owed"] == 1 && pending_runs(*a)["total"] == 1);
    CHECK(verify(*b)["tests_run"].empty());  // b does not have that push yet: nothing of it to run
    pull(*b, hub);
    v = verify(*b);
    CHECK(v["status"] == "passed" && v["tests_run"].size() == 1 && v["owed_run"][0]["status"] == "passed");
    pending = pending_runs(*a);
    CHECK(pending["total"] == 0 && pending["next"].get<std::string>().find("No run is owed") != npos);
    CHECK(verify(*b)["tests_run"].empty() && !verify(*b).contains("owed_run"));

    // Through the tools, and for a page.
    McpServer mcp(*a);
    CHECK(McpServer::tool_list().dump().find("\"hs_tests_pending\"") != npos);
    auto listed = tool_call(mcp, "hs_tests_pending", json::object());
    CHECK(!listed.error && listed.value["total"] == 0 && listed.value["machine"][0] == here);
    CHECK(owed_peek(backend->project("demo", false)->native_repo()->store())["owed"].empty());
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

#include "ops/edit_texts.h"

// A stored file with exactly these bytes: split when a language handles its
// path, whole when none does.
static void store_test_file(Repo& repo, const std::string& file, const std::string& bytes) {
  Namespace ns = repo.work_ns(), previous = ns;
  ns.files[file] = store_file(repo.store(), file, bytes);
  fix_lineage(repo.store(), ns, &previous);
  repo.set_work_ns(ns, "import", "fixture");
}

static std::string file_text(Repo& repo, const std::string& file) {
  return render_entry(repo.store(), repo.work_ns().files.at(file));
}

// The id of the text row of file whose text is this.
static std::string text_row(Repo& repo, const std::string& file, const std::string& text) {
  for (auto& r : work_rows_layout(repo, file))
    if (r.type == 't' && r.text == text) return r.id;
  return "";
}

TEST(edit_opens_the_texts_between_definitions) {
  fs::path dir = temp_dir("edit_texts");
  const std::string npos_text = "#include <string>\n\nnamespace app {\n\nint one() { return 1; }\n\nint two() {\n  return 2;\n}\n\n}  // namespace app\n";
  {
    auto r = Repo::init(dir, "texts");
    r->set_agent("alice");
    store_test_file(*r, "src/a.cpp", npos_text);
    store_test_file(*r, "src/m.py", "def first():\n    return 1\n\n\ndef second():\n    return 2\n");
    store_test_file(*r, "src/w.cpp", "int w() {\r\n  return 1;\r\n}\r\n\r\nint v() {\r\n  return 2;\r\n}\r\n");
    commit(*r, "initial");
    IndexRow one = resolve_name(*r, "src/a.cpp:app.one"), app = resolve_name(*r, "src/a.cpp:app");

    // The text at the top of a file: its includes. It is opened as an exact copy.
    std::vector<LockInfo> locks;
    auto files = open_for_edit(*r, {"top:src/a.cpp"}, &locks);
    CHECK(files.size() == 1 && locks.size() == 1 && read_file(files[0]) == "#include <string>\n\n");
    CHECK(locks[0].holder == "alice" && starts_with(locks[0].target, "text:") && starts_with(locks[0].name, "src/a.cpp:#text:"));
    CHECK(open_copies(*r) == files && scratch_files(*r).empty());
    write_file(files[0], "#include <string>\n#include <vector>\n\n");
    auto done = apply_scratch(*r, "vector is needed");
    CHECK(done.size() == 1 && done[0].outcome.ok && done[0].outcome.texts.size() == 1 && done[0].outcome.changed.empty());
    CHECK(file_text(*r, "src/a.cpp") == "#include <string>\n#include <vector>\n" + npos_text.substr(18));
    CHECK(open_copies(*r).empty() && !fs::exists(files[0]));
    // Nothing else of the file was written: its definitions are the ones they were.
    CHECK(resolve_name(*r, "src/a.cpp:app.one").hash == one.hash && resolve_name(*r, "src/a.cpp:app.one").lineage == one.lineage);
    CHECK(resolve_name(*r, "src/a.cpp:app").hash == app.hash);
    CHECK(work_rows_check(*r).empty());

    // A text inside a definition, by its id: the definition it is in changes with it, and keeps its lineage.
    std::string closing = text_row(*r, "src/a.cpp", "\n}  // namespace app\n");
    CHECK(!closing.empty());
    files = open_for_edit(*r, {"text:" + closing}, &locks);
    CHECK(read_file(files[0]) == "\n}  // namespace app\n" && locks.back().name == "src/a.cpp:app#text:" + closing);
    write_file(files[0], "\n}  // app\n");
    done = apply_scratch(*r, "shorter");
    CHECK(done.size() == 1 && done[0].outcome.ok);
    CHECK(ends_with(file_text(*r, "src/a.cpp"), "}\n\n}  // app\n"));
    CHECK(resolve_name(*r, "src/a.cpp:app").hash != app.hash && resolve_name(*r, "src/a.cpp:app").lineage == app.lineage);
    CHECK(resolve_name(*r, "src/a.cpp:app.one").hash == one.hash);
    CHECK(text_row(*r, "src/a.cpp", "\n}  // app\n") == closing);  // the row is the same row

    // A text holds no definitions and may not change the ones around it.
    std::string between = text_row(*r, "src/a.cpp", "\n");
    std::string before = file_text(*r, "src/a.cpp");
    files = open_for_edit(*r, {"text:" + between});
    write_file(files[0], "\nint extra() { return 3; }\n\n");
    done = apply_scratch(*r, "a function in a text");
    CHECK(done.size() == 1 && !done[0].outcome.ok && done[0].outcome.error.find("add the function extra") != std::string::npos);
    CHECK(done[0].outcome.error.find("hs new src/a.cpp:app") != std::string::npos);
    write_file(files[0], "\n/* never closed\n");
    done = apply_scratch(*r, "a comment that swallows what follows");
    CHECK(done.size() == 1 && !done[0].outcome.ok && done[0].outcome.error.find("take away the function two") != std::string::npos);
    write_file(files[0], "\n// directly above two\n");  // its language makes that comment part of two
    done = apply_scratch(*r, "a comment on the next definition");
    CHECK(done.size() == 1 && !done[0].outcome.ok && done[0].outcome.error.find("become part of the function two") != std::string::npos);
    CHECK(file_text(*r, "src/a.cpp") == before && fs::exists(files[0]));  // refused whole, and what was written is kept
    write_file(files[0], "\n// two halves\n\n");
    done = apply_scratch(*r, "a comment of its own");
    CHECK(done.size() == 1 && done[0].outcome.ok);
    CHECK(file_text(*r, "src/a.cpp").find("return 1; }\n\n// two halves\n\nint two() {") != std::string::npos);

    // A copy that was not changed is closed and nothing is stored; one the agent deleted is given up.
    files = open_for_edit(*r, {"top:src/a.cpp", "text:" + closing});
    CHECK(files.size() == 2);
    fs::remove(files[0]);
    Hash state = r->work_ns_hash();
    done = apply_scratch(*r, "nothing");
    CHECK(done.size() == 1 && done[0].outcome.ok && done[0].outcome.texts.empty() && !done[0].outcome.note.empty());
    CHECK(r->work_ns_hash() == state && open_copies(*r).empty());

    // No text there yet: top: and end: open an empty one. Line endings follow the stored file, and a text
    // ends its last line when something follows it.
    files = open_for_edit(*r, {"top:src/w.cpp", "end:src/m.py"});
    CHECK(files.size() == 2 && read_file(files[0]).empty() && read_file(files[1]).empty());
    for (auto& p : files) {
      if (ends_with(to_generic(p), ".py")) write_file(p, "\n\nif __name__ == \"__main__\":\n    print(second())\n");
      else write_file(p, "#include <x>");
    }
    done = apply_scratch(*r, "an include and module code");
    CHECK(done.size() == 2 && done[0].outcome.ok && done[1].outcome.ok);
    CHECK(starts_with(file_text(*r, "src/w.cpp"), "#include <x>\r\nint w() {\r\n"));
    CHECK(ends_with(file_text(*r, "src/m.py"), "    return 2\n\n\nif __name__ == \"__main__\":\n    print(second())\n"));
    CHECK(work_rows_check(*r).empty());
    // Now there is one: the same names open it.
    files = open_for_edit(*r, {"end:src/m.py"});
    CHECK(starts_with(read_file(files[0]), "\n\nif __name__"));
    // The last lines of a definition are a text inside it: what is written after them would stand outside it.
    auto inside = open_for_edit(*r, {"text:" + closing});
    write_file(inside[0], "\n}  // app\n// after the namespace\n");
    done = apply_scratch(*r, "past the end");
    CHECK(done.size() == 2 && !done[1].outcome.ok && done[1].outcome.error.find("reach past the end of the namespace app") != std::string::npos);
    // Three texts of one file in one update, one of them new.
    auto more = open_for_edit(*r, {"top:src/a.cpp", "text:" + closing, "end:src/a.cpp"});
    CHECK(more.size() == 3);
    for (auto& p : more) {
      std::string t = read_file(p);
      write_file(p, starts_with(t, "#include") ? "#include <map>\n" + t : t.empty() ? "// end of file\n" : "\n}  // the app\n");
    }
    done = apply_scratch(*r, "three texts");
    CHECK(done.size() == 3 && done[0].outcome.ok && done[1].outcome.ok && done[2].outcome.ok);
    CHECK(starts_with(file_text(*r, "src/a.cpp"), "#include <map>\n#include <string>\n"));
    CHECK(ends_with(file_text(*r, "src/a.cpp"), "}\n\n}  // the app\n// end of file\n"));
    CHECK(work_rows_check(*r).empty() && commit(*r, "texts").commit.size() > 0);

    // What hs edit says to a name that is a split file, and to a text that is not there.
    std::string said;
    try { open_for_edit(*r, {"src/a.cpp"}); } catch (std::exception& e) { said = e.what(); }
    CHECK(said.find("split into definitions") != std::string::npos && said.find("top:src/a.cpp") != std::string::npos);
    said.clear();
    try { open_for_edit(*r, {"text:Tnone"}); } catch (std::exception& e) { said = e.what(); }
    CHECK(said.find("hs layout") != std::string::npos);

    // What a change would do to the definitions, by itself.
    const Language& cpp = *language_for_path("x.cpp");
    std::string src = "int a() { return 1; }\n\nint b() { return 2; }\n";
    CHECK(definitions_changed_by(cpp, src, "int a() { return 1; }\n\n// note\n\nint b() { return 2; }\n", 22, 1).empty());
    CHECK(definitions_changed_by(cpp, src, "int a() { return 1; }\nint b() { return 2; }\n", 22, 1).empty());
    CHECK(definitions_changed_by(cpp, src, "int a() { return 1; }\nint c() { return 3; }\nint b() { return 2; }\n", 22, 1).find("add the function c") != std::string::npos);
  }
  fs::remove_all(dir);
}

TEST(edit_opens_stored_files_that_are_not_split) {
  fs::path dir = temp_dir("edit_files");
  {
    auto r = Repo::init(dir, "files");
    r->set_agent("alice");
    store_test_file(*r, "docs/NOTES.md", "# Title\n\nSome text.\n");
    store_test_file(*r, "data/blob.bin", std::string("\x00\x01\x02 not text", 12));
    store_test_code(*r, "calc.py", "def one():\n    return 1\n");
    commit(*r, "initial");

    std::vector<LockInfo> locks;
    auto files = open_for_edit(*r, {"docs/NOTES.md"}, &locks);
    CHECK(files.size() == 1 && read_file(files[0]) == "# Title\n\nSome text.\n" && ends_with(to_generic(files[0]), "/files/docs/NOTES.md"));
    CHECK(locks.size() == 1 && locks[0].target == "file:docs/NOTES.md" && locks[0].name == "docs/NOTES.md");
    write_file(files[0], "# Title\n\nSome text.\n\nMore.\n");
    auto done = apply_scratch(*r, "more");
    CHECK(done.size() == 1 && done[0].outcome.ok && done[0].outcome.texts == std::vector<std::string>{"docs/NOTES.md"});
    CHECK(file_text(*r, "docs/NOTES.md") == "# Title\n\nSome text.\n\nMore.\n" && open_copies(*r).empty());

    // With a definition's section in the same update.
    files = open_for_edit(*r, {"one", "docs/NOTES.md"});
    CHECK(files.size() == 2);
    for (auto& p : files) {
      std::string t = read_file(p);
      if (ends_with(to_generic(p), "NOTES.md")) write_file(p, t + "\nAnd one is two now.\n");
      else write_file(p, t.replace(t.find("return 1"), 8, "return 2"));
    }
    done = apply_scratch(*r, "one is two");
    CHECK(done.size() == 2 && done[0].outcome.ok && done[1].outcome.ok);
    CHECK(ends_with(file_text(*r, "docs/NOTES.md"), "More.\n\nAnd one is two now.\n"));
    CHECK(render_def(r->store(), resolve_name(*r, "one").hash) == "def one():\n    return 2\n");
    commit(*r, "two");

    // While alice has it open nobody else can open it. Once her lock has run out bob changes it, and her
    // copy, made from the text before his, is refused and kept.
    files = open_for_edit(*r, {"docs/NOTES.md"});
    write_file(files[0], "# Title\n\nAlice's version.\n");
    r->set_agent("bob");
    bool blocked = false;
    try { open_for_edit(*r, {"docs/NOTES.md"}); } catch (const LockedError&) { blocked = true; }
    CHECK(blocked);
    expire_lock(*r, "file:docs/NOTES.md");
    auto bobs = open_for_edit(*r, {"docs/NOTES.md"});
    CHECK(bobs[0] != files[0]);
    write_file(bobs[0], "# Title\n\nBob's version.\n");
    done = apply_scratch(*r, "bob");
    CHECK(done.size() == 1 && done[0].outcome.ok);
    commit(*r, "bob");
    r->set_agent("alice");
    done = apply_scratch(*r, "alice");
    CHECK(done.size() == 1 && !done[0].outcome.ok && done[0].outcome.error.find("not the text it was when you opened it") != std::string::npos);
    CHECK(file_text(*r, "docs/NOTES.md") == "# Title\n\nBob's version.\n" && read_file(files[0]) == "# Title\n\nAlice's version.\n");
    // Opening it again gives her the text as it is now, and what she wrote beside it.
    std::vector<std::string> notes;
    auto again = open_for_edit(*r, {"docs/NOTES.md"}, nullptr, &notes);
    fs::path mine = again[0];
    mine += ".mine";
    CHECK(again == files && read_file(again[0]) == "# Title\n\nBob's version.\n");
    CHECK(notes.size() == 1 && fs::exists(mine) && read_file(mine) == "# Title\n\nAlice's version.\n");
    write_file(again[0], "# Title\n\nBob's version, and Alice's.\n");
    // Stored only under the lock it was opened with: a key from an earlier hold is refused.
    release_lock(*r, "file:docs/NOTES.md");
    acquire_lock(*r, "file:docs/NOTES.md", "docs/NOTES.md");
    age_lock(*r, "file:docs/NOTES.md", 60);  // a hold taken at another time: another key
    done = apply_scratch(*r, "both");
    CHECK(done.size() == 1 && !done[0].outcome.ok && done[0].outcome.error.find("from an earlier lock") != std::string::npos);
    open_for_edit(*r, {"docs/NOTES.md"});  // the copy stays as she wrote it and gets the key of the lock held now
    CHECK(read_file(again[0]) == "# Title\n\nBob's version, and Alice's.\n");
    done = apply_scratch(*r, "both");
    CHECK(done.size() == 1 && done[0].outcome.ok && file_text(*r, "docs/NOTES.md") == "# Title\n\nBob's version, and Alice's.\n");
    fs::remove(mine);

    // A new file that is not code: written in an empty copy.
    fs::path fresh = open_new(*r, "docs/NEW.md", "");
    CHECK(read_file(fresh).empty() && apply_scratch(*r, "nothing yet").empty() && fs::exists(fresh));
    write_file(fresh, "# New\n");
    done = apply_scratch(*r, "a new document");
    CHECK(done.size() == 1 && done[0].outcome.ok && file_text(*r, "docs/NEW.md") == "# New\n");
    CHECK(lock_on(*r, "file:docs/NEW.md").has_value() && open_copies(*r).empty());
    std::string said;
    try { open_new(*r, "docs/NEW.md", ""); } catch (std::exception& e) { said = e.what(); }
    CHECK(said.find("stored already") != std::string::npos);

    // Not text: nothing to edit in place.
    said.clear();
    try { open_for_edit(*r, {"data/blob.bin"}); } catch (std::exception& e) { said = e.what(); }
    CHECK(said.find("is not text") != std::string::npos && !lock_on(*r, "file:data/blob.bin").has_value());
  }
  fs::remove_all(dir);
}

TEST(a_text_lock_and_the_locks_around_it) {
  fs::path dir = temp_dir("edit_text_locks");
  {
    auto r = Repo::init(dir, "locks");
    r->set_agent("alice");
    store_test_file(*r, "src/a.cpp", "#include <string>\n\nnamespace app {\n\nint one() { return 1; }\n\nint two() { return 2; }\n\n}  // namespace app\n");
    commit(*r, "initial");
    std::string opening = text_row(*r, "src/a.cpp", "namespace app {\n\n");
    IndexRow app = resolve_name(*r, "src/a.cpp:app"), one = resolve_name(*r, "src/a.cpp:app.one");
    auto taken = [&](const std::string& target, const std::string& name) {
      try {
        acquire_lock(*r, target, name);
      } catch (const LockedError&) {
        return false;
      }
      release_lock(*r, target);
      return true;
    };
    // Alice has a text inside app open.
    open_for_edit(*r, {"text:" + opening});
    CopyLock held = copy_lock(*r, "text:" + opening);
    CHECK(held.name == "src/a.cpp:app#text:" + opening && held.handle == "text:" + opening);
    CHECK(copy_lock(*r, held.name).target == held.target && names_copy_lock(*r, held.name) && !names_copy_lock(*r, "src/a.cpp:app.one"));
    r->set_agent("bob");
    bool blocked = false;
    try { open_for_edit(*r, {"text:" + opening}); } catch (const LockedError& e) { blocked = e.name == held.name; }
    CHECK(blocked);
    CHECK(!taken(app.lineage, app.qname));          // the definition the text is in: its whole text is out
    CHECK(!taken("file:src/a.cpp", "src/a.cpp"));   // the whole file
    CHECK(taken(one.lineage, one.qname));           // a definition beside it
    CopyLock top = copy_lock(*r, "top:src/a.cpp");
    CHECK(top.target != held.target && taken(top.target, top.name));  // another text of the file
    // And the other way round: bob holds app, so alice cannot open a text inside it; a text outside it she can.
    r->set_agent("alice");
    release_lock(*r, held.target);
    r->set_agent("bob");
    acquire_lock(*r, app.lineage, app.qname);
    r->set_agent("alice");
    blocked = false;
    try { open_for_edit(*r, {"text:" + opening}); } catch (const LockedError&) { blocked = true; }
    CHECK(blocked);
    CHECK(open_for_edit(*r, {"top:src/a.cpp"}).size() == 1);
  }
  fs::remove_all(dir);
}

TEST(new_code_is_indented_like_the_definition_it_follows) {
  fs::path dir = temp_dir("edit_new_indent");
  {
    auto r = Repo::init(dir, "indent");
    r->set_agent("alice");
    // The first member of the namespace is indented, the others are not.
    store_test_file(*r, "src/n.cpp", "namespace n {\n\n    int odd() { return 0; }\n\nint plain() { return 1; }\n\n}  // namespace n\n");
    Namespace ns = r->work_ns();
    auto added = add_def(*r, ns, "src/n.cpp", "n", "plain", "int after_plain() { return 2; }\n", "next to plain");
    CHECK(added.ok);
    commit_edits(*r, ns, {&added});
    ns = r->work_ns();
    auto second = add_def(*r, ns, "src/n.cpp", "n", "odd", "int after_odd() { return 3; }\n", "next to odd");
    CHECK(second.ok);
    commit_edits(*r, ns, {&second});
    std::string text = file_text(*r, "src/n.cpp");
    CHECK(text.find("\nint after_plain() { return 2; }\n") != std::string::npos);
    CHECK(text.find("\n    int after_odd() { return 3; }\n") != std::string::npos);
  }
  fs::remove_all(dir);
}
