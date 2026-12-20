#include "web/help.h"

#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <set>

#include "core/util.h"
#include "core/version.h"
#include "hub/dist.h"
#include "mcp/server.h"
#include "ops/usage.h"
#include "web/ui.h"

namespace hs {

using json = nlohmann::json;

namespace {

std::string esc(const std::string& s) { return html_esc(s); }

std::string lower(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

// "WORKING-STATE.md" -> "working-state"
std::string slug_of_file(const std::string& name) {
  std::string s = name;
  size_t slash = s.find_last_of('/');
  if (slash != std::string::npos) s = s.substr(slash + 1);
  if (ends_with(lower(s), ".md")) s = s.substr(0, s.size() - 3);
  return lower(s);
}

// A heading's text as an id: "Locks and keys" -> "locks-and-keys".
std::string slug_of_heading(const std::string& text) {
  std::string out;
  for (unsigned char c : text) {
    if (std::isalnum(c)) out += (char)std::tolower(c);
    else if ((c == ' ' || c == '-' || c == '_') && !out.empty() && out.back() != '-') out += '-';
    else if (c >= 0x80) out += (char)c;
  }
  while (!out.empty() && out.back() == '-') out.pop_back();
  return out.empty() ? "section" : out;
}

// ---- Markdown ----------------------------------------------------------------

// Where a link in a document leads. "" = nowhere a browser can follow (a path
// into the source tree): the text is shown without a link.
std::string link_target(const std::string& url) {
  if (starts_with(url, "http://") || starts_with(url, "https://") || starts_with(url, "mailto:") || starts_with(url, "/"))
    return url;
  if (starts_with(url, "#")) return url;
  std::string path = url, frag;
  size_t hash = path.find('#');
  if (hash != std::string::npos) frag = path.substr(hash), path = path.substr(0, hash);
  if (ends_with(lower(path), ".md")) return "/ui/help/" + slug_of_file(path) + frag;
  if (ends_with(lower(path), ".html")) return "/ui/help/site/" + path.substr(path.find_last_of('/') + 1) + frag;
  return "";
}

std::string inline_html(const std::string& s);

// The text between two markers at s[i], or npos.
size_t closing(const std::string& s, size_t from, const std::string& mark) {
  size_t p = s.find(mark, from);
  while (p != std::string::npos && p > 0 && s[p - 1] == '\\') p = s.find(mark, p + 1);
  return p;
}

bool word_char(char c) { return std::isalnum((unsigned char)c) || (unsigned char)c >= 0x80; }

std::string inline_html(const std::string& s) {
  std::string out;
  size_t i = 0, n = s.size();
  auto plain = [&](char c) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out += c;
    }
  };
  while (i < n) {
    char c = s[i];
    if (c == '\\' && i + 1 < n && std::ispunct((unsigned char)s[i + 1])) {
      plain(s[i + 1]);
      i += 2;
      continue;
    }
    if (c == '`') {
      size_t ticks = 1;
      while (i + ticks < n && s[i + ticks] == '`') ++ticks;
      std::string mark(ticks, '`');
      size_t end = s.find(mark, i + ticks);
      if (end != std::string::npos) {
        std::string code = s.substr(i + ticks, end - i - ticks);
        if (code.size() > 1 && code.front() == ' ' && code.back() == ' ') code = code.substr(1, code.size() - 2);
        out += "<code>" + esc(code) + "</code>";
        i = end + ticks;
        continue;
      }
    }
    if (c == '!' && i + 1 < n && s[i + 1] == '[') {  // an image: shown as a link to it
      ++i;
      continue;
    }
    if (c == '[') {
      size_t close = closing(s, i + 1, "]");
      if (close != std::string::npos && close + 1 < n && s[close + 1] == '(') {
        size_t end = s.find(')', close + 2);
        if (end != std::string::npos) {
          std::string text = s.substr(i + 1, close - i - 1), url = trim(s.substr(close + 2, end - close - 2));
          size_t space = url.find(' ');
          if (space != std::string::npos) url = url.substr(0, space);  // a title after the address
          std::string to = link_target(url);
          if (to.empty()) out += inline_html(text);
          else out += "<a href=\"" + esc(to) + "\">" + inline_html(text) + "</a>";
          i = end + 1;
          continue;
        }
      }
    }
    if (c == '<' && (s.compare(i + 1, 7, "http://") == 0 || s.compare(i + 1, 8, "https://") == 0)) {
      size_t end = s.find('>', i);
      if (end != std::string::npos) {
        std::string url = s.substr(i + 1, end - i - 1);
        out += "<a href=\"" + esc(url) + "\">" + esc(url) + "</a>";
        i = end + 1;
        continue;
      }
    }
    if ((s.compare(i, 7, "http://") == 0 || s.compare(i, 8, "https://") == 0) && (i == 0 || !word_char(s[i - 1]))) {
      size_t end = i;
      while (end < n && !std::isspace((unsigned char)s[end]) && s[end] != '<' && s[end] != '"' && s[end] != '`') ++end;
      while (end > i && (s[end - 1] == '.' || s[end - 1] == ',' || s[end - 1] == ')' || s[end - 1] == ';' || s[end - 1] == ':')) --end;
      std::string url = s.substr(i, end - i);
      out += "<a href=\"" + esc(url) + "\">" + esc(url) + "</a>";
      i = end;
      continue;
    }
    if ((c == '*' || c == '_') && i + 1 < n && s[i + 1] == c) {
      std::string mark(2, c);
      size_t end = closing(s, i + 2, mark);
      if (end != std::string::npos && end > i + 2) {
        out += "<strong>" + inline_html(s.substr(i + 2, end - i - 2)) + "</strong>";
        i = end + 2;
        continue;
      }
    }
    if ((c == '*' || c == '_') && i + 1 < n && !std::isspace((unsigned char)s[i + 1]) && (i == 0 || !word_char(s[i - 1]))) {
      size_t end = closing(s, i + 1, std::string(1, c));
      // Not inside a word (snake_case names), and not across a space before the closing mark.
      while (end != std::string::npos && ((end + 1 < n && word_char(s[end + 1])) || std::isspace((unsigned char)s[end - 1])))
        end = closing(s, end + 1, std::string(1, c));
      if (end != std::string::npos && end > i + 1) {
        out += "<em>" + inline_html(s.substr(i + 1, end - i - 1)) + "</em>";
        i = end + 1;
        continue;
      }
    }
    plain(c);
    ++i;
  }
  return out;
}

size_t indent_of(const std::string& line) {
  size_t n = 0;
  for (char c : line) {
    if (c == ' ') ++n;
    else if (c == '\t') n += 4;
    else break;
  }
  return n;
}

bool blank(const std::string& line) { return line.find_first_not_of(" \t\r") == std::string::npos; }

// A list item's marker: its length including the space after it (0 = not an item).
size_t list_marker(const std::string& line, bool* ordered = nullptr) {
  size_t i = line.find_first_not_of(' ');
  if (i == std::string::npos) return 0;
  size_t start = i;
  if (line[i] == '-' || line[i] == '*' || line[i] == '+') {
    if (i + 1 < line.size() && line[i + 1] == ' ') {
      if (ordered) *ordered = false;
      return i + 2 - start;
    }
    return 0;
  }
  while (i < line.size() && std::isdigit((unsigned char)line[i])) ++i;
  if (i > start && i - start <= 9 && i + 1 < line.size() && (line[i] == '.' || line[i] == ')') && line[i + 1] == ' ') {
    if (ordered) *ordered = true;
    return i + 2 - start;
  }
  return 0;
}

bool is_rule(const std::string& line) {
  std::string t = trim(line);
  if (t.size() < 3) return false;
  char c = t[0];
  if (c != '-' && c != '*' && c != '_') return false;
  size_t count = 0;
  for (char x : t) {
    if (x == c) ++count;
    else if (x != ' ') return false;
  }
  return count >= 3;
}

bool is_fence(const std::string& line, std::string* mark = nullptr) {
  size_t first = line.find_first_not_of(' ');
  if (first == std::string::npos) return false;
  std::string t = line.substr(first);
  if (starts_with(t, "```") || starts_with(t, "~~~")) {
    if (mark) *mark = t.substr(0, 3);
    return true;
  }
  return false;
}

std::vector<std::string> table_cells(const std::string& line) {
  std::string t = trim(line);
  if (!t.empty() && t.front() == '|') t = t.substr(1);
  if (!t.empty() && t.back() == '|' && (t.size() < 2 || t[t.size() - 2] != '\\')) t.pop_back();
  std::vector<std::string> cells;
  std::string cell;
  bool code = false;
  for (size_t i = 0; i < t.size(); ++i) {
    if (t[i] == '`') code = !code;
    if (t[i] == '\\' && i + 1 < t.size() && t[i + 1] == '|') {
      cell += '|';
      ++i;
    } else if (t[i] == '|' && !code) {
      cells.push_back(trim(cell));
      cell.clear();
    } else {
      cell += t[i];
    }
  }
  cells.push_back(trim(cell));
  return cells;
}

bool is_table_rule(const std::string& line) {
  std::string t = trim(line);
  if (t.find('-') == std::string::npos || t.find('|') == std::string::npos) return false;
  return t.find_first_not_of("|-: ") == std::string::npos;
}

struct Renderer {
  std::vector<HelpHeading>* headings = nullptr;
  std::map<std::string, int> ids;

  std::string blocks(const std::vector<std::string>& lines, bool tight = false) {
    std::string out;
    size_t i = 0, n = lines.size();
    while (i < n) {
      const std::string& line = lines[i];
      if (blank(line)) {
        ++i;
        continue;
      }
      std::string fence;
      if (is_fence(line, &fence)) {
        std::string code;
        size_t strip = indent_of(line);
        ++i;
        while (i < n && !(is_fence(lines[i]) && starts_with(trim(lines[i]), fence))) {
          std::string l = lines[i++];
          size_t cut = std::min(strip, l.find_first_not_of(' ') == std::string::npos ? l.size() : l.find_first_not_of(' '));
          code += l.substr(cut) + "\n";
        }
        if (i < n) ++i;
        out += "<pre class=\"code\"><code>" + esc(code) + "</code></pre>\n";
        continue;
      }
      if (indent_of(line) >= 4 && !list_marker(line)) {  // an indented code block
        std::string code;
        while (i < n && (blank(lines[i]) || indent_of(lines[i]) >= 4)) {
          const std::string& l = lines[i++];
          code += (blank(l) ? std::string() : l.substr(l[0] == '\t' ? 1 : 4)) + "\n";
        }
        while (code.size() > 1 && code[code.size() - 2] == '\n') code.pop_back();
        out += "<pre class=\"code\"><code>" + esc(code) + "</code></pre>\n";
        continue;
      }
      size_t hashes = line.find_first_not_of('#');
      if (line[0] == '#' && hashes != std::string::npos && hashes <= 6 && line[hashes] == ' ') {
        std::string text = trim(line.substr(hashes));
        while (!text.empty() && text.back() == '#') text.pop_back();
        text = trim(text);
        std::string plain_text;
        bool code = false;
        for (char c : text)
          if (c == '`') code = !code;
          else plain_text += c;
        std::string id = slug_of_heading(plain_text);
        int seen = ids[id]++;
        if (seen) id += "-" + std::to_string(seen);
        if (headings) headings->push_back({(int)hashes, id, plain_text});
        std::string h = "h" + std::to_string(hashes);
        out += "<" + h + " id=\"" + esc(id) + "\">" + inline_html(text) + "<a class=\"anchor\" href=\"#" + esc(id) +
               "\" aria-label=\"Link to this section\">#</a></" + h + ">\n";
        ++i;
        continue;
      }
      if (is_rule(line) && !list_marker(line)) {
        out += "<hr>\n";
        ++i;
        continue;
      }
      if (line.find('|') != std::string::npos && i + 1 < n && is_table_rule(lines[i + 1])) {
        auto head = table_cells(line);
        out += "<div class=\"wrap\"><table><thead><tr>";
        for (auto& c : head) out += "<th>" + inline_html(c) + "</th>";
        out += "</tr></thead><tbody>\n";
        i += 2;
        while (i < n && !blank(lines[i]) && lines[i].find('|') != std::string::npos) {
          auto cells = table_cells(lines[i++]);
          out += "<tr>";
          for (size_t c = 0; c < head.size(); ++c) out += "<td>" + (c < cells.size() ? inline_html(cells[c]) : "") + "</td>";
          out += "</tr>\n";
        }
        out += "</tbody></table></div>\n";
        continue;
      }
      if (trim(line)[0] == '>') {
        std::vector<std::string> inner;
        while (i < n && !blank(lines[i]) && (trim(lines[i])[0] == '>' || !inner.empty())) {
          std::string t = lines[i].substr(lines[i].find_first_not_of(' '));
          if (t[0] == '>') t = t.substr(t.size() > 1 && t[1] == ' ' ? 2 : 1);
          inner.push_back(t);
          ++i;
        }
        out += "<blockquote>" + blocks(inner) + "</blockquote>\n";
        continue;
      }
      bool ordered = false;
      if (list_marker(line, &ordered)) {
        size_t base = indent_of(line);
        out += ordered ? "<ol>\n" : "<ul>\n";
        bool loose = false;
        std::vector<std::vector<std::string>> items;
        while (i < n) {
          bool item_ordered = false;
          size_t marker = list_marker(lines[i], &item_ordered);
          if (!marker || indent_of(lines[i]) != base || item_ordered != ordered) break;
          size_t content = base + marker;
          std::vector<std::string> item{lines[i].substr(std::min(lines[i].size(), content))};
          ++i;
          while (i < n) {
            if (blank(lines[i])) {
              // A blank line stays in the item only when what follows is still indented into it.
              size_t j = i;
              while (j < n && blank(lines[j])) ++j;
              if (j < n && indent_of(lines[j]) >= content) {
                loose = loose || !list_marker(lines[j]);
                item.push_back("");
                i = j;
                continue;
              }
              break;
            }
            size_t ind = indent_of(lines[i]);
            if (ind <= base && list_marker(lines[i])) break;          // the next item, or an outer list's
            if (ind < content && (list_marker(lines[i]) || lines[i][0] == '#' || is_fence(lines[i]))) break;
            item.push_back(ind >= content ? lines[i].substr(content) : lines[i].substr(lines[i].find_first_not_of(' ')));
            ++i;
          }
          items.push_back(std::move(item));
          // Blank lines between items do not end the list.
          size_t j = i;
          while (j < n && blank(lines[j])) ++j;
          if (j < n && j > i && list_marker(lines[j]) && indent_of(lines[j]) == base) i = j;
        }
        for (auto& item : items) out += "<li>" + blocks(item, !loose) + "</li>\n";
        out += ordered ? "</ol>\n" : "</ul>\n";
        continue;
      }
      // A paragraph: up to a blank line or the start of another kind of block.
      std::string text;
      while (i < n && !blank(lines[i])) {
        const std::string& l = lines[i];
        if (!text.empty() && (is_fence(l) || (l[0] == '#' && l.find("# ") != std::string::npos && l.find_first_not_of('#') <= 6 &&
                                              l[l.find_first_not_of('#')] == ' ') ||
                              list_marker(l) || is_rule(l) || trim(l)[0] == '>' ||
                              (l.find('|') != std::string::npos && i + 1 < n && is_table_rule(lines[i + 1]))))
          break;
        std::string t = trim(l);
        bool hard_break = l.size() >= 2 && l[l.size() - 1] == ' ' && l[l.size() - 2] == ' ';
        text += (text.empty() ? "" : " ") + t;
        if (hard_break) text += "\x01";
        ++i;
      }
      std::string html = inline_html(text);
      for (size_t p = 0; (p = html.find('\x01', p)) != std::string::npos;) html.replace(p, 1, "<br>");
      out += tight ? html + "\n" : "<p>" + html + "</p>\n";
    }
    return out;
  }
};

std::vector<std::string> lines_of(const std::string& text) {
  std::vector<std::string> lines;
  size_t i = 0;
  while (i <= text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string::npos) eol = text.size();
    std::string l = text.substr(i, eol - i);
    if (!l.empty() && l.back() == '\r') l.pop_back();
    lines.push_back(std::move(l));
    i = eol + 1;
  }
  return lines;
}

// ---- the documents -----------------------------------------------------------

struct DocInfo {
  const char* slug;
  const char* title;
  const char* about;
  const char* group;
};
// The documents this build knows by name, in reading order. Others in docs/
// are listed after them under their first heading.
const DocInfo kDocs[] = {
    {"manual", "How hashstash works", "The whole system for people: what it stores, how agents and people work with it, the hub, publishing, the pages, the editor extension and the file explorer.", "Start here"},
    {"install", "Install and update", "Windows, macOS and Linux: installing the client and the hub, keeping a hub running, handing clients out from a hub, checking for updates.", "Start here"},
    {"workflow", "Workflow guide", "The work loop step by step: clone, lock, edit, test, verify, commit, push, and how agents wait for each other.", "Start here"},
    {"requirements", "Requirements: building from what was asked", "Recording a prompt as requirements with checks, a brief and a difficulty; agents asking for work, keeping a claim open, the scratch pad, finishing; refusing changes that belong to no requirement; running agents unattended.", "Start here"},
    {"explorer", "Browse a store as files", "Opening a project's store in Explorer or Finder and moving through it like a folder.", "Start here"},
    {"design", "Design", "How it is built: the object model, the store, sync, locks, the hub, publishing.", "How it is built"},
    {"working-state", "The working state as rows", "Requirements and design of row storage: blocks, placement, moves, migration.", "How it is built"},
    {"mcp-batch-import", "Importing files over MCP", "Bringing many files in through the MCP tools in one step.", "How it is built"},
    {"explorer-portable-stores", "Store navigation and portability: requirements", "The requirements behind browsing a store as files, and what is still open.", "How it is built"},
};

struct Doc {
  std::string slug, file, title, about, group, text;
};

const std::vector<Doc>& docs() {
  static const std::vector<Doc> all = [] {
    std::vector<Doc> out;
    std::map<std::string, const EmbeddedDoc*> by_slug;
    for (auto& e : embedded_docs())
      if (ends_with(lower(e.name), ".md")) by_slug[slug_of_file(e.name)] = &e;
    auto add = [&](const std::string& slug, const std::string& title, const std::string& about, const std::string& group) {
      auto it = by_slug.find(slug);
      if (it == by_slug.end()) return;
      Doc d{slug, it->second->name, title, about, group, std::string(it->second->data, it->second->size)};
      if (d.title.empty()) {
        for (auto& l : lines_of(d.text))
          if (starts_with(l, "# ")) {
            d.title = trim(l.substr(2));
            break;
          }
        if (d.title.empty()) d.title = d.file;
      }
      out.push_back(std::move(d));
      by_slug.erase(it);
    };
    for (auto& k : kDocs) add(k.slug, k.title, k.about, k.group);
    std::vector<std::string> rest;
    for (auto& [slug, e] : by_slug) rest.push_back(slug);
    for (auto& slug : rest) add(slug, "", "", "More");
    return out;
  }();
  return all;
}

const Doc* find_doc(const std::string& slug) {
  for (auto& d : docs())
    if (d.slug == slug) return &d;
  return nullptr;
}

const char* kHelpCss = R"CSS(<style>
.help-layout{display:grid;grid-template-columns:250px minmax(0,1fr);gap:28px;align-items:start;margin-top:10px}
.help-side{position:sticky;top:64px;max-height:calc(100vh - 84px);overflow:auto;font-size:14px;border:1px solid var(--line);background:var(--card);border-radius:10px;padding:12px 14px}
.help-side h2{font-size:12px;text-transform:uppercase;letter-spacing:.07em;color:var(--mut);margin:14px 0 6px}.help-side h2:first-child{margin-top:0}
.help-side ul{list-style:none;margin:0;padding:0}.help-side li{margin:1px 0}.help-side a{display:block;padding:3px 6px;border-radius:5px;color:var(--fg);text-decoration:none;overflow-wrap:anywhere}
.help-side a:hover{background:var(--soft)}.help-side a[aria-current=page]{background:var(--goodbg);color:var(--good);font-weight:600}
.help-side .toc a{color:var(--mut);font-size:13px}.help-side .toc .l3 a{padding-left:18px}
.help-search{display:flex;gap:6px;margin:0 0 4px}.help-search input{flex:1;min-width:0;font:inherit;padding:5px 8px;border:1px solid var(--line);border-radius:6px;background:var(--bg);color:var(--fg)}
.help-search button{padding:5px 10px}
.doc{max-width:860px;min-width:0;line-height:1.6}.doc h1{font-size:28px;margin:4px 0 14px}.doc h2{font-size:21px;margin:34px 0 10px;padding-top:10px;border-top:1px solid var(--line)}
.doc h3{font-size:17px;margin:24px 0 8px}.doc h4{font-size:15px;margin:18px 0 6px}.doc p{margin:10px 0}.doc li{margin:4px 0}.doc ul,.doc ol{padding-left:24px}
.doc code{font:13px/1.5 var(--mono);background:var(--soft);padding:1px 5px;border-radius:4px}.doc pre.code{line-height:1.5}.doc pre.code code{background:none;padding:0}
.doc table{margin:12px 0;font-size:14px}.doc blockquote{margin:12px 0;padding:2px 14px;border-left:4px solid var(--acc);background:var(--soft);border-radius:0 8px 8px 0}
.doc hr{border:0;border-top:1px solid var(--line);margin:24px 0}.doc .anchor{margin-left:8px;color:var(--mut);text-decoration:none;visibility:hidden;font-weight:400}
.doc h1:hover .anchor,.doc h2:hover .anchor,.doc h3:hover .anchor,.doc h4:hover .anchor{visibility:visible}.doc :target{scroll-margin-top:70px}
.doc h2[id],.doc h3[id],.doc h4[id]{scroll-margin-top:70px}.doc-source{color:var(--mut);font-size:13px;margin:0 0 6px}
.help-cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(260px,1fr));gap:14px;margin:10px 0 6px}
.help-cards a{display:block;background:var(--card);border:1px solid var(--line);border-radius:10px;padding:14px 16px;color:var(--fg);text-decoration:none}
.help-cards a:hover{border-color:var(--acc);background:var(--soft)}.help-cards b{display:block;color:var(--acc);font-size:16px;margin-bottom:4px}.help-cards span{font-size:14px;color:var(--mut)}
.hit{margin:14px 0}.hit a{font-weight:600}.hit p{margin:3px 0;color:var(--mut);font-size:14px}.hit mark{background:var(--warnbg);color:var(--fg);padding:0 2px;border-radius:3px}
.tool{border:1px solid var(--line);border-radius:10px;background:var(--card);margin:10px 0;padding:10px 14px}.tool h3{margin:0 0 4px;font:600 15px var(--mono)}
.tool p{margin:4px 0}.tool table{font-size:13px;margin:6px 0 0}.tool td:first-child{font-family:var(--mono);white-space:nowrap}
.copy{font:13px/1.5 var(--mono);background:var(--card);border:1px solid var(--line);border-radius:8px;padding:8px 10px;overflow-x:auto;white-space:pre}
@media(max-width:860px){.help-layout{grid-template-columns:minmax(0,1fr)}.help-side{position:static;max-height:none}}
</style>)CSS";

std::string side_nav(const std::string& current, const std::vector<HelpHeading>* toc, bool has_downloads, const std::string& query = "") {
  std::string o = "<aside class=\"help-side\"><form class=\"help-search\" action=\"/ui/help/search\" method=\"get\" role=\"search\">"
                  "<input type=\"search\" name=\"q\" placeholder=\"Search the help\" aria-label=\"Search the help\" value=\"" + esc(query) +
                  "\"><button>Go</button></form>";
  auto item = [&](const std::string& slug, const std::string& title) {
    o += "<li><a href=\"/ui/help/" + slug + "\"" + (slug == current ? " aria-current=\"page\"" : "") + ">" + esc(title) + "</a></li>";
  };
  std::string group;
  for (auto& d : docs()) {
    if (d.group != group) {
      if (!group.empty()) o += "</ul>";
      group = d.group;
      o += "<h2>" + esc(group) + "</h2><ul>";
    }
    item(d.slug, d.title);
  }
  if (!group.empty()) o += "</ul>";
  o += "<h2>Reference</h2><ul>";
  item("commands", "Commands: hs and hshub");
  item("tools", "MCP tools");
  if (has_downloads) item("downloads", "Client downloads");
  o += "</ul>";
  if (toc && toc->size() > 1) {
    o += "<h2>On this page</h2><ul class=\"toc\">";
    for (auto& h : *toc)
      if (h.level == 2 || h.level == 3)
        o += "<li class=\"l" + std::to_string(h.level) + "\"><a href=\"#" + esc(h.id) + "\">" + esc(h.text) + "</a></li>";
    o += "</ul>";
  }
  return o + "</aside>";
}

std::string help_page(const std::string& title, const std::string& current, const std::string& content,
                      const std::vector<HelpHeading>* toc, bool has_downloads, const std::string& query = "") {
  return ui_page(title + " · Help", "",
                 std::string(kHelpCss) + "<div class=\"help-layout\">" + side_nav(current, toc, has_downloads, query) +
                     "<article class=\"doc\">" + content + "</article></div>",
                 "help");
}

std::string index_page(bool has_downloads) {
  std::string o = "<h1>Help</h1><p>Everything written about hashstash, as it is in this version (" + esc(build_info().version) +
                  ", build " + esc(build_info().build) + "). New here? Read <a href=\"/ui/help/manual\">How hashstash works</a> first.</p>";
  std::string group;
  for (auto& d : docs()) {
    if (d.group != group) {
      if (!group.empty()) o += "</div>";
      group = d.group;
      o += "<h2>" + esc(group) + "</h2><div class=\"help-cards\">";
    }
    o += "<a href=\"/ui/help/" + d.slug + "\"><b>" + esc(d.title) + "</b><span>" + esc(d.about) + "</span></a>";
  }
  if (!group.empty()) o += "</div>";
  o += "<h2>Reference</h2><div class=\"help-cards\">"
       "<a href=\"/ui/help/commands\"><b>Commands</b><span>Every command of hs (the client) and hshub (the hub), as their own help prints them.</span></a>"
       "<a href=\"/ui/help/tools\"><b>MCP tools</b><span>The tools agents call, with their parameters, taken from the tool list of this version.</span></a>";
  if (has_downloads)
    o += "<a href=\"/ui/help/downloads\"><b>Client downloads</b><span>The client programs this hub hands out and the commands that install them.</span></a>";
  o += "</div>";
  return help_page("Help", "", o, nullptr, has_downloads);
}

std::string doc_page(const Doc& d, bool has_downloads) {
  std::vector<HelpHeading> toc;
  Renderer r;
  r.headings = &toc;
  std::string html = r.blocks(lines_of(d.text));
  return help_page(d.title, d.slug, "<p class=\"doc-source\">docs/" + esc(d.file) + "</p>" + html, &toc, has_downloads);
}

std::string commands_page(bool has_downloads) {
  std::string o = "<h1>Commands</h1><p>The two programs and everything they do, exactly as <code>hs help</code> and "
                  "<code>hshub help</code> print it in this version.</p>"
                  "<h2 id=\"hs\">hs: the client</h2><pre class=\"code\"><code>" + esc(hs_usage()) + "</code></pre>"
                  "<h2 id=\"hshub\">hshub: the hub</h2><pre class=\"code\"><code>" + esc(hshub_usage()) + "</code></pre>";
  std::vector<HelpHeading> toc = {{1, "", "Commands"}, {2, "hs", "hs: the client"}, {2, "hshub", "hshub: the hub"}};
  return help_page("Commands", "commands", o, &toc, has_downloads);
}

std::string tools_page(bool has_downloads) {
  json tools = McpServer::tool_list();
  std::string o = "<h1>MCP tools</h1><p>What agents call: " + std::to_string(tools.size()) +
                  " tools, served by <code>hs mcp</code> for a local store and by the hub at <code>/mcp/&lt;project&gt;</code> for "
                  "its working state. This list is the tool list of this version itself. "
                  "<a href=\"/ui/help/workflow\">The workflow guide</a> says how they fit together.</p>";
  for (auto& t : tools) {
    std::string name = t.value("name", "");
    o += "<div class=\"tool\" id=\"" + esc(name) + "\"><h3>" + esc(name) + "</h3><p>" + esc(t.value("description", "")) + "</p>";
    json props = t.value("/inputSchema/properties"_json_pointer, json::object());
    std::set<std::string> required;
    for (auto& r : t.value("/inputSchema/required"_json_pointer, json::array())) required.insert(r.get<std::string>());
    if (!props.empty()) {
      o += "<table><tr><th>Parameter</th><th>Type</th><th>What it is</th></tr>";
      for (auto& [key, p] : props.items()) {
        std::string type = p.value("type", "");
        if (type == "array" && p.contains("items")) type = p["items"].value("type", "") + " list";
        o += "<tr><td>" + esc(key) + (required.count(key) ? " <span class=\"badge warn\">required</span>" : "") + "</td><td>" +
             esc(type) + "</td><td>" + esc(p.value("description", "")) + "</td></tr>";
      }
      o += "</table>";
    }
    o += "</div>";
  }
  return help_page("MCP tools", "tools", o, nullptr, has_downloads);
}

std::string downloads_page(Distribution& dist, const std::string& hub_url) {
  json v = dist.version(hub_url);
  std::string o = "<h1>Client downloads</h1><p>This hub is <b>hshub " + esc(v.value("version", "")) + "</b> (build " +
                  esc(v.value("build", "")) + ", " + esc(v.value("platform", "")) + "). It hands out the client programs to the machines "
                  "that work with it, so a client always comes from the hub it talks to. After a hub upgrade, each client asks "
                  "whether a newer one is here (<code>hs version --check</code>) and runs the install command again. Nothing "
                  "updates by itself. <a href=\"/ui/help/install\">Install and update</a> has the details.</p>"
                  "<h2 id=\"install\">Install the client</h2><p>macOS and Linux (to <code>/opt/hashstash/bin</code>, put on the PATH):</p>"
                  "<div class=\"copy\">" + esc(v["install"].value("macos", "")) + "</div>"
                  "<p>Windows (to <code>%LOCALAPPDATA%\\Programs\\hashstash\\bin</code>, added to your PATH):</p>"
                  "<div class=\"copy\">" + esc(v["install"].value("windows", "")) + "</div>"
                  "<p>Then: <code>hs clone " + esc(hub_url) + "/&lt;project&gt; &lt;folder&gt;</code></p>"
                  "<h2 id=\"files\">Files</h2>";
  if (v["downloads"].empty()) o += "<p class=\"meta\">Nothing is handed out yet.</p>";
  else {
    o += "<div class=\"wrap\"><table><tr><th>File</th><th>Program</th><th>Runs on</th><th>Version</th><th>Size</th><th>SHA-256</th></tr>";
    for (auto& d : v["downloads"]) {
      std::string file = d.value("file", "");
      o += "<tr><td><a href=\"/download/" + esc(file) + "\">" + esc(file) + "</a></td><td>" + esc(d.value("program", "")) + "</td><td>" +
           esc(d.value("platform", "")) + "</td><td>" + esc(d.value("version", "not stated")) +
           (d.contains("build") ? " <span class=\"meta\">build " + esc(d.value("build", "")) + "</span>" : "") + "</td><td>" +
           std::to_string(d.value("size", 0ULL) / 1024) + " KB</td><td class=\"h\" title=\"" + esc(d.value("sha256", "")) + "\">" +
           esc(d.value("sha256", "").substr(0, 16)) + "…</td></tr>";
    }
    o += "</table></div>";
  }
  o += "<p class=\"meta\">More builds (another system's client) go in <code>" + esc(to_generic(dist.dir())) +
       "</code> on the hub machine; they appear here without a restart. A system with no build listed is built from source by the "
       "install script.</p><h2 id=\"api\">For programs</h2><ul><li><a href=\"/api/version\"><code>GET /api/version</code></a>: this "
       "hub and its downloads</li><li><code>GET /api/update?program=hs&amp;platform=macos-arm64&amp;version=…&amp;build=…</code>: is a "
       "newer one here</li><li><a href=\"/api/client-setup\"><code>GET /api/client-setup</code></a>: how a new machine joins (the MCP "
       "tool <code>hs_client_setup</code> gives the same)</li></ul>";
  std::vector<HelpHeading> toc = {{1, "", ""}, {2, "install", "Install the client"}, {2, "files", "Files"}, {2, "api", "For programs"}};
  return help_page("Client downloads", "downloads", o, &toc, true);
}

// Sections of the documents that have every word of the query.
std::string search_page(const std::string& query, bool has_downloads) {
  std::vector<std::string> words;
  {
    std::string w;
    for (char c : lower(query) + " ") {
      if (std::isspace((unsigned char)c)) {
        if (!w.empty()) words.push_back(w);
        w.clear();
      } else {
        w += c;
      }
    }
  }
  std::string o = "<h1>Search the help</h1>";
  if (words.empty()) return help_page("Search", "", o + "<p class=\"meta\">Type what you are looking for in the box on the left.</p>", nullptr, has_downloads, query);
  struct Hit {
    int score;
    std::string href, title, where, snippet;
  };
  std::vector<Hit> hits;
  auto consider = [&](const std::string& href, const std::string& doc_title, const std::string& heading, const std::string& body) {
    std::string hay = lower(heading + "\n" + body);
    int score = 0;
    size_t first = std::string::npos;
    for (auto& w : words) {
      size_t p = hay.find(w);
      if (p == std::string::npos) return;
      int count = 0;
      for (size_t q = p; q != std::string::npos && count < 20; q = hay.find(w, q + 1)) ++count;
      score += count + (lower(heading).find(w) != std::string::npos ? 25 : 0);
      if (p >= heading.size() + 1) first = std::min(first, p - heading.size() - 1);
    }
    std::string snippet;
    if (first != std::string::npos && first < body.size()) {
      size_t from = first > 80 ? first - 80 : 0;
      while (from > 0 && ((unsigned char)body[from] & 0xc0) == 0x80) --from;
      size_t to = std::min(body.size(), first + 200);
      while (to < body.size() && ((unsigned char)body[to] & 0xc0) == 0x80) ++to;
      snippet = (from ? "… " : "") + body.substr(from, to - from) + (to < body.size() ? " …" : "");
      for (auto& c : snippet)
        if (c == '\n' || c == '\r') c = ' ';
    }
    hits.push_back({score, href, doc_title, heading, snippet});
  };
  for (auto& d : docs()) {
    // Split at headings, with the ids the page gives them.
    std::map<std::string, int> ids;
    std::string heading, id, body;
    bool fence = false;
    auto flush = [&] {
      if (!heading.empty() || !trim(body).empty())
        consider("/ui/help/" + d.slug + (id.empty() ? "" : "#" + id), d.title, heading, body);
      body.clear();
    };
    for (auto& l : lines_of(d.text)) {
      if (is_fence(l)) fence = !fence;
      size_t hashes = l.find_first_not_of('#');
      if (!fence && !l.empty() && l[0] == '#' && hashes != std::string::npos && hashes <= 6 && l[hashes] == ' ') {
        flush();
        heading.clear();
        for (char c : trim(l.substr(hashes)))
          if (c != '`') heading += c;
        id = slug_of_heading(heading);
        int seen = ids[id]++;
        if (seen) id += "-" + std::to_string(seen);
        continue;
      }
      body += l + "\n";
    }
    flush();
  }
  for (auto& t : McpServer::tool_list())
    consider("/ui/help/tools#" + t.value("name", ""), "MCP tools", t.value("name", ""), t.value("description", ""));
  consider("/ui/help/commands#hs", "Commands", "hs: the client", hs_usage());
  consider("/ui/help/commands#hshub", "Commands", "hshub: the hub", hshub_usage());
  std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
  o += "<p class=\"meta\">" + std::to_string(hits.size()) + " section" + (hits.size() == 1 ? "" : "s") + " with " +
       (words.size() == 1 ? "the word" : "all the words") + " <b>" + esc(query) + "</b>.</p>";
  auto marked = [&](const std::string& text) {
    std::string html, low = lower(text);
    size_t i = 0, plain_from = 0;
    while (i < text.size()) {
      size_t len = 0;
      for (auto& w : words)
        if (low.compare(i, w.size(), w) == 0) len = std::max(len, w.size());
      if (!len) {
        ++i;
        continue;
      }
      html += esc(text.substr(plain_from, i - plain_from)) + "<mark>" + esc(text.substr(i, len)) + "</mark>";
      i += len;
      plain_from = i;
    }
    return html + esc(text.substr(plain_from));
  };
  size_t shown = 0;
  for (auto& h : hits) {
    if (++shown > 60) break;
    o += "<div class=\"hit\"><a href=\"" + esc(h.href) + "\">" + esc(h.where.empty() ? h.title : h.where) + "</a> <span class=\"meta\">" +
         esc(h.title) + "</span>" + (h.snippet.empty() ? "" : "<p>" + marked(h.snippet) + "</p>") + "</div>";
  }
  if (hits.size() > 60) o += "<p class=\"meta\">Showing the 60 best. Add a word to narrow it down.</p>";
  return help_page("Search", "", o, nullptr, has_downloads, query);
}

}  // namespace

std::string markdown_html(const std::string& markdown, std::vector<HelpHeading>* headings) {
  Renderer r;
  r.headings = headings;
  return r.blocks(lines_of(markdown));
}

void mount_help(httplib::Server& srv, Distribution* dist, const std::string& fallback_url) {
  auto html = [](httplib::Response& res, const std::string& body, int status = 200) {
    res.status = status;
    res.set_content(body, "text/html; charset=utf-8");
  };
  const bool has_downloads = dist != nullptr;
  srv.Get("/ui/help/?", [=](const httplib::Request&, httplib::Response& res) { html(res, index_page(has_downloads)); });
  srv.Get("/ui/help/search", [=](const httplib::Request& req, httplib::Response& res) {
    html(res, search_page(req.get_param_value("q").substr(0, 200), has_downloads));
  });
  srv.Get(R"(/ui/help/site/([A-Za-z0-9._-]+))", [=](const httplib::Request& req, httplib::Response& res) {
    std::string file = req.matches[1];
    for (auto& e : embedded_docs()) {
      if (file != e.name) continue;
      // A page of the site that links to a Markdown document means its help page.
      if (ends_with(lower(file), ".md")) return res.set_redirect("/ui/help/" + slug_of_file(file));
      res.set_content(std::string(e.data, e.size),
                      ends_with(file, ".css") ? "text/css; charset=utf-8" : "text/html; charset=utf-8");
      return;
    }
    html(res, help_page("Not found", "", "<h1>No such page</h1><p><a href=\"/ui/help\">All help</a></p>", nullptr, has_downloads), 404);
  });
  srv.Get(R"(/ui/help/([a-z0-9._-]+))", [=](const httplib::Request& req, httplib::Response& res) {
    std::string slug = req.matches[1];
    try {
      if (slug == "commands") return html(res, commands_page(has_downloads));
      if (slug == "tools") return html(res, tools_page(has_downloads));
      if (slug == "downloads" && dist)
        return html(res, downloads_page(*dist, hub_url_of(req.get_header_value("Host"), fallback_url)));
      if (const Doc* d = find_doc(slug)) return html(res, doc_page(*d, has_downloads));
    } catch (std::exception& e) {
      return html(res, help_page("Error", "", "<h1>Something went wrong</h1><p>" + esc(e.what()) + "</p>", nullptr, has_downloads), 500);
    }
    html(res, help_page("Not found", "", "<h1>No such help page</h1><p><a href=\"/ui/help\">All help</a></p>", nullptr, has_downloads), 404);
  });
}

}  // namespace hs
