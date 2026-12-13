#include "web/source_browser.h"
#include "web/ui.h"
#include "ops/editor.h"
#include "ops/repo.h"
#include <algorithm>
#include <map>
#include <memory>
#include <stdexcept>

namespace hs {
namespace {
using json = nlohmann::json;
std::string esc(const std::string& s) { return html_esc(s); }
std::string link(const std::string& project, const std::string& path) {
  return "/ui/p/" + url_encode(project) + "/source" + (path.empty() ? "" : "?path=" + url_encode(path));
}
void validate_path(const std::string& path) {
  if (path.empty()) return;
  if (path.front() == '/' || path.back() == '/' || path.find('\\') != std::string::npos || path.find(':') != std::string::npos)
    throw std::runtime_error("Choose a project-relative file or folder.");
  size_t start = 0;
  for (size_t i = 0; i <= path.size(); ++i) {
    if (i < path.size() && static_cast<unsigned char>(path[i]) < 32) throw std::runtime_error("Invalid source path.");
    if (i != path.size() && path[i] != '/') continue;
    auto part = path.substr(start, i - start);
    if (part.empty() || part == "." || part == ".." || part == ".hs" || part == ".git")
      throw std::runtime_error("Choose a stored project file or folder.");
    start = i + 1;
  }
}
struct Folder {
  std::map<std::string, Folder> folders;
  std::map<std::string, std::string> files; // filename -> full path
};
void insert_file(Folder& root, const std::string& path) {
  auto* folder = &root; size_t start = 0;
  for (;;) {
    auto slash = path.find('/', start);
    if (slash == std::string::npos) { folder->files[path.substr(start)] = path; return; }
    folder = &folder->folders[path.substr(start, slash - start)]; start = slash + 1;
  }
}
std::string tree_html(const Folder& folder, const std::string& prefix, const std::string& selected,
                      const std::string& project) {
  std::string out = "<ul class=\"source-tree-list\">";
  for (const auto& [name, child] : folder.folders) {
    auto path = prefix + name;
    bool active = selected == path || selected.compare(0, path.size() + 1, path + "/") == 0;
    out += "<li><details class=\"source-folder\"" + std::string(active ? " open" : "") + "><summary>"
      "<span class=\"fold-sign\" aria-hidden=\"true\"></span><a href=\"" + esc(link(project, path)) + "\"" +
      (selected == path ? " aria-current=\"page\"" : "") + ">" + esc(name) + "/</a></summary>" +
      tree_html(child, path + "/", selected, project) + "</details></li>";
  }
  for (const auto& [name, path] : folder.files)
    out += "<li class=\"source-tree-file\"><a href=\"" + esc(link(project, path)) + "\"" +
      (selected == path ? " aria-current=\"page\"" : "") + ">" + esc(name) + "</a></li>";
  return out + "</ul>";
}
std::string breadcrumbs(const std::string& project, const std::string& path) {
  std::string out = "<nav class=\"source-breadcrumb\" aria-label=\"Source path\"><a href=\"" +
      esc(link(project, "")) + "\">" + esc(project) + "</a>";
  size_t start = 0;
  while (start < path.size()) {
    auto slash = path.find('/', start); bool last = slash == std::string::npos;
    auto end = last ? path.size() : slash;
    out += "<span aria-hidden=\"true\">/</span>";
    if (last) out += "<span aria-current=\"page\">" + esc(path.substr(start)) + "</span>";
    else out += "<a href=\"" + esc(link(project, path.substr(0, end))) + "\">" + esc(path.substr(start, end - start)) + "</a>";
    start = end + 1;
  }
  return out + "</nav>";
}
struct Region {
  size_t begin, end, index;
  json metadata;
  std::vector<std::unique_ptr<Region>> children;
};
std::vector<std::unique_ptr<Region>> region_tree(const json& regions, size_t size) {
  std::vector<std::unique_ptr<Region>> roots; std::vector<Region*> stack;
  size_t index = 0;
  for (const auto& metadata : regions) {
    size_t begin = metadata.at("start_byte"), end = metadata.at("end_byte");
    if (begin > end || end > size) throw std::runtime_error("Stored region boundaries are invalid.");
    while (!stack.empty() && (begin >= stack.back()->end || end > stack.back()->end)) stack.pop_back();
    auto& siblings = stack.empty() ? roots : stack.back()->children;
    if ((!stack.empty() && begin < stack.back()->begin) || (!siblings.empty() && begin < siblings.back()->end))
      throw std::runtime_error("Stored regions overlap unexpectedly.");
    auto region = std::make_unique<Region>(Region{begin, end, ++index, metadata, {}});
    auto* current = region.get(); siblings.push_back(std::move(region)); stack.push_back(current);
  }
  return roots;
}
std::string preview(const std::string& code, const Region& region) {
  // A compact first nonblank source line preserves signatures, indentation aside.
  size_t begin = region.begin;
  while (begin < region.end && (code[begin] == ' ' || code[begin] == '\t' || code[begin] == '\r' || code[begin] == '\n')) ++begin;
  size_t end = code.find_first_of("\r\n", begin);
  if (end == std::string::npos || end > region.end) end = region.end;
  std::string text = code.substr(begin, end - begin);
  if (text.empty()) text = region.metadata.value("label", "Empty region");
  // Cut at a UTF-8 boundary. Full source is always retained in the expanded view.
  if (text.size() > 180) {
    size_t stop = 180;
    while (stop && (static_cast<unsigned char>(text[stop]) & 0xc0) == 0x80) --stop;
    text.resize(stop); text += " …";
  }
  return text;
}
class SourceRenderer {
 public:
  explicit SourceRenderer(const std::string& code) : code_(code) {}
  std::string render(const std::vector<std::unique_ptr<Region>>& regions, size_t begin, size_t end) {
    std::string out;
    size_t position = begin;
    for (const auto& region : regions) {
      out += text(position, region->begin);
      auto kind = region->metadata.value("kind", "region");
      auto first = region->metadata.value("start_line", 0) + 1;
      auto last = region->metadata.value("end_line", 0) + (region->metadata.value("end_character", 0) ? 1 : 0);
      last = std::max(first, last);
      out += "<details class=\"source-region\" id=\"region-" + std::to_string(region->index) + "\" open>"
        "<summary><span class=\"fold-sign\" aria-hidden=\"true\"></span><code class=\"region-preview\">" + esc(preview(code_, *region)) +
        "</code><span class=\"region-kind\">" + esc(kind) + "</span><span class=\"region-lines\">L" + std::to_string(first) +
        (last == first ? "" : "–" + std::to_string(last)) + "</span></summary><div class=\"region-body\">";
      out += render(region->children, region->begin, region->end);
      out += "</div></details>"; position = region->end;
    }
    return out + text(position, end);
  }
 private:
  const std::string& code_;
  size_t line_ = 1;
  std::string text(size_t begin, size_t end) {
    if (begin == end) return "";
    std::string out = "<pre class=\"source-text\">";
    while (begin < end) {
      size_t newline = code_.find('\n', begin);
      bool complete = newline != std::string::npos && newline < end;
      size_t stop = complete ? newline + 1 : end;
      out += "<span class=\"source-line\"><span class=\"source-line-number\" aria-hidden=\"true\">" + std::to_string(line_) +
        "</span><span class=\"source-line-code\">" + esc(code_.substr(begin, stop - begin)) + "</span></span>";
      if (complete) ++line_;
      begin = stop;
    }
    return out + "</pre>";
  }
};

const char* style = R"CSS(<style>
.source-layout{display:grid;grid-template-columns:260px minmax(0,1fr);gap:20px;margin-top:18px;align-items:start}
.source-sidebar{border:1px solid var(--line);background:var(--card);border-radius:10px;padding:12px;position:sticky;top:120px;max-height:calc(100vh - 150px);overflow:auto}
.source-sidebar h2{font-size:14px;margin:0 0 10px}.source-tree-list{list-style:none;margin:0;padding-left:16px}.source-sidebar>nav>.source-tree-list{padding:0}
.source-tree-list li{margin:2px 0}.source-tree-list a{color:var(--fg);text-decoration:none;overflow-wrap:anywhere;border-radius:4px;padding:2px 4px}
.source-tree-list a:hover{background:var(--soft)}.source-tree-list [aria-current=page]{background:var(--goodbg);color:var(--good);font-weight:600}
.source-tree-file{padding-left:31px}.source-folder>summary{display:flex;align-items:baseline;cursor:pointer;list-style:none}
.source-folder>summary::-webkit-details-marker,.source-region>summary::-webkit-details-marker{display:none}
.fold-sign{font:13px var(--mono);color:var(--acc);flex:0 0 28px;user-select:none}.fold-sign:before{content:'[+]'}
details[open]>.source-summary>.fold-sign:before,details[open]>summary>.fold-sign:before{content:'[-]'}
.source-content{min-width:0}.source-breadcrumb{display:flex;gap:8px;flex-wrap:wrap;align-items:baseline;margin:0 0 14px;font-weight:600;overflow-wrap:anywhere}
.source-toolbar{display:flex;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap;border:1px solid var(--line);background:var(--soft);padding:10px 12px;border-radius:10px 10px 0 0}
.source-toolbar p{margin:0;font-size:13px;color:var(--mut)}.source-actions{display:flex;gap:8px}.source-actions button{font-size:12px;padding:5px 9px;border:1px solid var(--line);background:var(--card);color:var(--fg)}
.source-code{border:1px solid var(--line);border-top:0;border-radius:0 0 10px 10px;background:var(--card);padding:8px 0;overflow:auto}
.source-region{margin:3px 8px;border-left:2px solid var(--line)}.source-region>summary{display:flex;gap:8px;align-items:baseline;cursor:pointer;padding:5px 9px;list-style:none;background:var(--soft);min-width:0}
.source-region>summary:hover{background:var(--goodbg)}.source-region>summary:focus-visible,.source-folder>summary:focus-visible{outline:2px solid var(--acc);outline-offset:2px}
.region-preview{font:13px/1.5 var(--mono);overflow:hidden;white-space:nowrap;text-overflow:ellipsis;min-width:0;flex:1}
.region-kind,.region-lines{font:11px/1.5 var(--mono);color:var(--mut);white-space:nowrap}.region-kind{border:1px solid var(--line);border-radius:4px;padding:0 5px}.region-lines{margin-left:auto}
.region-body{padding:3px 0}.source-text{margin:0;font:13px/1.6 var(--mono);tab-size:4}.source-line{display:flex;min-height:1.6em;width:max-content;min-width:100%}
.source-line-number{position:sticky;left:0;text-align:right;min-width:4em;padding:0 10px 0 6px;color:var(--mut);user-select:none;background:var(--card);border-right:1px solid var(--line)}
.source-line-code{white-space:pre;padding:0 12px}.source-empty{padding:28px 18px;color:var(--mut);margin:0}.source-dir-table{width:100%;border:1px solid var(--line);border-radius:10px;background:var(--card)}
.source-dir-table td:last-child{width:90px;color:var(--mut);font-size:13px}.source-heading{display:flex;justify-content:space-between;gap:12px;align-items:center;flex-wrap:wrap}.source-heading p{color:var(--mut);margin:0;font-size:13px}
@media(max-width:760px){.source-layout{grid-template-columns:minmax(0,1fr)}.source-sidebar{position:static;max-height:240px}.region-kind{display:none}.source-region{margin-left:4px;margin-right:3px}.source-region>summary{padding-left:5px;gap:4px}.region-lines{font-size:10px}}
</style>)CSS";
const char* script = R"JS(<script>
(() => {
  const source = document.querySelector('.source-code');
  if (!source) return;
  document.querySelectorAll('[data-fold]').forEach(button => {
    button.addEventListener('click', () => {
      source.querySelectorAll('details.source-region').forEach(region => { region.open = button.dataset.fold === 'expand'; });
    });
  });
})();
</script>)JS";
}

std::string source_browser_page(Repo& repo, const std::string& project, const std::string& path) {
  validate_path(path);
  const auto ns = repo.work_ns(); Folder root;
  for (const auto& [name, entry] : ns.files) { validate_path(name); insert_file(root, name); }
  bool file = ns.files.count(path) != 0;
  const Folder* folder = &root;
  if (!file && !path.empty()) {
    size_t start = 0;
    while (start < path.size()) {
      auto end = path.find('/', start); if (end == std::string::npos) end = path.size();
      auto child = folder->folders.find(path.substr(start, end - start));
      if (child == folder->folders.end()) throw std::runtime_error("No stored file or folder at this path.");
      folder = &child->second; start = end + 1;
    }
  }
  std::string body = std::string(style) + "<div class=\"source-heading\"><h1>Source</h1><p>" + esc(repo.branch()) +
    " · " + std::to_string(ns.files.size()) + " stored files · Read-only</p></div>"
    "<div class=\"source-layout\"><aside class=\"source-sidebar\"><h2>Files</h2><nav aria-label=\"Project files\">" +
    tree_html(root, "", path, project) + "</nav></aside><section class=\"source-content\" aria-label=\"Source contents\">" + breadcrumbs(project, path);
  if (!file) {
    if (folder->files.empty() && folder->folders.empty()) body += "<p class=\"source-empty\">This project has no stored files yet.</p>";
    else {
      body += "<table class=\"source-dir-table\"><thead><tr><th scope=\"col\">Name</th><th scope=\"col\">Type</th></tr></thead><tbody>";
      auto row = [&](const std::string& name, const std::string& target, const std::string& type) {
        body += "<tr><td><a href=\"" + esc(link(project, target)) + "\">" + esc(name) + "</a></td><td>" + type + "</td></tr>";
      };
      if (!path.empty()) row("..", path.find_last_of('/') == std::string::npos ? "" : path.substr(0, path.find_last_of('/')), "Parent");
      auto prefix = path.empty() ? "" : path + "/";
      for (const auto& [name, child] : folder->folders) row(name + "/", prefix + name, "Folder");
      for (const auto& [name, target] : folder->files) row(name, target, "File");
      body += "</tbody></table>";
    }
  } else {
    auto document = editor_document(repo, path);
    std::string code = document["code"];
    bool binary = document["binary"];
    size_t count = document["regions"].size();
    body += "<div class=\"source-toolbar\"><p>" + (binary ? std::string("Binary file") :
      std::to_string(count) + " foldable regions · " + std::to_string(code.size()) + " bytes") + "</p>";
    if (!binary && count && code.size() <= 1024 * 1024)
      body += "<div class=\"source-actions\"><button type=\"button\" data-fold=\"expand\">Expand all</button>"
              "<button type=\"button\" data-fold=\"collapse\">Collapse all</button></div>";
    body += "</div><div class=\"source-code\">";
    if (binary) body += "<p class=\"source-empty\">Binary files do not have a text preview.</p>";
    else if (code.size() > 1024 * 1024) body += "<p class=\"source-empty\">This file exceeds the 1 MiB preview limit. Use a local clone to view it.</p>";
    else if (code.empty()) body += "<p class=\"source-empty\">This file is empty.</p>";
    else {
      auto regions = region_tree(document["regions"], code.size());
      body += SourceRenderer(code).render(regions, 0, code.size());
    }
    body += "</div>";
  }
  body += "</section></div>"; body += script;
  return ui_page((path.empty() ? std::string("Source") : path + " · Source"), project, body, "source");
}
}  // namespace hs
