// Checks of what joins machines to a hub and shows a store outside hashstash:
// versions and what a hub hands out (core/version.h, hub/dist.h), the help
// pages' Markdown (web/help.h), and the read-only folder view of a store
// (web/dav.h, ops/browse.h). Its own program: hs_platform_tests.
#include <httplib.h>

#include <fstream>
#include <iostream>
#include <thread>

#include "core/model.h"
#include "core/version.h"
#include "hub/dist.h"
#include "ops/browse.h"
#include "ops/repo.h"
#include "ops/usage.h"
#include "web/dav.h"
#include "web/help.h"

using namespace hs;
using json = nlohmann::json;
static int failed = 0, passed = 0;
#define CHECK(expr) do { if (!(expr)) { ++failed; std::cerr << "Failed (line " << __LINE__ << "): " #expr "\n"; } else ++passed; } while (0)

static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// Not named test*: hs verify takes such a function in a test file for a test
// case of the main test binary, and these run only in this program.
static void check_versions() {
  CHECK(compare_versions("0.2.0", "0.1.0") == 1);
  CHECK(compare_versions("0.9", "0.10.1") == -1);
  CHECK(compare_versions("1.0", "1.0.0") == 0);
  CHECK(compare_versions("", "0.1") == -1);
  CHECK(is_newer("0.1.0", "20261201.0000", "0.2.0", ""));
  CHECK(is_newer("0.2.0", "20261201.0000", "0.2.0", "20261219.1200"));
  CHECK(!is_newer("0.2.0", "20261219.1200", "0.2.0", "20261219.1200"));
  CHECK(!is_newer("0.3.0", "20260101.0000", "0.2.0", "20261219.1200"));
  CHECK(platform_serves("macos-universal", "macos-arm64") && platform_serves("macos-universal", "macos-x64"));
  CHECK(platform_serves("linux-x64", "linux-x64") && !platform_serves("macos-arm64", "macos-x64"));
  CHECK(!platform_serves("macos-universal", "linux-x64"));
  const BuildInfo& b = build_info();
  CHECK(!b.version.empty() && !b.build.empty() && b.platform == b.os + "-" + b.arch && b.store_format >= 7);
  json v = version_json("hs");
  CHECK(v.value("program", "") == "hs" && v.value("version", "") == b.version && v.value("platform", "") == b.platform);
  CHECK(has(version_line("hs"), b.version) && has(version_line("hs"), b.platform));
  std::string exe = own_executable();
  CHECK(!exe.empty() && fs::exists(from_utf8(exe)));
  CHECK(has(hs_usage(), "hs version") && has(hs_usage(), "hs browse") && has(hshub_usage(), "--clients"));
}

static void check_markdown() {
  std::vector<HelpHeading> heads;
  std::string html = markdown_html(
      "# Title\n\nSome *soft* and **strong** text with `code <b>` and a [link](WORKFLOW.md#locks).\n\n"
      "## Second part\n\n- one\n- two\n  - inner\n\n1. first\n2. second\n\n"
      "| Name | What |\n|---|---|\n| `hs` | the client |\n\n"
      "```sh\nhs status <x>\n```\n\n> quoted\n\n<script>alert(1)</script>\n\n[site](https://example.org/a?b=1&c=2) [bad](javascript:alert(1))\n",
      &heads);
  CHECK(heads.size() == 2 && heads[0].level == 1 && heads[0].text == "Title" && heads[1].id == "second-part");
  CHECK(has(html, "<h1") && has(html, "id=\"second-part\""));
  CHECK(has(html, "<em>soft</em>") && has(html, "<strong>strong</strong>"));
  CHECK(has(html, "<code>code &lt;b&gt;</code>"));
  CHECK(has(html, "href=\"/ui/help/workflow#locks\""));
  CHECK(has(html, "<ul>") && has(html, "<ol>") && has(html, "<li>inner"));
  CHECK(has(html, "<table>") && has(html, "<th>Name</th>") && has(html, "the client</td>"));
  CHECK(has(html, "<pre") && has(html, "hs status &lt;x&gt;"));
  CHECK(has(html, "<blockquote>"));
  CHECK(!has(html, "<script>") && has(html, "&lt;script&gt;"));
  CHECK(has(html, "href=\"https://example.org/a?b=1&amp;c=2\""));
  CHECK(!has(html, "href=\"javascript:"));
  // The documents the pages are made of are in the program.
  bool manual = false;
  for (auto& d : embedded_docs()) manual = manual || std::string(d.name) == "MANUAL.md";
  CHECK(manual);
}

static void put(const fs::path& file, const std::string& text) {
  std::ofstream out(file, std::ios::binary);
  out << text;
}

static void check_distribution(const fs::path& tmp) {
  fs::path dir = tmp / "clients";
  fs::create_directories(dir);
  put(dir / "hs-macos-universal", "mac client");
  put(dir / "hs-macos-universal.json", R"({"program":"hs","platform":"macos-universal","version":"9.1.0","build":"20270101.0000"})");
  // A platform that is never this program's own: the hub's own programs come first for its own platform.
  put(dir / "hs-haiku-x64", "haiku client");
  put(dir / "hs-haiku-x64.json", R"({"program":"hs","platform":"haiku-x64","version":"9.0.0","build":"20270101.0000"})");
  put(dir / "hs-haiku-x64-old", "x");
  put(dir / "hashstash-9.1.0-macos-universal.pkg", "a package");
  put(dir / "notes.sha256", "not handed out");
  Distribution dist(dir, "https://example.org/source.git");
  CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  auto all = dist.downloads();
  bool pkg = false, sidecar = false;
  for (auto& d : all) {
    pkg = pkg || d.file == "hashstash-9.1.0-macos-universal.pkg";
    sidecar = sidecar || ends_with(d.file, ".json") || ends_with(d.file, ".sha256");
  }
  CHECK(pkg && !sidecar);
  auto mac = dist.best("hs", "macos-arm64");
  CHECK(mac && mac->file == "hs-macos-universal" && mac->version == "9.1.0" && mac->size == 10);
  CHECK(mac && mac->sha256 == sha256_hex("mac client"));
  CHECK(dist.best("hs", "macos-x64").has_value());
  CHECK(!dist.best("hs", "freebsd-x64"));
  CHECK(dist.find("hs-haiku-x64").has_value() && !dist.find("../hs-haiku-x64") && !dist.find("hs-haiku-x64.json"));

  const std::string hub = "http://hub.example:7420";
  json newer = dist.update_check(hub, "hs", "haiku-x64", "0.2.0", "20261219.0000");
  CHECK(newer.value("update_available", false));
  CHECK(newer["latest"].value("version", "") == "9.0.0" && has(newer["latest"].value("url", ""), hub + "/download/hs-haiku-x64"));
  CHECK(has(newer.value("how", ""), hub + "/install.sh"));
  json same = dist.update_check(hub, "hs", "haiku-x64", "9.0.0", "20270101.0000");
  CHECK(!same.value("update_available", true));
  json ahead = dist.update_check(hub, "hs", "haiku-x64", "9.5.0", "");
  CHECK(!ahead.value("update_available", true));
  json none = dist.update_check(hub, "hs", "freebsd-x64", "0.1.0", "");
  CHECK(!none.value("update_available", true) && !none.value("note", "").empty());

  json setup = dist.client_setup(hub, "demo", "macos");
  CHECK(has(setup.dump(), hub + "/install.sh") && has(setup.dump(), "/opt/hashstash/bin"));
  CHECK(has(setup.dump(), hub + "/demo") && has(setup.dump(), hub + "/mcp/demo"));
  CHECK(setup.contains("steps") && setup["steps"].is_array() && setup["steps"].size() >= 5);
  json win = dist.client_setup(hub, "demo", "windows");
  CHECK(has(win.dump(), "install.ps1"));
  std::string sh = dist.install_sh(hub), ps = dist.install_ps1(hub);
  CHECK(has(sh, hub) && has(sh, "/etc/paths.d/hashstash") && has(sh, "https://example.org/source.git") && starts_with(sh, "#!/bin/sh"));
  CHECK(!has(sh, "{HUB}") && !has(sh, "{SOURCE}") && !has(sh, "\r"));
  CHECK(has(ps, hub) && !has(ps, "{HUB}"));
  json v = dist.version(hub);
  CHECK(v.value("version", "") == build_info().version && v["downloads"].is_array() && v["downloads"].size() >= 3);

  CHECK(hub_url_of("hub.example:7420", "http://fallback:1") == "http://hub.example:7420");
  CHECK(hub_url_of("evil\"><script>", "http://fallback:1") == "http://fallback:1");
  CHECK(hub_url_of("", "http://fallback:1") == "http://fallback:1");
  auto [h, project] = split_remote("http://hub.example:7420/demo");
  CHECK(h == "http://hub.example:7420" && project == "demo");

  // Over HTTP, as a client sees it.
  httplib::Server srv;
  mount_distribution(srv, dist, hub);
  mount_help(srv, &dist, hub);
  int port = srv.bind_to_any_port("127.0.0.1");
  std::thread t([&] { srv.listen_after_bind(); });
  srv.wait_until_ready();
  {
    httplib::Client cli("127.0.0.1", port);
    auto r = cli.Get("/api/version");
    CHECK(r && r->status == 200 && json::parse(r->body).value("version", "") == build_info().version);
    r = cli.Get("/api/update?program=hs&platform=macos-arm64&version=0.1.0");
    CHECK(r && r->status == 200 && json::parse(r->body).value("update_available", false));
    r = cli.Get("/download/hs-macos-universal");
    CHECK(r && r->status == 200 && r->body == "mac client");
    r = cli.Get("/download/hs-macos-universal.sha256");
    CHECK(r && r->status == 200 && starts_with(r->body, sha256_hex("mac client")));
    r = cli.Get("/download/hs-macos-universal.json");
    CHECK(r && r->status == 404);
    r = cli.Get("/download/..%2Fsecret");
    CHECK(r && r->status == 404);
    r = cli.Get("/install.sh");
    CHECK(r && r->status == 200 && has(r->body, "http://127.0.0.1:" + std::to_string(port)));
    r = cli.Get("/api/client-setup?project=demo&os=linux");
    CHECK(r && r->status == 200 && has(r->body, "/etc/profile.d/hashstash.sh"));
    for (const char* page : {"/ui/help", "/ui/help/manual", "/ui/help/install", "/ui/help/explorer", "/ui/help/commands",
                             "/ui/help/tools", "/ui/help/downloads", "/ui/help/search?q=lock"}) {
      r = cli.Get(page);
      CHECK(r && r->status == 200 && has(r->body, "</html>"));
      if (!r || r->status != 200) std::cerr << "  page " << page << " -> " << (r ? r->status : 0) << "\n";
    }
    r = cli.Get("/ui/help/tools");
    CHECK(r && has(r->body, "hs_update_check") && has(r->body, "hs_client_setup") && has(r->body, "hs_lock"));
    r = cli.Get("/ui/help/downloads");
    CHECK(r && has(r->body, "hs-macos-universal") && has(r->body, "9.1.0"));
    r = cli.Get("/ui/help/site/MANUAL.md");
    CHECK(r && r->status == 302 && r->get_header_value("Location") == "/ui/help/manual");
    r = cli.Get("/ui/help/site/guide.html");
    CHECK(r && r->status == 200 && has(r->body, "INSTALL.md"));
    r = cli.Get("/ui/help/no-such-page");
    CHECK(r && r->status == 404);
  }
  srv.stop();
  t.join();
}

static std::unique_ptr<Repo> fixture(const fs::path& path) {
  auto repo = Repo::init(path, "demo");
  auto& s = repo->store();
  Namespace ns;
  Def fn;
  fn.lang = "python", fn.kind = "function", fn.name = "greet";
  fn.parts = {{Part::Text, "def greet(name):\n    return 'Hello ' + name\n", {}}};
  FileTrail trail;
  trail.lang = "python";
  trail.parts = {{Part::Text, "# greetings\n\n", {}}, {Part::Def, "", put_def(s, fn)}};
  ns.files["src/greeter.py"] = {"file", put_file(s, trail)};
  ns.lineage["src/greeter.py:greet"] = new_uuid();
  ns.files["docs/notes & tips.txt"] = {"blob", s.put("blob", "0123456789abcdefghij")};
  ns.files["assets/icon.bin"] = {"blob", s.put("blob", std::string("\0\1\2", 3))};
  ns.files["top.txt"] = {"blob", s.put("blob", "top\n")};
  repo->set_work_ns(ns, "import", "browse fixture");
  return repo;
}

static void check_dav(const fs::path& root) {
  DavView view([root] { return Repo::open_readonly(root); }, "demo", "");
  std::map<std::string, std::string> local = {{"Host", "127.0.0.1:7440"}};
  DavResponse r = view.handle("OPTIONS", "/", local);
  CHECK(r.status == 200 && r.header("DAV") == "1" && has(r.header("Allow"), "PROPFIND") && !has(r.header("Allow"), "PUT"));

  auto depth = [&](const std::string& d) {
    auto h = local;
    h["Depth"] = d;
    return h;
  };
  r = view.handle("PROPFIND", "/", depth("1"));
  CHECK(r.status == 207 && has(r.body, "<D:href>/demo/</D:href>") && has(r.body, "<D:collection/>"));
  r = view.handle("PROPFIND", "/demo/", depth("0"));
  CHECK(r.status == 207 && has(r.body, "<D:href>/demo/</D:href>") && !has(r.body, "top.txt"));
  r = view.handle("PROPFIND", "/demo", depth("1"));
  CHECK(r.status == 207 && has(r.body, "<D:href>/demo/src/</D:href>") && has(r.body, "<D:href>/demo/top.txt</D:href>") &&
        has(r.body, "<D:href>/demo/docs/</D:href>") && !has(r.body, "greeter.py"));
  CHECK(has(r.body, "<D:getcontentlength>4</D:getcontentlength>"));
  r = view.handle("PROPFIND", "/demo/docs/", depth("1"));
  CHECK(r.status == 207 && has(r.body, "/demo/docs/notes%20%26%20tips.txt") && has(r.body, "<D:displayname>notes &amp; tips.txt</D:displayname>") &&
        has(r.body, "<D:getcontentlength>20</D:getcontentlength>"));
  r = view.handle("PROPFIND", "/demo/src/greeter.py", depth("0"));
  CHECK(r.status == 207 && has(r.body, "<D:resourcetype/>") && has(r.body, "getetag"));
  CHECK(view.handle("PROPFIND", "/demo/nothing", depth("0")).status == 404);
  CHECK(view.handle("PROPFIND", "/other/", depth("0")).status == 404);

  const std::string source = "# greetings\n\ndef greet(name):\n    return 'Hello ' + name\n";
  r = view.handle("GET", "/demo/src/greeter.py", local);
  CHECK(r.status == 200 && r.body == source && r.header("Content-Type") == "text/plain" && !r.header("ETag").empty());
  r = view.handle("HEAD", "/demo/src/greeter.py", local);
  CHECK(r.status == 200 && r.body.empty() && r.header("Content-Length") == std::to_string(source.size()));
  r = view.handle("GET", "/demo/docs/notes%20%26%20tips.txt", local);
  CHECK(r.status == 200 && r.body == "0123456789abcdefghij");
  auto range = [&](const std::string& spec) {
    auto h = local;
    h["Range"] = spec;
    return view.handle("GET", "/demo/docs/notes%20%26%20tips.txt", h);
  };
  r = range("bytes=2-5");
  CHECK(r.status == 206 && r.body == "2345" && r.header("Content-Range") == "bytes 2-5/20");
  r = range("bytes=15-");
  CHECK(r.status == 206 && r.body == "fghij");
  r = range("bytes=-3");
  CHECK(r.status == 206 && r.body == "hij");
  r = range("bytes=18-400");
  CHECK(r.status == 206 && r.body == "ij");
  CHECK(range("bytes=40-50").status == 416);
  r = view.handle("GET", "/demo/assets/icon.bin", local);
  CHECK(r.status == 200 && r.body == std::string("\0\1\2", 3) && r.header("Content-Type") == "application/octet-stream");
  r = view.handle("GET", "/demo/src/", local);
  CHECK(r.status == 200 && has(r.body, "greeter.py"));
  r = view.handle("GET", "/demo/src", local);
  CHECK(r.status == 301 && r.header("Location") == "/demo/src/");
  CHECK(view.handle("GET", "/demo/src/greeter.py/", local).status == 404);
  CHECK(view.handle("GET", "/demo/src/nothing.py", local).status == 404);

  // Nothing is written through the folder, and nothing outside it is reached.
  for (const char* method : {"PUT", "DELETE", "MKCOL", "MOVE", "COPY", "PROPPATCH", "LOCK", "POST"})
    CHECK(view.handle(method, "/demo/top.txt", local).status == 403);
  CHECK(view.handle("BREW", "/demo/top.txt", local).status == 405);
  CHECK(view.handle("GET", "/demo/../top.txt", local).status == 400);
  CHECK(view.handle("GET", "/demo/%2e%2e/top.txt", local).status == 400);
  CHECK(view.handle("GET", "/demo/src%5C..%5Ctop.txt", local).status == 400);
  CHECK(view.handle("GET", "demo/top.txt", local).status == 400);
  CHECK(view.handle("GET", "/demo/top.txt", {{"Host", "evil.example"}}).status == 403);
  CHECK(view.handle("GET", "/demo/top.txt", {{"Host", "localhost:7440"}}).status == 200);
  CHECK(view.handle("GET", "/demo/top.txt", {{"host", "[::1]:7440"}}).status == 200);
  CHECK(view.handle("GET", "/demo/top.txt", {}).status == 200);

  // The folder follows the store: a change shows after the view's short memory.
  {
    auto repo = Repo::open(root);
    Namespace ns = repo->work_ns();
    ns.files["added.txt"] = {"blob", repo->store().put("blob", "new")};
    ns.files.erase("top.txt");
    repo->set_work_ns(ns, "import", "a change while it is being browsed");
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(1700));
  r = view.handle("GET", "/demo/added.txt", local);
  CHECK(r.status == 200 && r.body == "new");
  CHECK(view.handle("GET", "/demo/top.txt", local).status == 404);
  view.release();
  CHECK(view.handle("GET", "/demo/added.txt", local).status == 200);

  // Over a real connection, kept open for several requests.
  DavServer server(view);
  int port = server.listen_on(0, 1);
  CHECK(port > 0);
  server.set_stop_path("/.stop-me");
  std::thread t([&] { server.serve(0); });
  {
    httplib::Client cli("127.0.0.1", port);
    cli.set_keep_alive(true);
    auto res = cli.Get("/demo/added.txt");
    CHECK(res && res->status == 200 && res->body == "new" && res->get_header_value("Server") == "hashstash");
    res = cli.Options("/");
    CHECK(res && res->status == 200 && res->get_header_value("DAV") == "1");
    res = cli.Put("/demo/added.txt", "overwritten", "text/plain");
    CHECK(res && res->status == 403);
    res = cli.Get("/demo/added.txt");
    CHECK(res && res->status == 200 && res->body == "new");
    res = cli.Head("/demo/src/greeter.py");
    CHECK(res && res->status == 200 && res->get_header_value("Content-Length") == std::to_string(source.size()));
    res = cli.Get("/.stop-me");
    CHECK(res && res->status == 200);
  }
  t.join();
}

static void check_browse_targets(const fs::path& tmp, const fs::path& root) {
  fs::create_directories(root / "src" / "deep");
  BrowseTarget t = browse_target(root);
  CHECK(t.name == "demo" && t.store_file.empty() && fs::equivalent(t.root, root));
  CHECK(fs::equivalent(browse_target(root / "src" / "deep").root, root));
  CHECK(fs::equivalent(browse_target(root / ".hs").root, root));
  CHECK(fs::equivalent(browse_target(root / ".hs" / "store.db").root, root));
  CHECK(browse_target(root / ".hs" / "store.db").key() == t.key());

  fs::path link;
  json exported;
  {
    auto repo = Repo::open(root);
    link = browse_link(*repo);
    exported = browse_export(*repo, tmp / "carried" / "demo-copy");
    bool again_refused = false;
    try {
      browse_export(*repo, tmp / "carried" / "demo-copy.hashstash");
    } catch (std::exception&) {
      again_refused = true;
    }
    CHECK(again_refused);
  }
  CHECK(link.filename() == "demo.hashstash" && fs::equivalent(browse_target(link).root, root));
  fs::path file = from_utf8(exported.value("file", ""));
  CHECK(file.extension() == ".hashstash" && fs::exists(file) && !fs::exists(fs::path(file).concat("-wal")));
  BrowseTarget carried = browse_target(file);
  CHECK(carried.name == "demo" && !carried.store_file.empty() && carried.key() != t.key());
  {
    DavView view([carried] { return open_browse_repo(carried); }, carried.name, "");
    DavResponse r = view.handle("GET", "/demo/added.txt", {});
    CHECK(r.status == 200 && r.body == "new");
    r = view.handle("GET", "/demo/src/greeter.py", {});
    CHECK(r.status == 200 && has(r.body, "def greet"));
  }
  CHECK(!fs::exists(fs::path(file).concat("-wal")) && !fs::exists(file.parent_path() / ".hs"));

  auto refused = [](const fs::path& p) {
    try {
      browse_target(p);
    } catch (std::exception& e) {
      return std::string(e.what()).size() > 10;
    }
    return false;
  };
  put(tmp / "plain.hashstash", "just text");
  put(tmp / "pointer-away.hashstash", R"({"hashstash":"pointer","store":"../somewhere/else.db"})");
  put(tmp / "other.db", std::string("SQLite format 3\0", 16) + std::string(4096, '\0'));
  fs::create_directories(tmp / "no-project");
  CHECK(refused(tmp / "plain.hashstash"));
  CHECK(refused(tmp / "pointer-away.hashstash"));
  CHECK(refused(tmp / "other.db"));
  CHECK(refused(tmp / "does-not-exist"));
  CHECK(browse_location(7440, "demo").find("7440") != std::string::npos || browse_location(7440, "demo").find("demo") != std::string::npos);
}

static void check_processes() {
#ifndef _WIN32
  RunResult r = run_program(fs::path("/"), {"/bin/sh", "-c", "pwd; echo out; echo err 1>&2; exit 3"});
  CHECK(r.code == 3 && has(r.output, "/\n") && has(r.output, "out") && has(r.output, "err"));
  r = run_program(fs::path(), {"/definitely/not/a/program"});
  CHECK(r.code == 127);
  r = run_program(fs::path(), {"/bin/sh", "-c", "cat"});  // no input to wait for
  CHECK(r.code == 0 && r.output.empty());
  fs::path mark = fs::temp_directory_path() / ("hs-spawn-" + random_hex(6));
  CHECK(spawn_detached({"/bin/sh", "-c", "echo started > '" + mark.string() + "'"}));
  for (int i = 0; i < 50 && !fs::exists(mark); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(fs::exists(mark));
  fs::remove(mark);
#else
  RunResult r = run_program(fs::path(), {"cmd.exe", "/c", "echo out& exit 3"});
  CHECK(r.code == 3 && has(r.output, "out"));
#endif
}

int main() {
  fs::path tmp = fs::temp_directory_path() / ("hs-platform-" + random_hex(8));
  fs::create_directories(tmp);
  int code = 0;
  try {
    check_versions();
    check_markdown();
    check_distribution(tmp);
    fixture(tmp / "demo");
    check_dav(tmp / "demo");
    check_browse_targets(tmp, tmp / "demo");
    check_processes();
  } catch (std::exception& e) {
    std::cerr << "Stopped by: " << e.what() << "\n";
    code = 1;
  }
  std::error_code ec;
  fs::remove_all(tmp, ec);
  std::cout << passed << " checks passed, " << failed << " failed\n";
  return failed || code ? 1 : 0;
}
