#include "web/ui.h"
#include "core/read_budget.h"
#include "web/source_browser.h"

#include <httplib.h>

#include <algorithm>
#include <set>
#include <sstream>

#include "ops/context.h"
#include "ops/diff.h"
#include "ops/history.h"
#include "ops/locks.h"
#include "ops/query.h"
#include "ops/repo.h"
#include "ops/owed.h"
#include "ops/reqs.h"
#include "ops/review.h"
#include "ops/sync.h"
#include "ops/tests.h"
#include "ops/verify.h"
#include "ops/work.h"

namespace hs {

using json = nlohmann::json;

namespace {

// ---- small helpers ----------------------------------------------------------

std::string esc(const std::string& s) {
  std::string o;
  o.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"': o += "&quot;"; break;
      case '\'': o += "&#39;"; break;
      default: o += c;
    }
  }
  return o;
}

std::string url_enc(const std::string& s) {
  static const char* hex = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/' || c == ':') o += (char)c;
    else {
      o += '%';
      o += hex[c >> 4];
      o += hex[c & 15];
    }
  }
  return o;
}

std::string first_line(const std::string& s) { return s.substr(0, s.find('\n')); }

std::vector<std::string> text_lines(const std::string& s) {
  std::vector<std::string> out;
  for (auto& l : split_lines(s)) {
    std::string t = l;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
    out.push_back(t);
  }
  return out;
}

std::string badge(const std::string& cls, const std::string& text) {
  return "<span class=\"badge " + cls + "\">" + esc(text) + "</span>";
}

std::string review_badge(const json& rv) {
  std::string level = rv.value("level", "unreviewed");
  std::string label = rv.value("label", "unreviewed");
  std::string cls = level == "human" ? (rv.value("human_verdict", "") == "changes_requested" ? "bad" : "good")
                    : level == "ai"  ? "ai"
                                     : "muted";
  return badge(cls, label);
}

std::string verify_badge(const std::string& v) {
  return badge(v == "passed" ? "good" : v == "failed" ? "bad" : "muted", v == "passed" ? "tests passed" : v);
}

std::string tests_badge(const json& t) {
  if (t.is_null()) return "";
  int total = t.value("total", 0), passed = t.value("passed", 0), failed = t.value("failed", 0);
  std::string cls = failed ? "bad" : total == 0 ? "warn" : passed == total ? "good" : "muted";
  return badge(cls, t.value("summary", ""));
}

// Pass/fail/not-run bar for a test summary.
std::string tests_bar(const json& t) {
  int total = t.value("total", 0);
  if (total == 0) return "<div class=\"bar\"></div>";
  auto pct = [&](int n) { return std::to_string(100.0 * n / total) + "%"; };
  return "<div class=\"bar\"><i class=\"p\" style=\"width:" + pct(t.value("passed", 0)) + "\"></i><i class=\"f\" style=\"width:" +
         pct(t.value("failed", 0)) + "\"></i></div>";
}

const char* kCss = R"CSS(
:root{--bg:#fbfaf7;--fg:#1f2328;--mut:#5d636b;--line:#dcd8cf;--card:#fff;--soft:#f2f0ea;--acc:#2f6f5e;
--good:#2f6f5e;--goodbg:#e2efe9;--bad:#a3302a;--badbg:#f8e1df;--warn:#9a5b00;--warnbg:#fbefd9;--ai:#3b5ba5;--aibg:#e4eaf7;
--add:#e6f4ea;--addn:#cdebd6;--del:#fbe9e7;--deln:#f5d0cb;--mono:ui-monospace,"Cascadia Code",Consolas,monospace}
@media (prefers-color-scheme:dark){:root{--bg:#15171a;--fg:#e6e3dc;--mut:#a2a7ad;--line:#353a40;--card:#1d2024;--soft:#24282d;
--acc:#6fc2a6;--good:#6fc2a6;--goodbg:#1f3530;--bad:#ef8a83;--badbg:#3d2322;--warn:#e0a84a;--warnbg:#3a2f1c;--ai:#8fa9eb;--aibg:#232c40;
--add:#17301f;--addn:#1d3d27;--del:#3a1d1b;--deln:#4a2421}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.5 "Segoe UI",system-ui,sans-serif}
a{color:var(--acc)}header{background:var(--card);border-bottom:1px solid var(--line);position:sticky;top:0;z-index:2}
header .in{max-width:1200px;margin:0 auto;padding:10px 16px;display:flex;gap:18px;align-items:center;flex-wrap:wrap}
header b a{color:var(--fg);text-decoration:none}header nav a{margin-right:14px;color:var(--mut);text-decoration:none}
.hub-bar{justify-content:space-between}.hub-links{display:flex;gap:4px}header .hub-links a{margin:0;padding:4px 10px;border-radius:6px;color:var(--acc)}header .hub-links a[aria-current=page]{background:var(--goodbg);font-weight:700}.hub-brand{font-weight:700;color:var(--fg);text-decoration:none}.project-switch{font-size:13px;font-weight:600}
.project-context{border-top:1px solid var(--line)}.project-label{color:var(--mut);font-size:11px;text-transform:uppercase;letter-spacing:.08em}.project-name{color:var(--fg);font-weight:700;font-size:18px;text-decoration:none;overflow-wrap:anywhere}
header .project-tabs{display:flex;flex-wrap:wrap;gap:4px;margin-left:auto}header .project-tabs a{margin:0;padding:6px 10px;border-radius:6px;font-size:14px}header .project-tabs a[aria-current=page]{background:var(--goodbg);color:var(--good);font-weight:600}
.project-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:16px;margin-top:22px}.project-card{display:block;background:var(--card);border:1px solid var(--line);border-radius:10px;padding:20px;color:var(--fg);text-decoration:none;min-width:0}.project-card:hover{border-color:var(--acc);background:var(--soft)}.project-card:focus-visible{outline:2px solid var(--acc);outline-offset:3px}.project-card h2{margin:0 0 10px;color:var(--acc);font-size:19px;overflow-wrap:anywhere}.project-card p{margin:6px 0}.project-card .project-last{overflow-wrap:anywhere;font-size:13px;color:var(--mut)}
.project-shortcuts{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:16px;margin:24px 0}.project-shortcuts .project-card h2{font-size:17px}.project-stats{display:flex;flex-wrap:wrap;gap:12px;color:var(--mut);font-size:13px}
@media(max-width:760px){header .project-tabs{margin-left:0;width:100%}.project-grid{grid-template-columns:1fr}}
main{max-width:1200px;margin:0 auto;padding:16px 16px 60px}h1{font-size:22px;margin:8px 0}h2{font-size:18px;margin:28px 0 8px}
.meta{color:var(--mut)}.badge{display:inline-block;font-size:12px;font-weight:600;padding:1px 8px;border-radius:99px;white-space:nowrap}
.good{background:var(--goodbg);color:var(--good)}.bad{background:var(--badbg);color:var(--bad)}.warn{background:var(--warnbg);color:var(--warn)}
.ai{background:var(--aibg);color:var(--ai)}.muted{background:var(--soft);color:var(--mut)}
table{border-collapse:collapse;width:100%}th,td{text-align:left;padding:6px 8px;border-bottom:1px solid var(--line);vertical-align:top}
th{background:var(--soft);font-weight:600}td.h{font-family:var(--mono);white-space:nowrap}
.cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(200px,1fr));gap:12px;margin:12px 0}
.card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:12px 14px}.card .n{font-size:24px;font-weight:700}
.change{background:var(--card);border:1px solid var(--line);border-radius:10px;margin:12px 0;overflow:hidden}
.change summary{padding:8px 12px;background:var(--soft);cursor:pointer;display:flex;gap:10px;align-items:center;flex-wrap:wrap}
.change summary code{font-weight:600}.wrap{overflow-x:auto}
table.diff{font:13px/1.45 var(--mono);width:100%}table.diff td{border:0;padding:0 8px;white-space:pre}
table.diff td.n{color:var(--mut);text-align:right;user-select:none;width:1%;padding:0 6px}
tr.a td{background:var(--add)}tr.a td.n{background:var(--addn)}tr.d td{background:var(--del)}tr.d td.n{background:var(--deln)}
tr.gap td{background:var(--soft);color:var(--mut);text-align:center;padding:2px}
.bar{height:8px;border-radius:4px;background:var(--soft);overflow:hidden;display:flex;min-width:120px}
.bar .p{background:var(--good)}.bar .f{background:var(--bad)}
form.review{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:14px;margin:12px 0}
form.review textarea{width:100%;min-height:80px;font:inherit;padding:8px;background:var(--bg);color:var(--fg);border:1px solid var(--line);border-radius:6px}
form.review input[type=text],form.review input[type=password]{font:inherit;padding:4px 8px;background:var(--bg);color:var(--fg);border:1px solid var(--line);border-radius:6px}
form.review label{margin-right:16px}button{font:inherit;padding:6px 16px;border-radius:6px;border:0;background:var(--acc);color:var(--bg);font-weight:600;cursor:pointer}
.rev{border-left:4px solid var(--line);padding:6px 12px;margin:8px 0;background:var(--card)}.rev.human{border-color:var(--good)}.rev.ai{border-color:var(--ai)}
pre.code{font:13px/1.45 var(--mono);background:var(--card);border:1px solid var(--line);border-radius:10px;padding:10px;overflow-x:auto}
.flash{padding:8px 12px;border-radius:8px;margin:8px 0}
)CSS";

bool g_access_nav = false;

std::string page(const std::string& title, const std::string& project, const std::string& body, const std::string& section = "") {
  std::string nav;
  if (!project.empty()) {
    std::string base = "/ui/p/" + url_enc(project);
    nav = "<div class=\"in project-context\"><span class=\"project-label\">Project</span><a class=\"project-name\" href=\"" + base + "\">" + esc(project) + "</a><nav class=\"project-tabs\" aria-label=\"Project navigation\">";
    auto tab = [&](const std::string& label, const std::string& suffix, const std::string& id) {
      nav += "<a href=\"" + base + suffix + "\"" + (section == id ? " aria-current=\"page\"" : "") + ">" + label + "</a>";
    };
    tab("Overview", "", "overview"); tab("Source", "/source", "source");
    tab("Commits", "/commits", "commits"); tab("Uncommitted", "/work", "work"); tab("Tests", "/tests", "tests");
    tab("Owed runs", "/pending", "pending");
    tab("Requirements", "/requirements", "requirements");
    if (g_access_nav) tab("Access", "/access", "access");
    nav += "</nav></div>";
  }
  return "<!doctype html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
         "<title>" + esc(title) + (project.empty() ? "" : " · " + esc(project)) + " · Hashstash hub</title><style>" + kCss + "</style></head><body><header><div class=\"in hub-bar\"><a class=\"hub-brand\" href=\"/ui\">Hashstash hub</a>"
         "<nav class=\"hub-links\"><a class=\"project-switch\" href=\"/ui\">All projects</a>"
         "<a class=\"project-switch\" href=\"/ui/help\"" + std::string(section == "help" ? " aria-current=\"page\"" : "") + ">Help</a></nav></div>" + nav +
         "</header><main>" + body + "</main></body></html>";
}

// Line diff as a table with old/new line numbers; long unchanged runs fold.
std::string diff_table(const std::string& a, const std::string& b) {
  if (a.size() + b.size() > 200000 ||
      std::count(a.begin(), a.end(), '\n') + std::count(b.begin(), b.end(), '\n') > 2000)
    return "<p class=\"meta\">Diff exceeds the browser preview limit. View the file in Source or compare it locally.</p>";
  auto ops = diff_lines(text_lines(a), text_lines(b));
  const size_t ctx = 3;
  std::vector<bool> keep(ops.size(), false);
  for (size_t i = 0; i < ops.size(); ++i)
    if (ops[i].op != ' ')
      for (size_t j = (i >= ctx ? i - ctx : 0); j < std::min(ops.size(), i + ctx + 1); ++j) keep[j] = true;
  std::string o = "<div class=\"wrap\"><table class=\"diff\">";
  size_t i = 0;
  while (i < ops.size()) {
    if (!keep[i]) {
      size_t j = i;
      while (j < ops.size() && !keep[j]) ++j;
      o += "<tr class=\"gap\"><td colspan=\"4\">&#8943; " + std::to_string(j - i) + " unchanged line" +
           (j - i == 1 ? "" : "s") + "</td></tr>";
      i = j;
      continue;
    }
    auto& op = ops[i];
    std::string cls = op.op == '+' ? "a" : op.op == '-' ? "d" : "";
    o += "<tr class=\"" + cls + "\"><td class=\"n\">" + (op.a >= 0 ? std::to_string(op.a + 1) : "") + "</td><td class=\"n\">" +
         (op.b >= 0 ? std::to_string(op.b + 1) : "") + "</td><td class=\"n\">" + (op.op == ' ' ? "" : std::string(1, op.op)) +
         "</td><td>" + esc(op.text) + "</td></tr>";
    ++i;
  }
  return o + "</table></div>";
}

std::string def_link(const std::string& project, const std::string& qname) {
  return "<a href=\"/ui/p/" + url_enc(project) + "/def?name=" + url_enc(qname) + "\"><code>" + esc(qname) + "</code></a>";
}

// Per-definition and module-code changes of a namespace diff.
std::string changes_html(Repo& repo, const std::string& project, const NamespaceDiff& d, const json& tests, bool all,
                         const std::string& more_link, const std::string& commit_hash = "") {
  Store& s = repo.store();
  std::string o;
  if (d.empty()) return "<p class=\"meta\">No changes.</p>";
  o += "<p class=\"meta\">" + std::to_string(d.defs.size()) + " definition changes and " + std::to_string(d.module_changes.size()) +
    " file-level previews. Green marks added lines; red marks removed lines. Each preview shows three lines of unchanged context. "
    "Nested definitions are shown separately; their parent uses placeholders. Use the arrow to expand or collapse a preview.</p>";
  if (!commit_hash.empty()) o += "<p class=\"meta\">Click a definition name to view its full code at this commit.</p>";
  for (auto& f : d.files_added) o += "<div>" + badge("good", "new file") + " <code>" + esc(f) + "</code></div>";
  for (auto& f : d.files_removed) o += "<div>" + badge("bad", "deleted file") + " <code>" + esc(f) + "</code></div>";
  if (d.tests_changed) o += "<div>" + badge("muted", "test links changed") + "</div>";
  if (d.git_ignore_changed) o += "<div>" + badge("muted", "git-ignore rules changed") + "</div>";
  const size_t limit = 150;
  size_t shown = 0;
  for (auto& c : d.defs) {
    if (!all && shown >= limit) break;
    ++shown;
    auto [a, b] = change_texts(s, c);
    std::string name = c.kind == "removed" ? c.old_name : c.new_name;
    std::string title = c.kind.find("renamed") != std::string::npos ? esc(c.old_name) + " &rarr; " + def_link(project, c.new_name)
                        : c.kind == "removed"                       ? "<code>" + esc(name) + "</code>"
                                                                    : def_link(project, name);
    if (!commit_hash.empty()) {
      title = "<a href=\"/ui/p/" + url_enc(project) + "/commit/" + commit_hash + "/definition?name=" + url_enc(name) +
        (c.kind == "removed" ? "&amp;side=before" : "") + "\"><code>" + esc(name) + "</code></a>";
      if (c.kind.find("renamed") != std::string::npos) title = esc(c.old_name) + " &rarr; " + title;
    }
    std::string kcls = c.kind == "added" ? "good" : c.kind == "removed" ? "bad" : "muted";
    int lines = count_lines(a) + count_lines(b);
    o += std::string("<details class=\"change\"") + (lines < 400 ? " open" : "") + "><summary>" + badge(kcls, c.kind) + " " +
         title + " " + (tests.contains(name) ? tests_badge(tests[name]) : "") + "</summary>" + diff_table(a, b) + "</details>";
  }
  if (!all && d.defs.size() > limit)
    o += "<p>" + std::to_string(d.defs.size() - limit) + " more changed definitions. <a href=\"" + more_link +
         "\">Show all</a></p>";
  for (auto& m : d.module_changes) {
    auto [a, b] = change_texts(s, m);
    std::string kcls = m.kind == "added" ? "good" : m.kind == "removed" ? "bad" : "muted";
    o += "<details class=\"change\" open><summary>" + badge(kcls, "module code " + m.kind) + " <code>" + esc(m.path) +
         "</code></summary>" + diff_table(a, b) + "</details>";
  }
  return o;
}

std::string reviews_html(Store& s, const Hash& commit) {
  std::string o;
  for (auto& r : reviews_of(s, commit)) {
    std::string verdict = r.verdict == "approved" ? badge("good", "approved")
                          : r.verdict == "changes_requested" ? badge("bad", "changes requested")
                                                             : badge("muted", "comment");
    o += "<div class=\"rev " + r.kind + "\">" + badge(r.kind == "human" ? "good" : "ai", r.kind == "human" ? "person" : "AI") + " <b>" +
         esc(r.reviewer) + "</b> " + verdict + " <span class=\"meta\">" + esc(format_time(r.time)) + "</span>";
    if (!r.summary.empty()) o += "<div>" + esc(r.summary) + "</div>";
    for (auto& c : r.comments)
      o += "<div class=\"meta\"><code>" + esc(c.value("name", "")) + (c.contains("line") ? ":" + c["line"].dump() : "") + "</code> " +
           esc(c.value("text", "")) + "</div>";
    o += "</div>";
  }
  if (o.empty()) o = "<p class=\"meta\">No reviews yet.</p>";
  return o;
}

std::string cookie(const httplib::Request& req, const std::string& name) {
  std::string all = req.get_header_value("Cookie");
  size_t p = 0;
  while (p < all.size()) {
    size_t semi = all.find(';', p);
    std::string kv = trim(all.substr(p, semi == std::string::npos ? std::string::npos : semi - p));
    if (starts_with(kv, name + "=")) return httplib::detail::decode_url(kv.substr(name.size() + 1), true);
    if (semi == std::string::npos) break;
    p = semi + 1;
  }
  return "";
}

// ---- pages ------------------------------------------------------------------

std::string projects_page(const UiSite& site) {
  auto projects = site.projects(); std::sort(projects.begin(), projects.end());
  std::string o = "<h1>Projects</h1><p class=\"meta\">Choose a project to browse its source, commits and tests.</p><div class=\"project-grid\">";
  size_t shown = 0;
  for (auto& p : projects) {
    Repo* r = site.open(p);
    if (!r) continue;
    ++shown;
    o += "<a class=\"project-card\" href=\"/ui/p/" + url_enc(p) + "\"><h2>" + esc(p) + "</h2><p class=\"project-stats\"><span>Branch: " +
      esc(r->branch()) + "</span><span>" + std::to_string(r->work_ns().files.size()) + " files</span></p>";
    if (auto head = r->head_commit()) {
      auto latest = load_commit(r->store(), *head);
      o += "<p class=\"project-last\">Latest commit: " + esc(first_line(latest.message)) + "</p>";
    } else o += "<p class=\"project-last\">No commits yet</p>";
    o += "</a>";
  }
  o += "</div>";
  if (!shown) o += "<p class=\"meta\">No projects are hosted here yet.</p>";
  return page("Projects", "", o);
}

std::string project_home_page(Repo& repo, const std::string& project) {
  std::string base = "/ui/p/" + url_enc(project);
  std::string o = "<h1>" + esc(project) + "</h1><p class=\"meta\">Project overview</p><div class=\"project-stats\"><span>Branch: " +
    esc(repo.branch()) + "</span><span>" + std::to_string(repo.work_ns().files.size()) + " stored files</span></div><div class=\"project-shortcuts\">";
  auto shortcut = [&](const std::string& suffix, const std::string& label, const std::string& description) {
    o += "<a class=\"project-card\" href=\"" + base + suffix + "\"><h2>" + label + "</h2><p>" + description + "</p></a>";
  };
  shortcut("/source", "Browse source", "Explore this project's folders, files and foldable blocks; search files, definitions and code.");
  shortcut("/commits", "View commits", "Browse this project's history, changes and reviews.");
  shortcut("/work", "Uncommitted changes", "Inspect changes in this project's working state.");
  shortcut("/tests", "Tests", "View test results for this project.");
  shortcut("/pending", "Owed runs", "Tests that pushes left out because they are for another environment, and where each is still to be run.");
  shortcut("/requirements", "Requirements", "What was asked of this project, who is working on it and what is implemented.");
  o += "</div>";
  if (auto head = repo.head_commit()) {
    auto latest = load_commit(repo.store(), *head);
    o += "<h2>Latest commit</h2><div class=\"card\"><a href=\"" + base + "/commit/" + *head + "\">" +
      esc(first_line(latest.message)) + "</a><p class=\"meta\">" + esc(latest.author) + " · " + esc(format_time(latest.time)) + "</p></div>";
  } else o += "<p class=\"meta\">This project has no commits yet.</p>";
  return page("Overview", project, o, "overview");
}

std::string commit_rows(Repo& repo, const std::string& project, const std::vector<Hash>& commits) {
  std::string o = "<table><tr><th>Commit</th><th>Message</th><th>Author</th><th>When</th><th>Tests</th><th>Review</th></tr>";
  for (auto& h : commits) {
    json row = commit_row(repo, h);
    o += "<tr><td class=\"h\"><a href=\"/ui/p/" + url_enc(project) + "/commit/" + h + "\">#" + row["short"].get<std::string>() +
         "</a></td><td>" + esc(first_line(row["message"])) + " <span class=\"meta\">(" + std::to_string(row["changes"].get<size_t>()) +
         " changes)</span></td><td>" + esc(row["author"]) + "</td><td class=\"meta\">" + esc(row["when"]) + "</td><td>" +
         verify_badge(row["verification"]) + "</td><td>" + review_badge(row["review"]) + "</td></tr>";
  }
  return o + "</table>";
}

std::string commits_page(const UiSite& site, Repo& repo, const std::string& project) {
  Store& s = repo.store();
  auto commits = branch_commits(repo, repo.branch(), 100);
  int waiting = 0, ai_only = 0;
  std::vector<Hash> queue;
  for (auto& h : commits) {
    auto st = review_status(s, h);
    if (!st.human_reviewed) {
      ++waiting;
      queue.push_back(h);
      if (st.ai_reviewed) ++ai_only;
    }
  }
  std::string base = "/ui/p/" + url_enc(project);
  std::string o = "<h1>Commits <span class=\"meta\">on " + esc(repo.branch()) + "</span></h1>";
  o += "<p class=\"meta\">Showing up to 100 recent commits for this project. " + std::to_string(waiting) + " not reviewed by a person" +
       (ai_only ? " (" + std::to_string(ai_only) + " AI reviewed)" : "") + ".</p>";
  o += commits.empty() ? std::string("<p class=\"meta\">No commits yet.</p>") : "<div class=\"wrap\">" + commit_rows(repo, project, commits) + "</div>";
  if (approval_queue_enabled(repo, site.where) && !queue.empty()) {
    o += "<details class=\"change\"><summary>Review queue</summary><div class=\"wrap\"><p class=\"meta\">Approval is optional; it records that someone looked.</p>";
    if (queue.size() > 20) queue.resize(20);
    o += commit_rows(repo, project, queue) + "</div></details>";
  }
  if (site.where == "hub") {
    json pushes = push_log(s, 20);
    if (!pushes.empty()) {
      o += "<details class=\"change\"><summary>Push activity</summary><div class=\"wrap\"><table><tr><th>When</th><th>Who</th><th>Branch</th><th>Commits</th><th>Reviewed by a person</th></tr>";
      for (auto& p : pushes) {
        std::string oldh = p["old"], newh = p["new"];
        int n = 0, human = 0, ai = 0;
        std::string h = newh;
        while (!h.empty() && h != oldh && n < 500) {
          ++n;
          auto st = review_status(s, h);
          if (st.human_reviewed) ++human;
          else if (st.ai_reviewed) ++ai;
          Commit c = load_commit(s, h);
          h = c.parents.empty() ? "" : c.parents[0];
        }
        std::string flag = human == n ? badge("good", "all") : human ? badge("warn", std::to_string(human) + " of " + std::to_string(n))
                           : ai == n  ? badge("ai", "AI only")
                                      : badge("muted", "none");
        o += "<tr><td class=\"meta\">" + esc(format_time(p["time"])) + "</td><td>" + esc(p["agent"]) + "</td><td>" + esc(p["branch"]) +
             "</td><td><a href=\"" + base + "/commit/" + newh + "\">#" + short_hash(newh) + "</a> (" + std::to_string(n) + ")</td><td>" +
             flag + "</td></tr>";
      }
      o += "</table></div></details>";
    }
  }
  return page("Commits", project, o, "commits");
}

std::string commit_page(const UiSite& site, Repo& repo, const std::string& project, const Hash& h, const httplib::Request& req,
                        const std::string& flash) {
  Store& s = repo.store();
  json row = commit_row(repo, h);
  Commit c = load_commit(s, h);
  Namespace now = load_namespace(s, c.ns);
  Namespace before = c.parents.empty() ? Namespace{} : load_namespace(s, load_commit(s, c.parents[0]).ns);
  auto d = diff_namespaces(s, before, now);
  std::set<std::string> names;
  for (auto& dc : d.defs)
    if (!dc.new_name.empty()) names.insert(dc.new_name);
  json tests = json::object();
  int tp = 0, tt = 0, tf = 0;
  for (auto& [q, t] : test_summaries(repo, now, &names)) {
    tests[q] = t.to_json();
    tp += t.passed, tt += t.total, tf += t.failed;
  }
  std::string base = "/ui/p/" + url_enc(project);
  std::string o = flash;
  o += "<h1>" + esc(first_line(c.message)) + "</h1>";
  if (c.message.find('\n') != std::string::npos) o += "<p>" + esc(c.message.substr(c.message.find('\n') + 1)) + "</p>";
  o += "<p class=\"meta\">#" + short_hash(h) + " by <b>" + esc(c.author) + "</b>, " + esc(format_time(c.time));
  for (auto& p : c.parents) o += " &middot; parent <a href=\"" + base + "/commit/" + p + "\">#" + short_hash(p) + "</a>";
  o += "</p><p>" + verify_badge(row["verification"]) + " " + review_badge(row["review"]) + " " +
       badge(tf ? "bad" : "muted", std::to_string(tp) + "/" + std::to_string(tt) + " tests passed on changed functions") + "</p>";
  o += "<h2>Changes</h2><p class=\"meta\">" + std::to_string(c.changes.size()) +
    " recorded change entries (definitions, files and metadata; not a count of added or removed lines).</p>" +
    changes_html(repo, project, d, tests, req.has_param("all"), base + "/commit/" + h + "?all=1", h);
  o += "<h2>Reviews</h2>" + reviews_html(s, h);
  std::string who = cookie(req, "hs_reviewer");
  if (who.empty()) who = repo.config().author;
  o += "<form class=\"review\" method=\"post\" action=\"" + base + "/commit/" + h + "/review\"><b>Your review</b> "
       "<span class=\"meta\">(recorded as a person's review; never required)</span><p>"
       "<label><input type=\"radio\" name=\"verdict\" value=\"approved\" checked> Approve</label>"
       "<label><input type=\"radio\" name=\"verdict\" value=\"changes_requested\"> Request changes</label>"
       "<label><input type=\"radio\" name=\"verdict\" value=\"comment\"> Comment</label></p>"
       "<textarea name=\"summary\" placeholder=\"What you checked, what should change (optional when approving)\"></textarea>"
       "<p>Name <input type=\"text\" name=\"reviewer\" required value=\"" + esc(who) + "\"> ";
  if (!site.review_token.empty()) o += "Review token <input type=\"password\" name=\"token\" required> ";
  o += "<button type=\"submit\">Submit review</button></p></form>";
  return page(first_line(c.message), project, o, "commits");
}

std::string work_page(Repo& repo, const std::string& project, const httplib::Request& req) {
  Store& s = repo.store();
  Namespace work = repo.work_ns();
  auto d = diff_namespaces(s, load_namespace(s, repo.head_ns_hash()), work);
  std::set<std::string> names;
  for (auto& dc : d.defs)
    if (!dc.new_name.empty()) names.insert(dc.new_name);
  json tests = json::object();
  for (auto& [q, t] : test_summaries(repo, work, &names)) tests[q] = t.to_json();
  std::string v = verification_status(repo, repo.work_ns_hash());
  std::string o = "<h1>Uncommitted changes</h1><p>" + verify_badge(v.empty() ? "not verified" : v) + "</p>";
  o += changes_html(repo, project, d, tests, req.has_param("all"), "/ui/p/" + url_enc(project) + "/work?all=1");
  return page("Uncommitted changes", project, o, "work");
}

std::string tests_page(Repo& repo, const std::string& project, const httplib::Request& req) {
  bool problems = req.has_param("problems");
  std::string prefix = req.has_param("prefix") ? req.get_param_value("prefix") : "";
  std::vector<std::pair<int, std::string>> rows;
  int funcs = 0, total = 0, passed = 0, failed = 0, missing = 0;
  auto ns = repo.work_ns();
  auto definitions = list_defs(repo, prefix);
  std::set<std::string> linked;
  for (const auto& row : definitions) {
    auto it = ns.tests.find(row.lineage);
    if (it != ns.tests.end() && !it->second.empty()) linked.insert(row.qname);
  }
  // Unlinked definitions need no object reads or suite/result queries. Keep
  // only names and ranks for pagination; build HTML/JSON for the visible rows.
  auto summaries = test_summaries(repo, ns, &linked);
  for (const auto& row : definitions) {
    ReadBudget::check();
    const auto& q = row.qname;
    if (is_test_def(row.file, q, &repo.config())) continue;
    TestSummary t;
    if (auto it = summaries.find(q); it != summaries.end()) t = it->second;
    else t.needs_tests = needs_tests(repo.config(), row.file, q, row.kind);
    if (t.total == 0 && !t.needs_tests) continue;
    ++funcs, total += t.total, passed += t.passed, failed += t.failed;
    if (t.total == 0) ++missing;
    bool ok = t.total > 0 && t.passed == t.total;
    if (problems && ok) continue;
    rows.push_back({t.failed ? 0 : t.total == 0 ? 1 : t.not_run ? 2 : 3, q});
  }
  std::stable_sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.first < b.first; });
  std::string base = "/ui/p/" + url_enc(project);
  std::string o = "<h1>Tests per function</h1><div class=\"cards\"><div class=\"card\"><div class=\"n\">" + std::to_string(funcs) +
                  "</div>functions</div><div class=\"card\"><div class=\"n\">" + std::to_string(passed) + "/" + std::to_string(total) +
                  "</div>tests passed</div><div class=\"card\"><div class=\"n\">" + std::to_string(failed) +
                  "</div>failing</div><div class=\"card\"><div class=\"n\">" + std::to_string(missing) + "</div>functions without tests</div></div>";
  o += "<p>" + std::string(problems ? "<a href=\"" + base + "/tests\">Show all</a>" : "<a href=\"" + base + "/tests?problems=1\">Only problems</a>") +
       " &middot; results count only when run on the current code and tests (hs verify)</p>";
  o += "<form method=\"get\"><label>File or function prefix <input name=\"prefix\" value=\"" + esc(prefix) + "\"></label>";
  if (problems) o += "<input type=\"hidden\" name=\"problems\" value=\"1\">";
  o += " <button>Filter</button></form>";
  const size_t page_size = 200;
  size_t offset = 0;
  if (req.has_param("offset")) {
    auto value = req.get_param_value("offset");
    if (value.empty() || value.size() > 9 || value.find_first_not_of("0123456789") != std::string::npos)
      throw std::runtime_error("invalid page offset");
    offset = std::min(rows.size(), static_cast<size_t>(std::stoull(value)));
  }
  const size_t end = std::min(rows.size(), offset + page_size);
  const std::string filter = "?prefix=" + url_enc(prefix) + (problems ? "&amp;problems=1" : "");
  o += "<p>Showing " + std::to_string(rows.empty() ? 0 : std::min(offset + 1, rows.size())) + "-" + std::to_string(end) + " of " + std::to_string(rows.size()) + " functions.";
  if (offset) o += " <a href=\"" + base + "/tests" + filter + "&amp;offset=" + std::to_string(offset > page_size ? offset - page_size : 0) + "\">Previous</a>";
  if (end < rows.size()) o += " <a href=\"" + base + "/tests" + filter + "&amp;offset=" + std::to_string(end) + "\">Next</a>";
  o += "</p><table><tr><th>Function</th><th>Result</th><th></th></tr>";
  for (size_t i = offset; i < end; ++i) {
    const auto& name = rows[i].second;
    TestSummary t;
    if (auto it = summaries.find(name); it != summaries.end()) t = it->second;
    else t.needs_tests = true;
    auto j = t.to_json(); j["name"] = name;
    o += "<tr><td>" + def_link(project, j["name"]) + "</td><td>" + tests_badge(j) + "</td><td style=\"width:30%\">" + tests_bar(j) + "</td></tr>";
  }
  return page("Tests", project, o + "</table>", "tests");
}

// What was asked of the project (ops/reqs.h), as this store holds it. Read
// only: nothing is claimed or changed from the pages.
std::string requirement_badge(const json& r) {
  std::string status = r.value("status", "");
  if (status == "implemented")
    return "<span class=\"badge good\">" + std::string(r.value("landed", false) ? "implemented" : "implemented, not landed") + "</span>";
  auto piece = [](const std::string& w) { return w == "tests" ? "tests" : w == "evaluate" ? "evaluation" : "build"; };
  if (status == "claimed")
    return "<span class=\"badge warn\">" + std::string(r.value("expires_in_seconds", 0LL) > 0 ? "in work: " : "claim lapsed: ") +
           piece(r.value("work", "")) + "</span>";
  if (status == "blocked") return "<span class=\"badge bad\">blocked</span>";
  if (status == "open")
    return "<span class=\"badge\">open: " + std::string(piece(r.value("next_work", ""))) + " next</span>" +
           (r.value("round", 1) > 1 ? " <span class=\"badge bad\">sent back " + std::to_string(r.value("round", 1) - 1) + "x</span>" : "");
  return "<span class=\"badge\">" + esc(status) + "</span>";
}

// Runs still owed (ops/owed.h): by the environment the tests are for.
std::string pending_page(Repo& repo, const std::string& project) {
  std::string base = "/ui/p/" + url_enc(project);
  json all = owed_peek(repo.store());
  std::string o = "<h1>Owed runs</h1><p class=\"meta\">A change is verified on the machine it is pushed from. The tests it "
                  "called for that are for another environment (another operating system, or something only some machines "
                  "have) were not performed there. Each is listed here until a machine it is for has run it against that "
                  "change and it passed: <code>hs pull</code>, then <code>hs verify</code>, on such a machine.</p>";
  if (all["owed"].empty()) {
    bool elsewhere = false;
    try {
      elsewhere = coordinated_by_hub(repo);
    } catch (std::exception&) {
    }
    o += elsewhere ? "<p>This store keeps none: this project's owed runs are kept by its hub. See them on the hub's pages, or with <code>hs tests pending</code>.</p>"
                   : "<p>No run is owed: every test a push called for was performed in an environment it is for.</p>";
    return page("Owed runs", project, o, "pending");
  }
  std::map<std::string, std::vector<json>> by_env;
  size_t failed = 0;
  for (auto& t : all["owed"]) by_env[t.value("env", "")].push_back(t), failed += t.value("status", "") == "failed";
  o += "<p>" + std::to_string(all["owed"].size()) + " test run(s) owed in " + std::to_string(by_env.size()) + " environment(s)" +
       (failed ? ", <span class=\"badge bad\">" + std::to_string(failed) + " failed where run</span>" : "") + ".</p>";
  for (auto& [env, tests] : by_env) {
    o += "<h2>" + esc(env) + " <span class=\"meta\">" + std::to_string(tests.size()) + " test(s)</span></h2>"
         "<table><tr><th>Test</th><th>State</th><th>Owed since</th><th>Left out by</th><th>Last run where it is for</th></tr>";
    for (auto& t : tests) {
      bool bad = t.value("status", "") == "failed";
      std::string commit = t.value("commit", ""), run;
      if (t.contains("run")) {
        std::string out = t["run"].value("output", "");
        run = "failed on " + esc(t["run"].value("machine", "")) + ", " + esc(t["run"].value("on", "")) + ", run by " +
              esc(t["run"].value("by", "")) + (out.empty() ? "" : "<div class=\"meta\">" + esc(out.substr(0, std::min<size_t>(out.find('\n'), 300))) + "</div>");
      }
      o += "<tr><td>" + esc(t.value("test", "")) + "</td><td><span class=\"badge " + std::string(bad ? "bad\">failed" : "warn\">not run yet") +
           "</span></td><td class=\"meta\">" + esc(t.value("since_on", "")) + "</td><td>" + esc(t.value("by", "")) + ", from " +
           esc(t.value("from", "")) + ", <a href=\"" + base + "/commit/" + esc(commit) + "\">#" + esc(short_hash(commit)) + "</a>" +
           (t.value("pushes", 1LL) > 1 ? " <span class=\"meta\">(" + std::to_string(t.value("pushes", 1LL)) + " pushes)</span>" : "") +
           "</td><td>" + run + "</td></tr>";
    }
    o += "</table>";
  }
  return page("Owed runs", project, o, "pending");
}

std::string requirements_page(Repo& repo, const std::string& project) {
  std::string base = "/ui/p/" + url_enc(project);
  json all = requirements_peek(repo.store());
  std::string o = "<h1>Requirements</h1><p class=\"meta\">What was asked of this project, as entries its code is built from: "
                  "recorded from a prompt, then handed out as three pieces of work - built, its tests written, and evaluated "
                  "by an agent that did neither - and implemented, with a date and a commit, when the evaluation passes.</p>";
  if (all["requirements"].empty()) {
    bool elsewhere = false;
    try {
      elsewhere = coordinated_by_hub(repo);
    } catch (std::exception&) {
    }
    o += elsewhere ? "<p>This store holds none: this project's requirements are kept by its hub. See them on the hub's pages, or with <code>hs req</code>.</p>"
                   : "<p>None recorded yet. An agent records them from what it is asked (<code>hs_requirements_record</code>, <code>hs req record</code>).</p>";
    return page("Requirements", project, o, "requirements");
  }
  o += "<p>";
  for (auto& [status, n] : all["counts"].items()) o += esc(status) + ": " + std::to_string(n.get<int>()) + " &nbsp; ";
  o += "</p><table><tr><th>Id</th><th>Requirement</th><th>State</th><th>Difficulty</th><th>Checks passed</th><th>Held by</th>"
       "<th>Built / tests / evaluated by</th><th>Implemented</th><th>Commit</th></tr>";
  for (auto& r : all["requirements"]) {
    std::string id = r.value("id", ""), commit = r.value("commit", "");
    std::string who = r.value("status", "") == "claimed" ? r.value("holder", "") : "";
    std::string made = r.value("built_by", "") + " / " + r.value("tests_by", "") + " / " + r.value("evaluated_by", "");
    if (made == " /  / ") made.clear();
    o += "<tr><td><a href=\"" + base + "/requirement/" + url_enc(id) + "\">" + esc(id) + "</a></td><td>" + esc(r.value("title", ""));
    if (r.contains("waiting_on")) {
      std::string on;
      for (auto& w : r["waiting_on"]) on += (on.empty() ? "" : ", ") + w.get<std::string>();
      o += "<div class=\"meta\">waits for " + esc(on) + "</div>";
    }
    if (r.contains("question")) o += "<div class=\"meta\">question: " + esc(r.value("question", "")) + "</div>";
    o += "</td><td>" + requirement_badge(r) + "</td><td>" + std::to_string(r.value("difficulty", 0)) + " / 5</td><td>" +
         esc(r.value("checks", "")) + "</td><td>" + esc(who) + "</td><td>" + esc(made) + "</td><td class=\"meta\">" +
         esc(r.value("implemented_on", "")) +
         "</td><td>" + (commit.empty() ? "" : "<a href=\"" + base + "/commit/" + url_enc(commit) + "\">#" + esc(commit) + "</a>") + "</td></tr>";
  }
  return page("Requirements", project, o + "</table>", "requirements");
}

std::string requirement_page(Repo& repo, const std::string& project, const std::string& id) {
  std::string base = "/ui/p/" + url_enc(project);
  json v = requirements_peek(repo.store(), id);
  if (v.contains("absent")) throw std::runtime_error("no requirement " + id);
  const json& r = v["requirement"];
  auto para = [](const std::string& text) { return "<p style=\"white-space:pre-wrap\">" + esc(text) + "</p>"; };
  std::string o = "<p class=\"meta\"><a href=\"" + base + "/requirements\">Requirements</a></p><h1>" + esc(r.value("id", "")) + " " +
                  esc(r.value("title", "")) + "</h1><p>" + esc(v.value("state", "")) + "</p><p class=\"meta\">" + esc(r.value("kind", "")) +
                  ", priority " + std::to_string(r.value("priority", 0)) + ", difficulty " + std::to_string(r.value("difficulty", 0)) +
                  " of 5: " + esc(r.value("difficulty_why", "")) + "</p>";
  if (v.contains("prompt"))
    o += "<h2>Prompt</h2><div class=\"card\"><p class=\"meta\">P-" + std::to_string(v["prompt"].value("id", 0LL)) + " from " +
         esc(v["prompt"].value("author", "")) + ", " + esc(v["prompt"].value("when", "")) + "</p>" + para(v["prompt"].value("text", "")) + "</div>";
  o += "<h2>Statement</h2>" + para(r.value("statement", "")) +
       "<h2>Checks</h2><table><tr><th></th><th>Check and its tests</th><th>The evaluator's verdict</th></tr>";
  int n = 0;
  json run = r.value("run", json::object());
  for (auto& c : r["checks"]) {
    bool met = c.value("met", false), judged = c.value("time", 0LL) != 0;
    o += "<tr><td>" + std::to_string(++n) + "</td><td>" + esc(c.value("text", ""));
    for (auto& t : c.value("tests", json::array())) {
      std::string name = t.get<std::string>(), status = run.contains(name) ? run[name].value("status", "") : "";
      o += "<div class=\"meta\">test: " + esc(name) +
           (status.empty() ? "" : " <span class=\"badge " + std::string(status == "passed" ? "good" : "bad") + "\">" + esc(status) + "</span>") + "</div>";
    }
    if (c.value("tests", json::array()).empty()) o += "<div class=\"meta\">no tests yet</div>";
    o += "</td><td>" +
         (!judged ? std::string("<span class=\"badge\">not judged</span>")
                  : "<span class=\"badge " + std::string(met ? "good\">passed" : "bad\">failed") + "</span> " +
                        esc(c.value("evidence", "")) + " <span class=\"meta\">" + esc(c.value("by", "")) + "</span>") +
         "</td></tr>";
  }
  o += "</table><h2>Brief</h2>" + para(r.value("brief", ""));
  if (!v["depends"].empty()) {
    o += "<h2>Depends on</h2><ul>";
    for (auto& d : v["depends"])
      o += "<li><a href=\"" + base + "/requirement/" + url_enc(d.value("id", "")) + "\">" + esc(d.value("id", "")) + "</a> " +
           esc(d.value("title", "")) + " " + requirement_badge(d) + "</li>";
    o += "</ul>";
  }
  if (!v["changes"].empty()) {
    o += "<h2>Changes made for it</h2><table><tr><th>Commit</th><th>By</th><th>When</th><th>Summary</th><th></th></tr>";
    for (auto& c : v["changes"]) {
      std::string commit = c.value("commit", "");
      o += "<tr><td><a href=\"" + base + "/commit/" + url_enc(commit) + "\">#" + esc(short_hash(commit)) + "</a></td><td>" +
           esc(c.value("agent", "")) + "</td><td class=\"meta\">" + esc(c.value("when", "")) + "</td><td>" + esc(c.value("summary", "")) +
           "</td><td>" + (c.value("landed", false) ? "<span class=\"badge good\">on the shared branch</span>" : "<span class=\"badge\">not landed</span>") + "</td></tr>";
    }
    o += "</table>";
  }
  o += "<h2>Scratch pad</h2><table>";
  for (auto& p : v["pad"])
    o += "<tr><td class=\"meta\" style=\"white-space:nowrap\">" + esc(p.value("when", "")) + "</td><td>" +
         (p.value("kind", "") == "trail" ? "" : "<b>" + esc(p.value("agent", "")) + "</b>") + "</td><td style=\"white-space:pre-wrap\">" +
         esc(p.value("text", "")) + "</td></tr>";
  return page(r.value("id", "") + " " + r.value("title", ""), project, o + "</table>", "requirements");
}

std::string def_page(Repo& repo, const std::string& project, const std::string& name) {
  json c = context_of(repo, name, true, false);
  std::string q = c.value("name", name);
  std::string file = q.substr(0, q.find(':'));
  std::string o = "<h1><code>" + esc(q) + "</code></h1><p class=\"meta\">" + esc(c.value("kind", "")) + " &middot; #" +
                  esc(c.value("hash", "")) + " &middot; in <a href=\"/ui/p/" + url_enc(project) + "/source?path=" + url_enc(file) +
                  "#def=" + url_enc(q) + "\">" + esc(file) + "</a></p>";
  if (c.contains("locked_by"))
    o += "<p>" + badge("warn", "locked by " + c["locked_by"].value("holder", "") + " until " + c["locked_by"].value("until", "")) + "</p>";
  // Tests: the summary first, then each test's latest result on this code.
  json t = c["tests"];
  o += "<h2>Tests " + (t.contains("results") ? tests_badge(t["results"]) : "") + "</h2>";
  if (t["tests"].empty()) o += "<p class=\"meta\">No tests linked.</p>";
  else {
    Namespace work = repo.work_ns();
    Hash suite = suite_hash(repo, work, q);
    std::set<std::string> one{q};
    auto sums = test_summaries(repo, work, &one);
    std::map<std::string, std::string> status_of;
    if (sums.count(q))
      for (auto& [tn, stt] : sums[q].results) status_of[tn] = stt;
    Stmt st(repo.store().db(), "SELECT output FROM test_result WHERE suite = ? AND test = ?");
    o += "<table><tr><th>Test</th><th>Result on this code</th></tr>";
    for (auto& x : t["tests"]) {
      std::string tn = x["name"];
      std::string status = status_of.count(tn) ? status_of[tn] : "not run";
      std::string out;
      if (status == "failed") {
        st.bind(1, suite).bind(2, tn);
        if (st.step()) out = st.text(0);
        st.reset();
      }
      o += "<tr><td>" + def_link(project, tn) + "</td><td>" + badge(status == "passed" ? "good" : status == "failed" ? "bad" : "muted", status);
      if (!out.empty()) o += "<details><summary>output</summary><pre class=\"code\">" + esc(out.substr(0, 20000)) + "</pre></details>";
      o += "</td></tr>";
    }
    o += "</table>";
  }
  o += "<h2>Code</h2><pre class=\"code\">";
  int n = 0;
  for (auto& l : text_lines(c.value("code", ""))) {
    ++n;
    o += "<span class=\"meta\">" + std::to_string(n) + (n < 10 ? "   " : n < 100 ? "  " : " ") + "</span>" + esc(l) + "\n";
  }
  o += "</pre>";
  if (!c["notes"].empty()) {
    o += "<h2>Notes</h2>";
    for (auto& nt : c["notes"])
      o += "<div class=\"rev\"><b>lines " + nt["lines"][0].dump() + "-" + nt["lines"][1].dump() + "</b> " + esc(nt.value("text", "")) +
           " <span class=\"meta\">" + esc(nt.value("author", "")) + (nt.value("stale", false) ? " (its lines were removed)" : "") + "</span></div>";
  }
  if (!c["context"].empty()) {
    o += "<h2>Context</h2>";
    for (auto& x : c["context"])
      o += "<div class=\"rev\">" + badge("muted", x.value("kind", "")) + " " + esc(x.value("text", "")) + " <span class=\"meta\">" +
           esc(x.value("author", "")) + ", " + esc(x.value("time", "")) + "</span></div>";
  }
  if (!c["callers"].empty()) {
    o += "<h2>Called by</h2><p>";
    std::set<std::string> seen;
    for (auto& x : c["callers"])
      if (seen.insert(x.value("caller", "")).second) o += def_link(project, x.value("caller", "")) + " ";
    o += "</p>";
  }
  if (c.contains("callees") && !c["callees"].empty()) {
    o += "<h2>Calls</h2><p>";
    std::set<std::string> seen;
    std::string outside;
    for (auto& x : c["callees"]) {
      std::string to = x.value("callee", "");
      if (!to.empty()) {
        if (seen.insert(to).second) o += def_link(project, to) + " ";
      } else if (seen.insert("call:" + x.value("call", "")).second) {
        outside += "<code>" + esc(x.value("call", "")) + "</code> ";
      }
    }
    o += "</p>";
    if (!outside.empty()) o += "<p class=\"meta\">Not defined in this project, or not told apart: " + outside + "</p>";
  }
  if (!c["history"].empty()) {
    o += "<h2>History</h2><table><tr><th>Commit</th><th>Change</th><th>Message</th><th>When</th></tr>";
    for (auto& hx : c["history"]) {
      std::string sh = hx.value("commit", "");
      o += "<tr><td class=\"h\"><a href=\"/ui/p/" + url_enc(project) + "/commit/" + sh + "\">#" + esc(sh) + "</a></td><td>" +
           esc(hx.value("change", "")) + "</td><td>" + esc(hx.value("message", "")) + "</td><td class=\"meta\">" + esc(hx.value("time", "")) +
           "</td></tr>";
    }
    o += "</table>";
  }
  return page(q, project, o, "source");
}

std::string commit_definition_page(Repo& repo, const std::string& project, const Hash& h,
                                   const std::string& name, bool before) {
  auto& s = repo.store();
  auto c = load_commit(s, h);
  if (before && c.parents.empty()) throw std::runtime_error("this commit has no parent");
  auto ns = load_namespace(s, before ? load_commit(s, c.parents[0]).ns : c.ns);
  auto file = name.substr(0, name.find(':'));
  for (const auto& def : flatten_file(s, ns, file)) {
    if (def.qname != name) continue;
    auto code = render_def(s, def.hash);
    std::string body = "<p><a href=\"/ui/p/" + url_enc(project) + "/commit/" + h + "\">Back to commit</a></p><h1><code>" + esc(name) +
      "</code></h1><p class=\"meta\">" + (before ? "Before" : "After") + " commit #" + short_hash(h) +
      ". Full definition, including nested definitions. Line numbers are relative to this definition.</p>";
    if (code.size() > 1024 * 1024) body += "<p>This definition exceeds the 1 MiB preview limit. Inspect it locally.</p>";
    else {
      body += "<pre class=\"code\">";
      int line = 0;
      for (const auto& text : text_lines(code)) body += "<span class=\"meta\">" + std::to_string(++line) + "  </span>" + esc(text) + "\n";
      body += "</pre>";
    }
    return page(name, project, body, "commits");
  }
  throw std::runtime_error("no definition with that name in this commit");
}

}  // namespace

std::string ui_page(const std::string& title, const std::string& project, const std::string& body, const std::string& section) {
  return page(title, project, body, section);
}
std::string html_esc(const std::string& s) { return esc(s); }
std::string url_encode(const std::string& s) { return url_enc(s); }
void ui_show_access_nav(bool on) { g_access_nav = on; }

void mount_ui(httplib::Server& srv, const UiSite& site_in) {
  auto site = std::make_shared<UiSite>(site_in);
  auto html = [](httplib::Response& res, const std::string& body, int status = 200) {
    res.status = status;
    res.set_content(body, "text/html; charset=utf-8");
  };
  // Runs a page with the store lock held and errors shown as a page.
  // project: the page's project, for a site that locks per project (lock_project).
  auto guarded = [site, html](httplib::Response& res, const std::function<std::string(const UiSite&)>& fn, bool read_only = true,
                              const std::string& project = "") {
    std::unique_lock<std::mutex> g;
    std::unique_lock<std::timed_mutex> pg;
    const bool snapshot_read = read_only && bool(site->read_open);
    if (!snapshot_read) {
      bool busy = false;
      if (site->mu) {
        g = std::unique_lock<std::mutex>(*site->mu, std::try_to_lock);
        busy = !g.owns_lock();
      } else if (site->lock_project && !project.empty()) {
        pg = site->lock_project(project);
        busy = !pg.owns_lock();
      }
      if (busy) {
        res.set_header("Retry-After", "2");
        html(res, page("Hub busy", "", "<h1>Hub busy</h1><p>Another operation is using the store. Please retry shortly.</p>"), 503);
        return;
      }
    }
    try {
      ReadBudget budget(std::chrono::milliseconds(read_only ? site->read_budget_ms : 0));
      UiSite view = *site;
      std::map<std::string, std::unique_ptr<Repo>> snapshots;
      if (snapshot_read) view.open = [&](const std::string& name) -> Repo* {
        auto it = snapshots.find(name);
        if (it == snapshots.end()) it = snapshots.emplace(name, site->read_open(name)).first;
        return it->second.get();
      };
      std::string body = fn(view);
      ReadBudget::check();
      if (!body.empty()) html(res, body);  // empty: the page set a redirect
    } catch (const ReadBudgetExceeded& e) {
      html(res, page("View too large", "", "<h1>View too large</h1><p>" + esc(e.what()) + "</p><p><a href=\"/ui\">Back to projects</a></p>"), 503);
    } catch (std::exception& e) {
      html(res, page("Error", "", "<h1>Something went wrong</h1><p>" + esc(e.what()) + "</p>"), 400);
    }
  };
  auto need_repo = [](const UiSite& view, const std::string& p) -> Repo& {
    Repo* r = view.open(p);
    if (!r) throw std::runtime_error("no project " + p);
    return *r;
  };
  const std::string P = R"(/ui/p/([A-Za-z0-9._-]+))";

  srv.Get("/ui/?", [=](const httplib::Request&, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) {
      return projects_page(view);
    });
  });
  srv.Get(P + "/?", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return project_home_page(need_repo(view, req.matches[1]), req.matches[1]); });
  });
  srv.Get(P + "/commits", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return commits_page(*site, need_repo(view, req.matches[1]), req.matches[1]); });
  });
  srv.Get(P + "/source", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return source_browser_page(need_repo(view, req.matches[1]), req.matches[1], req.get_param_value("path")); });
  });
  srv.Get(P + "/search", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) {
      return source_search_page(need_repo(view, req.matches[1]), req.matches[1], req.get_param_value("q"), req.has_param("code"));
    });
  });
  // A stored file as text (or, a binary one, as a download). Never a page: nothing in it is run.
  srv.Get(P + "/raw", [=](const httplib::Request& req, httplib::Response& res) {
    std::string text;
    bool binary = false;
    guarded(res, [&](const UiSite& view) {
      text = source_raw(need_repo(view, req.matches[1]), req.get_param_value("path"), binary);
      return std::string(" ");
    });
    if (res.status != 200 && res.status != -1 && res.status != 0) return;
    std::string path = req.get_param_value("path");
    res.set_header("X-Content-Type-Options", "nosniff");
    if (binary) res.set_header("Content-Disposition", "attachment; filename=\"" + url_enc(path.substr(path.find_last_of('/') + 1)) + "\"");
    res.set_content(text, binary ? "application/octet-stream" : "text/plain; charset=utf-8");
  });
  srv.Get(P + R"(/commit/([0-9a-z#]+))", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) {
      Repo& r = need_repo(view, req.matches[1]);
      std::string flash;
      if (req.has_param("saved"))
        flash = "<div class=\"flash good\">Review saved" + (req.get_param_value("saved") == "1" ? std::string(".") : ": " + esc(req.get_param_value("saved"))) + "</div>";
      return commit_page(*site, r, req.matches[1], resolve_commit(r, req.matches[2]), req, flash);
    });
  });
  srv.Get(P + R"(/commit/([0-9a-z#]+)/definition)", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) {
      auto& repo = need_repo(view, req.matches[1]);
      return commit_definition_page(repo, req.matches[1], resolve_commit(repo, req.matches[2]),
        req.get_param_value("name"), req.get_param_value("side") == "before");
    });
  });
  srv.Post(P + R"(/commit/([0-9a-z]+)/review)", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) {
      Repo& r = need_repo(view, req.matches[1]);
      if (!site->review_token.empty() && req.get_param_value("token") != site->review_token)
        throw std::runtime_error("wrong review token: ask the hub's owner for it");
      std::string reviewer = trim(req.get_param_value("reviewer"));
      if (reviewer.empty()) throw std::runtime_error("enter your name");
      Review rv = add_review(r, req.matches[2], req.get_param_value("verdict"), req.get_param_value("summary"), "human",
                             json::array(), reviewer);
      std::string note = site->where == "local" ? share_reviews(r) : "";
      if (site->changed) site->changed(req.matches[1]);
      res.set_header("Set-Cookie", "hs_reviewer=" + url_enc(reviewer) + "; Path=/; Max-Age=31536000; SameSite=Lax");
      res.set_redirect("/ui/p/" + url_enc(req.matches[1]) + "/commit/" + rv.commit + "?saved=" + (note.empty() ? "1" : url_enc(note)), 303);
      return std::string();
    }, false, req.matches[1]);
  });
  srv.Get(P + "/work", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return work_page(need_repo(view, req.matches[1]), req.matches[1], req); });
  });
  srv.Get(P + "/pending", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return pending_page(need_repo(view, req.matches[1]), req.matches[1]); });
  });
  srv.Get(P + "/requirements", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return requirements_page(need_repo(view, req.matches[1]), req.matches[1]); });
  });
  srv.Get(P + R"(/requirement/([^/]+))", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return requirement_page(need_repo(view, req.matches[1]), req.matches[1], req.matches[2]); });
  });
  srv.Get(P + "/tests", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return tests_page(need_repo(view, req.matches[1]), req.matches[1], req); });
  });
  srv.Get(P + "/def", [=](const httplib::Request& req, httplib::Response& res) {
    guarded(res, [&](const UiSite& view) { return def_page(need_repo(view, req.matches[1]), req.matches[1], req.get_param_value("name")); });
  });
}

}  // namespace hs
