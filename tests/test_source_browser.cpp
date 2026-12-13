#include "web/source_browser.h"
#include "web/ui.h"
#include "ops/repo.h"
#include "ops/history.h"
#include "ops/tests.h"
#include "ops/diff.h"
#include "core/read_budget.h"
#include "core/model.h"
#include <httplib.h>
#include <iostream>
#include <thread>
#include <future>
#include <atomic>

using namespace hs;
static int failed = 0;
#define CHECK(expr) do { if (!(expr)) { ++failed; std::cerr << "Failed: " #expr "\n"; } } while (0)

static std::unique_ptr<Repo> fixture(const fs::path& path) {
  auto repo = Repo::init(path, "demo"); auto& s = repo->store(); Namespace ns;
  Frag fragment{"greeting-body", "return greeting", "        return \"<script>alert('x')</script> café 🚀\"\r\n"};
  Def method; method.lang = "python"; method.kind = "method"; method.name = "greet";
  method.parts = {{Part::Text, "    def greet(self, name):\r\n", {}}, {Part::Frag, "", put_frag(s, fragment)}};
  Def parent; parent.lang = "python"; parent.kind = "class"; parent.name = "Greeter";
  parent.parts = {{Part::Text, "class Greeter:\r\n", {}}, {Part::Def, "", put_def(s, method)}};
  Def sibling; sibling.lang = "python"; sibling.kind = "function"; sibling.name = "goodbye";
  sibling.parts = {{Part::Text, "def goodbye():\r\n    return 'Goodbye'", {}}};
  FileTrail trail; trail.lang = "python";
  trail.parts = {{Part::Text, "# A small greeting service\r\n\r\n", {}}, {Part::Def, "", put_def(s, parent)},
    {Part::Text, "\r\n", {}}, {Part::Def, "", put_def(s, sibling)}};
  ns.files["src/greeter.py"] = {"file", put_file(s, trail)};
  for (auto name : {"Greeter", "Greeter.greet", "goodbye"}) ns.lineage[std::string("src/greeter.py:") + name] = new_uuid();
  ns.files["docs/notes & tips.txt"] = {"blob", s.put("blob", "<img src=x onerror=alert('x')>\nUse the greeting service.\n")};
  ns.files["assets/icon.bin"] = {"blob", s.put("blob", std::string("\0\1\2", 3))};
  ns.files["empty.txt"] = {"blob", s.put("blob", "")};
  ns.files["large.txt"] = {"blob", s.put("blob", std::string(1024 * 1024 + 1, 'x'))};
  repo->set_work_ns(ns, "import", "source browser fixture");
  return repo;
}
// Not named test*: hs verify takes such a function in a test file for a test
// case of the main test binary, and this one runs only in its own program.
static void run_checks(Repo& repo) {
  link_tests(repo, "src/greeter.py:Greeter.greet", {"src/greeter.py:goodbye"});
  auto suite = suite_hash(repo, repo.work_ns(), "src/greeter.py:Greeter.greet");
  record_test_results(repo.store(), {{"tests_run", nlohmann::json::array({{
    {"test", "src/greeter.py:goodbye"}, {"status", "passed"}, {"suites", {suite}}
  }})}});
  auto historical = repo.work_ns();
  auto indexed = test_summaries(repo, historical);
  auto changed = historical;
  changed.files["later.txt"] = {"blob", repo.store().put("blob", "new snapshot")};
  auto snapshot = Repo::open_readonly(repo.root());
  auto pinned = snapshot->work_ns_hash();
  repo.set_work_ns(changed, "import", "check historical test summaries");
  CHECK(snapshot->work_ns_hash() == pinned);
  CHECK(Repo::open_readonly(repo.root())->work_ns_hash() == repo.work_ns_hash());
  bool write_refused = false;
  try { snapshot->store().set_ref("should-not-write", "value"); } catch (const std::exception&) { write_refused = true; }
  CHECK(write_refused && !repo.store().ref("should-not-write"));
  snapshot.reset();
  auto from_objects = test_summaries(repo, historical);
  CHECK(indexed.size() == from_objects.size());
  for (auto& [name, summary] : indexed) {
    CHECK(from_objects.count(name) && summary.to_json() == from_objects.at(name).to_json());
    CHECK(from_objects.count(name) && summary.needs_tests == from_objects.at(name).needs_tests);
  }
  std::set<std::string> one{"src/greeter.py:Greeter.greet"};
  auto selected = test_summaries(repo, historical, &one);
  CHECK(selected.size() == 1 && selected.begin()->second.passed == 1);
  // An unchanged tree must never be read, even for a lineage-only change
  // in another file. An unavailable object stands in for an expensive tree.
  auto left = historical, right = historical;
  left.files["unchanged.py"] = right.files["unchanged.py"] = {"file", "unavailable-object"};
  CHECK(diff_namespaces(repo.store(), left, right).empty());
  right.lineage["src/greeter.py:goodbye"] = new_uuid();
  auto lineage_diff = diff_namespaces(repo.store(), left, right);
  CHECK(lineage_diff.defs.size() == 2);
  repo.set_work_ns(historical, "import", "restore fixture");
  auto before = repo.work_ns_hash();
  auto root = source_browser_page(repo, "demo", "");
  CHECK(root.find("Project files") != std::string::npos);
  CHECK(root.find("?path=src") != std::string::npos);
  CHECK(root.find("?path=docs/notes%20%26%20tips.txt") != std::string::npos);
  auto source = source_browser_page(repo, "demo", "src/greeter.py");
  CHECK(source.find("class Greeter:") != std::string::npos);
  CHECK(source.find("def greet(self, name):") != std::string::npos);
  CHECK(source.find("return &quot;&lt;script&gt;") != std::string::npos);
  CHECK(source.find("<script>alert") == std::string::npos);
  CHECK(source.find("café 🚀") != std::string::npos);
  CHECK(source.find("4 foldable regions") != std::string::npos);
  CHECK(source.find("fragment</span>") != std::string::npos);
  CHECK(source.find("id=\"region-3\"") != std::string::npos);
  CHECK(source.find("Collapse all") != std::string::npos);
  CHECK(source.find("L3–5") != std::string::npos);
  auto text = source_browser_page(repo, "demo", "docs/notes & tips.txt");
  CHECK(text.find("&lt;img src=x onerror=") != std::string::npos);
  CHECK(text.find("<img src=x") == std::string::npos);
  CHECK(source_browser_page(repo, "demo", "empty.txt").find("This file is empty") != std::string::npos);
  CHECK(source_browser_page(repo, "demo", "assets/icon.bin").find("Binary files") != std::string::npos);
  CHECK(source_browser_page(repo, "demo", "large.txt").find("1 MiB preview limit") != std::string::npos);
  for (auto path : {"../secret", ".hs/store.db", "C:/Windows", "/etc/passwd", "src//greeter.py", "missing.py"}) {
    bool rejected = false;
    try { source_browser_page(repo, "demo", path); } catch (const std::exception&) { rejected = true; }
    CHECK(rejected);
  }
  CHECK(before == repo.work_ns_hash());

  auto demo_commit = commit(repo, "DEMO_ONLY_COMMIT");
  auto other = Repo::init(repo.root() / "other-project", "other");
  Namespace other_ns;
  other_ns.files["other-only.txt"] = {"blob", other->store().put("blob", "OTHER_ONLY_SOURCE")};
  other->set_work_ns(other_ns, "import", "another project");
  auto other_commit = commit(*other, "OTHER_ONLY_COMMIT");
  std::vector<std::string> projects{"demo"};
  httplib::Server server; UiSite site;
  std::mutex mutex;
  site.mu = &mutex;
  site.read_budget_ms = 1000;
  std::atomic<bool> slow_started = false;
  site.projects = [&] { return projects; };
  site.open = [&](const std::string& project) {
    return project == "demo" ? &repo : project == "other" ? other.get() : nullptr;
  };
  site.read_open = [&](const std::string& project) -> std::unique_ptr<Repo> {
    if (project == "slow") {
      auto reader = Repo::open_readonly(repo.root());
      slow_started = true;
      for (;;) reader->work_ns_hash();
    }
    if (project == "demo") return Repo::open_readonly(repo.root());
    if (project == "other") return Repo::open_readonly(other->root());
    return nullptr;
  };
  mount_ui(server, site);
  int port = server.bind_to_any_port("127.0.0.1");
  CHECK(port > 0);
  std::thread worker([&] { server.listen_after_bind(); });
  server.wait_until_ready();
  httplib::Client client("127.0.0.1", port);
  client.set_read_timeout(5, 0);
  mutex.lock();
  auto busy = client.Get("/ui");
  mutex.unlock();
  CHECK(busy && busy->status == 200);
  auto pending = std::async(std::launch::async, [&] {
    httplib::Client reader("127.0.0.1", port);
    reader.set_read_timeout(5, 0);
    return reader.Get("/ui/p/slow/tests");
  });
  auto wait_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!slow_started && std::chrono::steady_clock::now() < wait_until) std::this_thread::yield();
  CHECK(slow_started);
  auto quick_start = std::chrono::steady_clock::now();
  auto concurrent = client.Get("/ui/p/other");
  CHECK(concurrent && concurrent->status == 200);
  CHECK(std::chrono::steady_clock::now() - quick_start < std::chrono::milliseconds(500));
  bool writer_available = mutex.try_lock();
  CHECK(writer_available); if (writer_available) mutex.unlock();
  auto slow = pending.get();
  CHECK(slow && slow->status == 503 && slow->body.find("View too large") != std::string::npos);
  // The deadline and mutex must both be released after an aborted page.
  auto single = client.Get("/ui");
  CHECK(single && single->status == 200 && single->body.find("<h1>Projects</h1>") != std::string::npos);
  CHECK(single && single->body.find("Project navigation") == std::string::npos);
  projects.push_back("other");
  auto all = client.Get("/ui");
  CHECK(all && all->body.find("href=\"/ui/p/demo\"") != std::string::npos && all->body.find("href=\"/ui/p/other\"") != std::string::npos);
  auto overview = client.Get("/ui/p/demo");
  CHECK(overview && overview->body.find("Project overview") != std::string::npos);
  CHECK(overview && overview->body.find("Browse source") != std::string::npos);
  CHECK(overview && overview->body.find("OTHER_ONLY_COMMIT") == std::string::npos);
  CHECK(overview && overview->body.find("source-layout") == std::string::npos);
  auto commits = client.Get("/ui/p/demo/commits");
  CHECK(commits && commits->status == 200 && commits->body.find("DEMO_ONLY_COMMIT") != std::string::npos);
  CHECK(commits && commits->body.find("OTHER_ONLY_COMMIT") == std::string::npos);
  CHECK(commits && commits->body.find("href=\"/ui/p/demo/commits\" aria-current=\"page\"") != std::string::npos);
  auto detail = client.Get("/ui/p/demo/commit/" + demo_commit.commit);
  CHECK(detail && detail->status == 200 && detail->body.find("/definition?name=") != std::string::npos);
  CHECK(detail && detail->body.find("not a count of added or removed lines") != std::string::npos);
  auto definition_url = "/ui/p/demo/commit/" + demo_commit.commit + "/definition?name=src/greeter.py:Greeter.greet";
  auto definition = client.Get(definition_url);
  CHECK(definition && definition->status == 200 && definition->body.find("def greet") != std::string::npos);
  auto current_definition = client.Get("/ui/p/demo/def?name=src/greeter.py:Greeter.greet");
  CHECK(current_definition && current_definition->status == 200);
  mutex.lock();
  auto busy_write = client.Post("/ui/p/demo/commit/" + demo_commit.commit + "/review",
    "reviewer=Fixture&verdict=comment&summary=Concurrency+test", "application/x-www-form-urlencoded");
  mutex.unlock();
  CHECK(busy_write && busy_write->status == 503);
  auto review = client.Post("/ui/p/demo/commit/" + demo_commit.commit + "/review",
    "reviewer=Fixture&verdict=comment&summary=Concurrency+test", "application/x-www-form-urlencoded");
  CHECK(review && review->status == 303);
  auto other_commits = client.Get("/ui/p/other/commits");
  CHECK(other_commits && other_commits->body.find("OTHER_ONLY_COMMIT") != std::string::npos && other_commits->body.find("DEMO_ONLY_COMMIT") == std::string::npos);
  auto foreign = client.Get("/ui/p/demo/commit/" + other_commit.commit);
  CHECK(foreign && foreign->status == 400);
  auto response = client.Get("/ui/p/demo/source?path=src/greeter.py");
  CHECK(response && response->status == 200 && response->body.find("def greet") != std::string::npos);
  CHECK(response && response->body.find("href=\"/ui/p/demo/source\" aria-current=\"page\"") != std::string::npos);
  CHECK(response && response->body.find("All projects") != std::string::npos);
  CHECK(response && response->body.find("other-only.txt") == std::string::npos);
  auto foreign_file = client.Get("/ui/p/demo/source?path=other-only.txt");
  CHECK(foreign_file && foreign_file->status == 400);
  auto other_source = client.Get("/ui/p/other/source?path=other-only.txt");
  CHECK(other_source && other_source->status == 200 && other_source->body.find("OTHER_ONLY_SOURCE") != std::string::npos);
  auto invalid = client.Get("/ui/p/demo/source?path=..%2Fsecret");
  CHECK(invalid && invalid->status == 400);
  auto unknown = client.Get("/ui/p/unknown/source");
  CHECK(unknown && unknown->status == 400);
  auto test_page = client.Get("/ui/p/demo/tests");
  CHECK(test_page && test_page->status == 200 && test_page->body.find("Tests per function") != std::string::npos);
  auto bad_offset = client.Get("/ui/p/demo/tests?offset=-1");
  CHECK(bad_offset && bad_offset->status == 400);
  FileTrail many; many.lang = "python";
  for (int i = 0; i < 205; ++i) {
    Def d; d.lang = "python"; d.kind = "function"; d.name = "function_" + std::to_string(i);
    d.parts = {{Part::Text, "def " + d.name + "():\n    pass\n", {}}};
    many.parts.push_back({Part::Def, "", put_def(other->store(), d)});
    other_ns.lineage["many.py:" + d.name] = new_uuid();
  }
  other_ns.files["many.py"] = {"file", put_file(other->store(), many)};
  other->set_work_ns(other_ns, "import", "pagination fixture");
  auto first_page = client.Get("/ui/p/other/tests?problems=1&prefix=many.py");
  CHECK(first_page && first_page->status == 200 && first_page->body.find("Showing 1-200 of 205") != std::string::npos);
  CHECK(first_page && first_page->body.find("prefix=many.py&amp;problems=1&amp;offset=200") != std::string::npos);
  auto next_page = client.Get("/ui/p/other/tests?problems=1&prefix=many.py&offset=200");
  CHECK(next_page && next_page->status == 200 && next_page->body.find("Showing 201-205 of 205") != std::string::npos);
  auto without_source = repo.work_ns(); without_source.files.erase("src/greeter.py");
  repo.set_work_ns(without_source, "import", "remove from current state");
  auto historic_definition = client.Get(definition_url);
  CHECK(historic_definition && historic_definition->status == 200 && historic_definition->body == definition->body);
  auto deletion = commit(repo, "delete fixture source");
  auto removed_definition = client.Get("/ui/p/demo/commit/" + deletion.commit + "/definition?name=src/greeter.py:Greeter.greet&side=before");
  CHECK(removed_definition && removed_definition->status == 200 && removed_definition->body.find("def greet") != std::string::npos);
  projects.clear();
  auto empty = client.Get("/ui");
  CHECK(empty && empty->status == 200 && empty->body.find("No projects are hosted here yet") != std::string::npos);
  server.stop(); worker.join();
}
int main(int argc, char** argv) {
  if (argc == 3 && std::string(argv[1]) == "--fixture") { fixture(from_utf8(argv[2])); return 0; }
  if (argc == 3 && std::string(argv[1]) == "--snapshot") {
    auto root = from_utf8(argv[2]); auto repo = fixture(root / "fixture");
    write_file(root / "source.html", source_browser_page(*repo, "demo", "src/greeter.py"));
    write_file(root / "folders.html", source_browser_page(*repo, "demo", ""));
    return 0;
  }
  auto root = fs::temp_directory_path() / ("hs_source_browser_" + new_uuid());
  try { auto repo = fixture(root); run_checks(*repo); }
  catch (const std::exception& error) { ++failed; std::cerr << error.what() << '\n'; }
  fs::remove_all(root);
  std::cout << "Source browser tests: " << failed << " failures\n";
  return failed ? 1 : 0;
}
