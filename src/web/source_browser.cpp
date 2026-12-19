#include "web/source_browser.h"
#include "web/ui.h"
#include "core/read_budget.h"
#include "ops/editor.h"
#include "ops/locks.h"
#include "ops/query.h"
#include "ops/repo.h"
#include <algorithm>
#include <functional>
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
std::string base_of(const std::string& project) { return "/ui/p/" + url_encode(project); }
std::string def_href(const std::string& project, const std::string& qname) {
  return base_of(project) + "/def?name=" + url_encode(qname);
}
// A definition's place in its file's page: the page opens and scrolls to it.
std::string def_in_file_href(const std::string& project, const std::string& qname) {
  return link(project, qname.substr(0, qname.find(':'))) + "#def=" + url_encode(qname);
}
std::string lower(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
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
    out += "<li class=\"source-tree-file\" data-path=\"" + esc(lower(path)) + "\"><a href=\"" + esc(link(project, path)) + "\"" +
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
  // A compact first source line preserves signatures, indentation aside. The
  // comment lines above a definition belong to its region; the line shown is
  // the first that is not one (the signature), or the first of all if there is none.
  auto line_at = [&](size_t& begin, size_t& end) {
    while (begin < region.end && (code[begin] == ' ' || code[begin] == '\t' || code[begin] == '\r' || code[begin] == '\n')) ++begin;
    end = code.find_first_of("\r\n", begin);
    if (end == std::string::npos || end > region.end) end = region.end;
  };
  auto is_comment = [&](size_t b, size_t e) {
    std::string l = code.substr(b, e - b);
    if (l.rfind("//", 0) == 0 || l.rfind("/*", 0) == 0 || l.rfind("*", 0) == 0 || l.rfind("\"\"\"", 0) == 0) return true;
    return l.size() >= 1 && l[0] == '#' && (l.size() == 1 || l[1] == ' ' || l[1] == '!' || l[1] == '#');
  };
  size_t begin = region.begin, end = 0;
  line_at(begin, end);
  const size_t first_begin = begin, first_end = end;
  for (int skipped = 0; begin < region.end && is_comment(begin, end) && skipped < 200; ++skipped) {
    begin = end;
    line_at(begin, end);
  }
  if (begin >= region.end) begin = first_begin, end = first_end;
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
  SourceRenderer(const std::string& code, const std::string& project, const std::map<std::string, LockInfo>& locks)
      : code_(code), project_(project), locks_(locks) {}
  // The file's blocks as a nested list of links to them, for the outline.
  std::string outline(const std::vector<std::unique_ptr<Region>>& regions) {
    if (regions.empty()) return "";
    std::string out = "<ul class=\"outline-list\">";
    for (const auto& region : regions) {
      auto kind = region->metadata.value("kind", "region");
      auto label = region->metadata.value("label", "");
      if (label.empty()) label = kind;
      out += "<li data-path=\"" + esc(lower(label)) + "\"><a href=\"#region-" + std::to_string(region->index) + "\"><span class=\"outline-kind k-" +
             esc(kind) + "\">" + esc(kind.substr(0, 1)) + "</span>" + esc(label) + "</a>" + outline(region->children) + "</li>";
    }
    return out + "</ul>";
  }
  std::string render(const std::vector<std::unique_ptr<Region>>& regions, size_t begin, size_t end) {
    std::string out;
    size_t position = begin;
    for (const auto& region : regions) {
      out += text(position, region->begin);
      auto kind = region->metadata.value("kind", "region");
      auto first = region->metadata.value("start_line", 0) + 1;
      auto last = region->metadata.value("end_line", 0) + (region->metadata.value("end_character", 0) ? 1 : 0);
      last = std::max(first, last);
      auto name = region->metadata.value("name", "");
      auto target = region->metadata.value("target", "");
      std::string extra;
      if (auto held = locks_.find(target); held != locks_.end())
        extra += "<span class=\"badge warn region-lock\" title=\"Checked out until " + esc(format_time(held->second.expires)) +
                 "\">locked by " + esc(held->second.holder) + "</span>";
      // A definition has a page of its own: tests, notes, callers, history.
      if (kind != "fragment" && !name.empty())
        extra += "<a class=\"region-open\" href=\"" + esc(def_href(project_, name)) + "\" title=\"Tests, notes, callers and history of " +
                 esc(name) + "\">details</a>";
      out += "<details class=\"source-region\" id=\"region-" + std::to_string(region->index) + "\" data-name=\"" + esc(name) + "\" open>"
        "<summary><span class=\"fold-sign\" aria-hidden=\"true\"></span><code class=\"region-preview\">" + esc(preview(code_, *region)) +
        "</code><span class=\"region-kind\">" + esc(kind) + "</span>" + extra + "<span class=\"region-lines\">L" + std::to_string(first) +
        (last == first ? "" : "–" + std::to_string(last)) + "</span></summary><div class=\"region-body\">";
      out += render(region->children, region->begin, region->end);
      out += "</div></details>"; position = region->end;
    }
    return out + text(position, end);
  }
 private:
  const std::string& code_;
  const std::string& project_;
  const std::map<std::string, LockInfo>& locks_;
  size_t line_ = 1;
  std::string text(size_t begin, size_t end) {
    if (begin == end) return "";
    std::string out = "<pre class=\"source-text\">";
    while (begin < end) {
      size_t newline = code_.find('\n', begin);
      bool complete = newline != std::string::npos && newline < end;
      size_t stop = complete ? newline + 1 : end;
      // A line is numbered where it starts; text that continues one after a region is not.
      bool starts_line = begin == 0 || code_[begin - 1] == '\n';
      std::string number = std::to_string(line_);
      out += "<span class=\"source-line\"" + (starts_line ? " id=\"L" + number + "\"" : std::string()) + ">" +
        (starts_line ? "<a class=\"source-line-number\" href=\"#L" + number + "\" aria-label=\"Line " + number + "\">" + number + "</a>"
                     : std::string("<span class=\"source-line-number\" aria-hidden=\"true\"></span>")) +
        "<span class=\"source-line-code\">" + esc(code_.substr(begin, stop - begin)) + "</span></span>";
      if (complete) ++line_;
      begin = stop;
    }
    return out + "</pre>";
  }
};

const char* style = R"CSS(<style>
main{max-width:1500px}
.source-layout{display:grid;grid-template-columns:270px minmax(0,1fr);gap:20px;margin-top:14px;align-items:start}
.source-layout.with-outline{grid-template-columns:270px minmax(0,1fr) 230px}
.source-sidebar,.source-outline{border:1px solid var(--line);background:var(--card);border-radius:10px;padding:12px;position:sticky;top:120px;max-height:calc(100vh - 140px);overflow:auto}
.source-sidebar h2,.source-outline h2{font-size:14px;margin:0 0 8px}.source-tree-list,.outline-list{list-style:none;margin:0;padding-left:16px}.source-sidebar>nav>.source-tree-list,.source-outline>nav>.outline-list{padding:0}
.source-filter{width:100%;font:inherit;font-size:13px;padding:5px 8px;margin:0 0 8px;border:1px solid var(--line);border-radius:6px;background:var(--bg);color:var(--fg)}
.source-tree-list li,.outline-list li{margin:2px 0}.source-tree-list a,.outline-list a{color:var(--fg);text-decoration:none;overflow-wrap:anywhere;border-radius:4px;padding:2px 4px}
.source-tree-list a:hover,.outline-list a:hover{background:var(--soft)}.source-tree-list [aria-current=page]{background:var(--goodbg);color:var(--good);font-weight:600}
.source-tree-file{padding-left:31px}.source-folder>summary{display:flex;align-items:baseline;cursor:pointer;list-style:none}
.source-folder>summary::-webkit-details-marker,.source-region>summary::-webkit-details-marker{display:none}
.fold-sign{font:13px var(--mono);color:var(--acc);flex:0 0 28px;user-select:none}.fold-sign:before{content:'[+]'}
details[open]>.source-summary>.fold-sign:before,details[open]>summary>.fold-sign:before{content:'[-]'}
.outline-list{font-size:13px}.outline-list a{display:block;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.outline-list a.here{background:var(--goodbg);color:var(--good)}
.outline-kind{display:inline-block;width:16px;margin-right:5px;text-align:center;font:600 10px/16px var(--mono);border-radius:3px;background:var(--soft);color:var(--mut);text-transform:uppercase}
.outline-kind.k-class,.outline-kind.k-struct{background:var(--aibg);color:var(--ai)}.outline-kind.k-function,.outline-kind.k-method{background:var(--goodbg);color:var(--good)}
.source-content{min-width:0}.source-breadcrumb{display:flex;gap:8px;flex-wrap:wrap;align-items:baseline;margin:0 0 14px;font-weight:600;overflow-wrap:anywhere}
.source-toolbar{display:flex;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap;border:1px solid var(--line);background:var(--soft);padding:10px 12px;border-radius:10px 10px 0 0}
.source-toolbar p{margin:0;font-size:13px;color:var(--mut)}.source-actions{display:flex;gap:8px;align-items:center}.source-actions button,.source-actions a{font-size:12px;padding:5px 9px;border:1px solid var(--line);border-radius:6px;background:var(--card);color:var(--fg);text-decoration:none;font-weight:600}
.source-code{border:1px solid var(--line);border-top:0;border-radius:0 0 10px 10px;background:var(--card);padding:8px 0;overflow:auto}
.source-region{margin:3px 8px;border-left:2px solid var(--line)}.source-region>summary{display:flex;gap:8px;align-items:baseline;cursor:pointer;padding:5px 9px;list-style:none;background:var(--soft);min-width:0}
.source-region>summary:hover{background:var(--goodbg)}.source-region>summary:focus-visible,.source-folder>summary:focus-visible{outline:2px solid var(--acc);outline-offset:2px}
.source-region.flash>summary{background:var(--warnbg)}
.region-preview{font:13px/1.5 var(--mono);overflow:hidden;white-space:nowrap;text-overflow:ellipsis;min-width:0;flex:1}
.region-kind,.region-lines{font:11px/1.5 var(--mono);color:var(--mut);white-space:nowrap}.region-kind{border:1px solid var(--line);border-radius:4px;padding:0 5px}.region-lines{margin-left:auto}
.region-open{font-size:12px;white-space:nowrap}.region-lock{font-size:11px}
.region-body{padding:3px 0}.source-text{margin:0;font:13px/1.6 var(--mono);tab-size:4}.source-line{display:flex;min-height:1.6em;width:max-content;min-width:100%}
.source-line-number{position:sticky;left:0;text-align:right;min-width:4em;padding:0 10px 0 6px;color:var(--mut);user-select:none;background:var(--card);border-right:1px solid var(--line);text-decoration:none}
a.source-line-number:hover{color:var(--acc)}.source-line.here{background:var(--warnbg)}.source-line.here .source-line-number{background:var(--warnbg);color:var(--fg);font-weight:700}
.source-line-code{white-space:pre;padding:0 12px}.source-empty{padding:28px 18px;color:var(--mut);margin:0}.source-dir-table{width:100%;border:1px solid var(--line);border-radius:10px;background:var(--card)}
.source-dir-table td.n{width:130px;color:var(--mut);font-size:13px;white-space:nowrap}.source-heading{display:flex;justify-content:space-between;gap:12px;align-items:center;flex-wrap:wrap}.source-heading p{color:var(--mut);margin:0;font-size:13px}
.source-search{display:flex;gap:6px;align-items:center}.source-search input[type=search]{font:inherit;font-size:14px;padding:5px 9px;width:260px;max-width:60vw;border:1px solid var(--line);border-radius:6px;background:var(--card);color:var(--fg)}
.source-search button{padding:5px 12px;font-size:14px}.source-search label{font-size:13px;color:var(--mut);white-space:nowrap}
.tk-c{color:var(--mut);font-style:italic}.tk-s{color:var(--warn)}.tk-k{color:var(--ai);font-weight:600}.tk-n{color:var(--bad)}
.hit-list{list-style:none;padding:0;margin:8px 0}.hit-list li{padding:7px 10px;border-bottom:1px solid var(--line)}.hit-list li:hover{background:var(--soft)}
.hit-list code{font:13px var(--mono)}.hit-list .where{color:var(--mut);font-size:13px;margin-left:8px}.hit-list pre{margin:3px 0 0;font:12px/1.5 var(--mono);white-space:pre-wrap;overflow-wrap:anywhere;color:var(--mut)}
.hit-list mark{background:var(--warnbg);color:var(--fg);border-radius:3px}.keys{color:var(--mut);font-size:12px;margin:8px 0 0}
kbd{font:11px var(--mono);border:1px solid var(--line);border-bottom-width:2px;border-radius:4px;padding:0 4px;background:var(--card)}
@media(max-width:1100px){.source-layout.with-outline{grid-template-columns:270px minmax(0,1fr)}.source-outline{display:none}}
@media(max-width:760px){.source-layout,.source-layout.with-outline{grid-template-columns:minmax(0,1fr)}.source-sidebar{position:static;max-height:240px}.region-kind{display:none}.source-region{margin-left:4px;margin-right:3px}.source-region>summary{padding-left:5px;gap:4px}.region-lines{font-size:10px}}
</style>)CSS";
const char* script = R"JS(<script>
(() => {
  const source = document.querySelector('.source-code');
  // Expand and collapse every block.
  document.querySelectorAll('[data-fold]').forEach(button => {
    button.addEventListener('click', () => {
      source.querySelectorAll('details.source-region').forEach(region => { region.open = button.dataset.fold === 'expand'; });
    });
  });
  // Narrow a list (the file tree, the outline) to what contains the typed text.
  document.querySelectorAll('input[data-filter]').forEach(input => {
    const list = document.querySelector(input.dataset.filter);
    if (!list) return;
    const folders = [...list.querySelectorAll('details')], initial = folders.map(d => d.open);
    input.addEventListener('input', () => {
      const words = input.value.toLowerCase().split(/\s+/).filter(Boolean);
      list.querySelectorAll('li[data-path]').forEach(item => {
        const own = words.every(w => item.dataset.path.includes(w));
        const inside = own || [...item.querySelectorAll('li[data-path]')].some(c => words.every(w => c.dataset.path.includes(w)));
        item.hidden = words.length > 0 && !inside;
      });
      folders.forEach((d, i) => {
        if (!words.length) { d.open = initial[i]; d.parentElement.hidden = false; return; }
        const any = [...d.querySelectorAll('li[data-path]')].some(c => !c.hidden);
        d.open = any; d.parentElement.hidden = !any;
      });
    });
    input.addEventListener('keydown', e => {
      if (e.key !== 'Enter') return;
      const first = [...list.querySelectorAll('li[data-path]')].find(i => !i.hidden && !i.querySelector('li[data-path]'));
      const link = first && first.querySelector('a');
      if (link) location.href = link.href;
    });
  });
  // "/" goes to the file filter, "s" to the search box.
  document.addEventListener('keydown', e => {
    if (e.target.matches('input, textarea, select') || e.ctrlKey || e.metaKey || e.altKey) return;
    const to = e.key === '/' ? document.querySelector('.source-sidebar input[data-filter]')
             : e.key === 's' ? document.querySelector('.source-search input[type=search]') : null;
    if (to) { e.preventDefault(); to.focus(); to.select(); }
  });
  if (!source) return;
  const reveal = element => {
    for (let p = element.parentElement; p; p = p.parentElement) if (p.tagName === 'DETAILS') p.open = true;
    element.scrollIntoView({block: 'center'});
  };
  // #L120 marks and shows a line; #def=<name> and #region-<n> open and show a block.
  const follow = () => {
    document.querySelectorAll('.source-line.here').forEach(l => l.classList.remove('here'));
    const hash = decodeURIComponent(location.hash.slice(1));
    if (!hash) return;
    let target = null, block = false;
    if (hash.startsWith('def=')) {
      const name = hash.slice(4);
      target = [...source.querySelectorAll('details.source-region')].find(r => r.dataset.name === name);
      block = true;
    } else {
      target = document.getElementById(hash);
      block = !!target && target.classList.contains('source-region');
    }
    if (!target || !source.contains(target)) return;
    if (block) {
      target.open = true; reveal(target);
      target.classList.add('flash'); setTimeout(() => target.classList.remove('flash'), 1600);
    } else {
      target.classList.add('here'); reveal(target);
    }
  };
  window.addEventListener('hashchange', follow);
  follow();
  // The outline shows which block is on screen.
  const links = new Map([...document.querySelectorAll('.source-outline a')].map(a => [a.getAttribute('href').slice(1), a]));
  if (links.size && 'IntersectionObserver' in window) {
    const seen = new IntersectionObserver(entries => {
      entries.forEach(entry => {
        const link = links.get(entry.target.parentElement.id);
        if (link) link.classList.toggle('here', entry.isIntersecting);
      });
    }, {rootMargin: '-120px 0px -50% 0px'});
    source.querySelectorAll('details.source-region > summary').forEach(s => seen.observe(s));
  }
  // Light colouring of comments, strings, numbers and keywords, one line at a time.
  const language = source.dataset.language || '';
  const sets = {
    python: 'and as assert async await break class continue def del elif else except finally for from global if import in is lambda None nonlocal not or pass raise return True False try while with yield self',
    gdscript: 'and as assert await break class class_name const continue elif else enum extends for func if in is match not null or pass return self signal static super true false var while void',
    cpp: 'auto bool break case catch char class const constexpr continue default delete do double else enum explicit extern false float for friend if inline int long namespace new noexcept nullptr operator override private protected public return short signed sizeof static struct switch template this throw true try typedef typename union unsigned using virtual void volatile while',
    js: 'async await break case catch class const continue default delete do else export extends false finally for function if import in instanceof let new null of return static super switch this throw true try typeof undefined var void while yield'
  };
  const words = sets[language];
  const lines = source.querySelectorAll('.source-line-code');
  if (words && lines.length <= 6000) {
    const hash = language === 'python' || language === 'gdscript';
    const comment = hash ? '#[^\\n]*' : '//[^\\n]*|/\\*.*?\\*/';
    const token = new RegExp('(' + comment + ')|("(?:[^"\\\\\\n]|\\\\.)*"|\'(?:[^\'\\\\\\n]|\\\\.)*\')|\\b(' + words.split(' ').join('|') + ')\\b|\\b(\\d[\\w.]*)\\b', 'g');
    const escape = text => text.replace(/[&<>]/g, c => ({'&': '&amp;', '<': '&lt;', '>': '&gt;'}[c]));
    lines.forEach(line => {
      const text = line.textContent;
      if (text.length > 2000) return;
      let html = '', last = 0;
      for (const m of text.matchAll(token)) {
        const kind = m[1] !== undefined ? 'c' : m[2] !== undefined ? 's' : m[3] !== undefined ? 'k' : 'n';
        html += escape(text.slice(last, m.index)) + '<span class="tk-' + kind + '">' + escape(m[0]) + '</span>';
        last = m.index + m[0].length;
      }
      if (last) line.innerHTML = html + escape(text.slice(last));
    });
  }
})();
</script>)JS";

std::string highlight_language(const std::string& path, const std::string& stored) {
  if (stored == "python" || stored == "gdscript" || stored == "cpp") return stored;
  std::string ext = lower(path.substr(path.find_last_of('.') == std::string::npos ? path.size() : path.find_last_of('.') + 1));
  if (ext == "py") return "python";
  if (ext == "gd") return "gdscript";
  if (ext == "c" || ext == "h" || ext == "cc" || ext == "cpp" || ext == "hpp" || ext == "cxx" || ext == "java" || ext == "cs") return "cpp";
  if (ext == "js" || ext == "ts" || ext == "mjs" || ext == "jsx" || ext == "tsx") return "js";
  return "";
}

std::string search_form(const std::string& project, const std::string& query, bool in_code) {
  return "<form class=\"source-search\" action=\"" + esc(base_of(project)) + "/search\" method=\"get\" role=\"search\">"
         "<input type=\"search\" name=\"q\" value=\"" + esc(query) + "\" placeholder=\"Find a file or a definition\" aria-label=\"Find a file or a definition\">"
         "<label><input type=\"checkbox\" name=\"code\" value=\"1\"" + (in_code ? " checked" : "") + "> in code too</label>"
         "<button>Search</button></form>";
}

Folder file_tree(const Namespace& ns) {
  Folder root;
  for (const auto& [name, entry] : ns.files) { validate_path(name); insert_file(root, name); }
  return root;
}

std::string sidebar(const Folder& root, const std::string& selected, const std::string& project) {
  return "<aside class=\"source-sidebar\"><h2>Files</h2><input class=\"source-filter\" type=\"search\" data-filter=\"#source-tree\" "
         "placeholder=\"Filter files\" aria-label=\"Filter files\"><nav id=\"source-tree\" aria-label=\"Project files\">" +
         tree_html(root, "", selected, project) + "</nav><p class=\"keys\"><kbd>/</kbd> filter files · <kbd>s</kbd> search</p></aside>";
}
}

std::string source_browser_page(Repo& repo, const std::string& project, const std::string& path) {
  validate_path(path);
  const auto ns = repo.work_ns(); Folder root = file_tree(ns);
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
  std::string content, outline, language;
  if (!file) {
    if (folder->files.empty() && folder->folders.empty()) content += "<p class=\"source-empty\">This project has no stored files yet.</p>";
    else {
      // How many definitions each file here holds, and how many files each folder.
      std::map<std::string, int> definitions;
      auto prefix = path.empty() ? std::string() : path + "/";
      for (const auto& row : list_defs(repo, prefix))
        if (row.file.find('/', prefix.size()) == std::string::npos) ++definitions[row.file];
      std::function<size_t(const Folder&)> count = [&](const Folder& f) {
        size_t n = f.files.size();
        for (const auto& [name, child] : f.folders) n += count(child);
        return n;
      };
      content += "<table class=\"source-dir-table\"><thead><tr><th scope=\"col\">Name</th><th scope=\"col\">Type</th><th scope=\"col\">Holds</th></tr></thead><tbody>";
      auto row = [&](const std::string& name, const std::string& target, const std::string& type, const std::string& holds) {
        content += "<tr><td><a href=\"" + esc(link(project, target)) + "\">" + esc(name) + "</a></td><td class=\"n\">" + type +
                   "</td><td class=\"n\">" + holds + "</td></tr>";
      };
      if (!path.empty()) row("..", path.find_last_of('/') == std::string::npos ? "" : path.substr(0, path.find_last_of('/')), "Parent", "");
      for (const auto& [name, child] : folder->folders) {
        size_t files = count(child);
        row(name + "/", prefix + name, "Folder", std::to_string(files) + (files == 1 ? " file" : " files"));
      }
      for (const auto& [name, target] : folder->files) {
        const auto& entry = ns.files.at(target);
        int n = definitions.count(target) ? definitions[target] : 0;
        row(name, target, entry.kind == "blob" ? "File" : "Source file",
            entry.kind == "blob" ? "" : std::to_string(n) + (n == 1 ? " definition" : " definitions"));
      }
      content += "</tbody></table>";
    }
  } else {
    auto document = editor_document(repo, path);
    std::string code = document["code"];
    bool binary = document["binary"];
    size_t count = document["regions"].size();
    size_t line_count = code.empty() ? 0 : (size_t)std::count(code.begin(), code.end(), '\n') + (code.back() == '\n' ? 0 : 1);
    language = highlight_language(path, document.value("language", ""));
    content += "<div class=\"source-toolbar\"><p>" + (binary ? std::string("Binary file") :
      std::to_string(count) + " foldable regions · " + std::to_string(line_count) + " lines · " + std::to_string(code.size()) + " bytes") + "</p>"
      "<div class=\"source-actions\">";
    if (!binary && count && code.size() <= 1024 * 1024)
      content += "<button type=\"button\" data-fold=\"expand\">Expand all</button>"
                 "<button type=\"button\" data-fold=\"collapse\">Collapse all</button>";
    content += "<a href=\"" + esc(base_of(project) + "/raw?path=" + url_encode(path)) + "\">" + (binary ? "Download" : "Raw") + "</a></div></div>"
               "<div class=\"source-code\" data-language=\"" + esc(language) + "\">";
    if (binary) content += "<p class=\"source-empty\">Binary files do not have a text preview.</p>";
    else if (code.size() > 1024 * 1024) content += "<p class=\"source-empty\">This file exceeds the 1 MiB preview limit. Use Raw, or a local clone, to view it.</p>";
    else if (code.empty()) content += "<p class=\"source-empty\">This file is empty.</p>";
    else {
      auto regions = region_tree(document["regions"], code.size());
      // Who has which block checked out, where that is known.
      std::map<std::string, LockInfo> locks;
      try {
        for (auto& l : list_locks(repo)) locks[l.target] = l;
      } catch (...) {
      }
      SourceRenderer renderer(code, project, locks);
      content += renderer.render(regions, 0, code.size());
      if (count)
        outline = "<aside class=\"source-outline\"><h2>In this file</h2><input class=\"source-filter\" type=\"search\" "
                  "data-filter=\"#source-outline\" placeholder=\"Filter blocks\" aria-label=\"Filter blocks\">"
                  "<nav id=\"source-outline\" aria-label=\"Blocks of this file\">" + renderer.outline(regions) + "</nav></aside>";
    }
    content += "</div>";
  }
  std::string body = std::string(style) + "<div class=\"source-heading\"><h1>Source</h1>" + search_form(project, "", false) + "<p>" + esc(repo.branch()) +
    " · " + std::to_string(ns.files.size()) + " stored files · Read-only</p></div>"
    "<div class=\"source-layout" + (outline.empty() ? "" : " with-outline") + "\">" + sidebar(root, path, project) +
    "<section class=\"source-content\" aria-label=\"Source contents\">" + breadcrumbs(project, path) + content + "</section>" + outline + "</div>";
  body += script;
  return ui_page((path.empty() ? std::string("Source") : path + " · Source"), project, body, "source");
}

std::string source_search_page(Repo& repo, const std::string& project, const std::string& query_in, bool in_code) {
  std::string query = trim(query_in).substr(0, 200);
  const auto ns = repo.work_ns();
  Folder root = file_tree(ns);
  std::string needle = lower(query);
  auto marked = [&](const std::string& text) {
    std::string out, low = lower(text);
    size_t from = 0;
    for (size_t p; !needle.empty() && (p = low.find(needle, from)) != std::string::npos; from = p + needle.size())
      out += esc(text.substr(from, p - from)) + "<mark>" + esc(text.substr(p, needle.size())) + "</mark>";
    return out + esc(text.substr(from));
  };
  std::string content;
  if (query.empty()) {
    content = "<p class=\"meta\">Type part of a file name, or words from a definition's name, signature or description. "
              "Tick <b>in code too</b> to look through the text of every stored file as well.</p>";
  } else {
    // Files by path.
    std::vector<std::string> files;
    for (const auto& [name, entry] : ns.files)
      if (lower(name).find(needle) != std::string::npos) files.push_back(name);
    std::stable_sort(files.begin(), files.end(), [&](const std::string& a, const std::string& b) {
      auto base = [&](const std::string& s) { return lower(s.substr(s.find_last_of('/') == std::string::npos ? 0 : s.find_last_of('/') + 1)); };
      bool x = base(a).find(needle) != std::string::npos, y = base(b).find(needle) != std::string::npos;
      return x != y ? x : a.size() < b.size();
    });
    content += "<h2>Files <span class=\"meta\">" + std::to_string(files.size()) + "</span></h2>";
    if (files.empty()) content += "<p class=\"meta\">No file path has this text.</p>";
    else {
      content += "<ul class=\"hit-list\">";
      for (size_t i = 0; i < files.size() && i < 60; ++i)
        content += "<li><a href=\"" + esc(link(project, files[i])) + "\"><code>" + marked(files[i]) + "</code></a></li>";
      content += "</ul>";
      if (files.size() > 60) content += "<p class=\"meta\">The first 60 of " + std::to_string(files.size()) + ".</p>";
    }
    // Definitions by name, signature and description.
    json defs = find(repo, query, 80);
    content += "<h2>Definitions <span class=\"meta\">" + std::to_string(defs.size()) + (defs.size() == 80 ? "+" : "") + "</span></h2>";
    if (defs.empty()) content += "<p class=\"meta\">No definition's name, signature or description has these words.</p>";
    else {
      content += "<ul class=\"hit-list\">";
      for (auto& d : defs) {
        std::string name = d.value("name", "");
        content += "<li><a href=\"" + esc(def_in_file_href(project, name)) + "\"><code>" + esc(name) + "</code></a><span class=\"where\">" +
                   esc(d.value("kind", "")) + (d.contains("lines") ? " · " + std::to_string(d.value("lines", 0)) + " lines" : "") +
                   " · <a href=\"" + esc(def_href(project, name)) + "\">details</a></span>";
        if (!d.value("signature", "").empty()) content += "<pre>" + esc(d.value("signature", "")) + "</pre>";
        content += "</li>";
      }
      content += "</ul>";
    }
    if (in_code) {
      // Every stored text file, line by line, for as long as the page's time allows.
      size_t hits = 0, searched = 0;
      bool cut = false, out_of_time = false;
      std::string list;
      try {
        for (const auto& [name, entry] : ns.files) {
          if (hits >= 200) { cut = true; break; }
          ReadBudget::check();
          json document = editor_document(repo, name);
          ++searched;
          if (document["binary"].get<bool>()) continue;
          const std::string code = document["code"];
          if (code.size() > 1024 * 1024) continue;
          std::string low = lower(code);
          size_t shown_in_file = 0;
          for (size_t p = low.find(needle); p != std::string::npos && hits < 200; p = low.find(needle, p)) {
            size_t begin = code.rfind('\n', p), end = code.find('\n', p);
            begin = begin == std::string::npos ? 0 : begin + 1;
            if (end == std::string::npos) end = code.size();
            size_t line = (size_t)std::count(code.begin(), code.begin() + (std::ptrdiff_t)begin, '\n') + 1;
            std::string text = code.substr(begin, end - begin);
            if (!text.empty() && text.back() == '\r') text.pop_back();
            if (text.size() > 300) text = text.substr(0, 300);
            ++hits;
            if (++shown_in_file <= 8)
              list += "<li><a href=\"" + esc(link(project, name)) + "#L" + std::to_string(line) + "\"><code>" + esc(name) + ":" +
                      std::to_string(line) + "</code></a><pre>" + marked(text) + "</pre></li>";
            p = end;
          }
          if (shown_in_file > 8)
            list += "<li class=\"meta\">" + std::to_string(shown_in_file - 8) + " more in <a href=\"" + esc(link(project, name)) + "\"><code>" +
                    esc(name) + "</code></a></li>";
        }
      } catch (const ReadBudgetExceeded&) {
        out_of_time = true;
      }
      content += "<h2>In code <span class=\"meta\">" + std::to_string(hits) + (cut ? "+" : "") + "</span></h2>";
      if (out_of_time)
        content += "<p class=\"flash warn\">This project is too large to look through in one page: " + std::to_string(searched) + " of " +
                   std::to_string(ns.files.size()) + " files were searched. Search a clone locally for the rest (hs find, or a rendered tree).</p>";
      if (list.empty()) content += "<p class=\"meta\">No line of code has this text.</p>";
      else content += "<ul class=\"hit-list\">" + list + "</ul>";
      if (cut) content += "<p class=\"meta\">Stopped at 200 lines. Add more of the text to narrow it down.</p>";
    }
  }
  std::string body = std::string(style) + "<div class=\"source-heading\"><h1>Search</h1>" + search_form(project, query, in_code) + "<p>" +
    esc(repo.branch()) + " · " + std::to_string(ns.files.size()) + " stored files</p></div><div class=\"source-layout\">" +
    sidebar(root, "", project) + "<section class=\"source-content\" aria-label=\"Search results\">" + content + "</section></div>";
  body += script;
  return ui_page(query.empty() ? std::string("Search") : query + " · Search", project, body, "source");
}

std::string source_raw(Repo& repo, const std::string& path, bool& binary) {
  validate_path(path);
  if (path.empty()) throw std::runtime_error("Choose a stored file.");
  auto document = editor_document(repo, path);
  binary = document["binary"].get<bool>();
  if (!binary) return document["code"].get<std::string>();
  // A binary file is stored as it is.
  const auto ns = repo.work_ns();
  return repo.store().must_get(ns.files.at(path).hash).body;
}
}  // namespace hs
