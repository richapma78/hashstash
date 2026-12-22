#include "ops/edit_texts.h"

#include <algorithm>
#include <functional>
#include <map>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "core/hash.h"
#include "core/model.h"
#include "core/util.h"
#include "lang/lang.h"
#include "ops/build.h"
#include "ops/import_render.h"
#include "ops/workrows.h"

namespace hs {

using json = nlohmann::json;

namespace {

// One open copy, as open.json keeps it.
struct Copy {
  std::string kind;    // text | file
  std::string handle;  // what hs edit was given: text:<id>, top:<file>, end:<file>, or the file's path
  std::string file;    // the stored file it is, or is in
  std::string base;    // hash of the text it was opened from; "" when there was none (a new text or file)
  std::string key;     // key of the lock it was opened under; "" for a new file
  std::string path;    // the copy, under the scratch folder
};

fs::path manifest_path(Repo& repo) { return repo.scratch_dir() / "open.json"; }
fs::path copy_path(Repo& repo, const Copy& c) { return repo.scratch_dir() / from_utf8(c.path); }

std::vector<Copy> load_copies(Repo& repo) {
  std::vector<Copy> out;
  fs::path p = manifest_path(repo);
  if (!fs::exists(p)) return out;
  json j = json::parse(read_file(p), nullptr, false);
  if (!j.is_array()) return out;
  for (auto& x : j) {
    if (!x.is_object()) continue;
    Copy c{x.value("kind", ""), x.value("handle", ""), x.value("file", ""),
           x.value("base", ""), x.value("key", ""),    x.value("path", "")};
    if (!c.handle.empty() && !c.path.empty() && (c.kind == "text" || c.kind == "file")) out.push_back(std::move(c));
  }
  return out;
}

void save_copies(Repo& repo, const std::vector<Copy>& copies) {
  fs::path p = manifest_path(repo);
  if (copies.empty()) {
    std::error_code ec;
    fs::remove(p, ec);
    return;
  }
  json j = json::array();
  for (auto& c : copies)
    j.push_back({{"kind", c.kind}, {"handle", c.handle}, {"file", c.file}, {"base", c.base}, {"key", c.key}, {"path", c.path}});
  write_file(p, j.dump(1) + "\n");
}

std::string text_hash(const std::string& text) { return hash_bytes("own", text); }
// The hash a copy with these bytes would have been opened from.
std::string bytes_hash(const Copy& c, const std::string& bytes) {
  return c.kind == "file" ? hash_bytes("blob", bytes) : text_hash(bytes);
}

std::string norm_path(const std::string& p) {
  std::string out = trim(p);
  std::replace(out.begin(), out.end(), '\\', '/');
  return out;
}

bool is_text_handle(const std::string& h) {
  return starts_with(h, "text:") || starts_with(h, "top:") || starts_with(h, "end:");
}

bool is_text(const std::string& bytes) { return is_utf8(bytes) && bytes.find('\0') == std::string::npos; }

std::string to_lf(const std::string& t) {
  std::string out;
  out.reserve(t.size());
  for (size_t i = 0; i < t.size(); ++i)
    if (!(t[i] == '\r' && i + 1 < t.size() && t[i + 1] == '\n')) out += t[i];
  return out;
}

std::string from_lf(const std::string& t, const std::string& eol) {
  if (eol == "\n") return t;
  std::string out;
  for (char c : t) {
    if (c == '\n') out += eol;
    else out += c;
  }
  return out;
}

std::string eol_of(const std::string& text) { return text.find("\r\n") != std::string::npos ? "\r\n" : "\n"; }

// Line endings follow the stored file: text written for a file that has one
// kind of line ending gets that kind. A file that mixes them is left alone.
std::string with_line_endings_of(const std::string& stored, const std::string& text) {
  if (stored.find('\n') == std::string::npos) return text;
  std::string eol = eol_of(stored);
  if (from_lf(to_lf(stored), eol) != stored) return text;
  return from_lf(to_lf(text), eol);
}

// Where a text stands in its file.
struct Slot {
  std::string file;
  std::string container;  // the definition it is in ("hs.Server"); "" at the top level of the file
  std::string id;         // its row; "" when the file has no text there yet
  bool at_end = false;    // with no row: the text goes after the last block (else before the first)
  size_t off = 0;         // where its bytes begin in the file
  std::string text;
};

std::string where_of(const Slot& t) {
  if (!t.id.empty()) return "text:" + t.id + " in " + t.file;
  return std::string("the text at the ") + (t.at_end ? "end" : "top") + " of " + t.file;
}

Slot find_slot(Repo& repo, const std::string& handle) {
  std::string h = trim(handle);
  Slot t;
  std::string id;
  if (starts_with(h, "text:")) {
    id = trim(h.substr(5));
    t.file = id.empty() ? "" : work_row_file(repo, id);
    if (t.file.empty())
      throw std::runtime_error("no text " + h + " in the working state: hs layout <file> lists the texts of a "
                               "file with their ids.");
  } else {
    t.at_end = starts_with(h, "end:");
    t.file = norm_path(h.substr(4));
    Namespace ns = repo.work_ns();
    auto it = ns.files.find(t.file);
    if (it == ns.files.end()) throw std::runtime_error("no stored file " + t.file);
    if (it->second.kind != "file")
      throw std::runtime_error(t.file + " is not split into definitions, so it has no text at its top or end: "
                               "it is one text. Open it whole: hs edit " + t.file);
  }
  auto rows = work_rows_layout(repo, t.file);
  std::map<std::string, std::string> paths;  // a definition's row -> its path in the file
  std::vector<size_t> starts(rows.size());
  size_t total = 0;
  int found = -1, last_top = -1;
  for (size_t i = 0; i < rows.size(); ++i) {
    auto& r = rows[i];
    starts[i] = total;
    if (r.type == 'd') paths[r.id] = r.qname.size() > t.file.size() ? r.qname.substr(t.file.size() + 1) : "";
    if (r.depth == 0) last_top = (int)i;
    if (!id.empty() && r.type == 't' && r.id == id) found = (int)i;
    if (r.type != 'd' || r.holds == 0) total += r.text.size();
  }
  if (id.empty()) {
    int at = t.at_end ? last_top : (rows.empty() ? -1 : 0);
    if (at >= 0 && rows[at].type == 't') found = at;
    else t.off = t.at_end ? total : 0;
  } else if (found < 0) {
    throw std::runtime_error("no text " + h + " in " + t.file + ": hs layout " + t.file + " lists its texts with their ids.");
  }
  if (found >= 0) {
    t.id = rows[found].id;
    t.off = starts[found];
    t.text = rows[found].text;
    t.container = rows[found].container.empty() ? "" : paths[rows[found].container];
  }
  return t;
}

// The lock on a text. Its target is the same in every store that has the text
// (a row's id is not: each store numbers its own rows), so a hub can keep two
// stores from changing one text at a time; its name is under the definition
// or file the text is in, so a lock on either covers it (checkout_names_overlap).
std::string slot_target(const Slot& t) {
  std::string what = t.id.empty() ? (t.at_end ? "\x01" "end" : "\x01" "top") : t.text;
  return "text:" + short_hash(hash_bytes("own", t.file + "\n" + t.container + "\n" + what), 16);
}
std::string slot_name(const Slot& t) {
  return t.file + ":" + t.container + "#text:" + (t.id.empty() ? (t.at_end ? "end" : "top") : t.id);
}

// A text lock's name as hs locks shows it, as the form hs edit takes; "" for
// any other name.
std::string handle_of_lock_name(const std::string& name) {
  size_t at = name.find("#text:"), colon = name.find(':');
  if (at == std::string::npos || colon == std::string::npos || colon > at) return "";
  std::string file = name.substr(0, colon), what = name.substr(at + 6);
  if (what == "top" || what == "end") return what + ":" + file;
  return "text:" + what;
}

std::string handle_of(const std::string& name) {
  std::string h = trim(name);
  if (std::string from_lock = handle_of_lock_name(h); !from_lock.empty()) return from_lock;
  if (starts_with(h, "top:") || starts_with(h, "end:")) return h.substr(0, 4) + norm_path(h.substr(4));
  if (starts_with(h, "text:")) return "text:" + trim(h.substr(5));
  return norm_path(h);
}

void check_new_path(const std::string& file) {
  if (file.empty() || file.front() == '/' || file.back() == '/' || file.find(':') != std::string::npos ||
      file.find('\0') != std::string::npos)
    throw std::runtime_error("expected a project-relative path with forward slashes: " + file);
  for (const auto& part : from_utf8(file))
    if (part == ".." || part == "." || part == ".hs" || part == ".git")
      throw std::runtime_error("metadata and parent paths cannot be stored: " + file);
}

// Merges text parts that follow each other and drops empty ones.
void merge_texts(std::vector<Part>& parts) {
  std::vector<Part> out;
  for (auto& p : parts) {
    if (p.type == Part::Text) {
      if (p.text.empty()) continue;
      if (!out.empty() && out.back().type == Part::Text) {
        out.back().text += p.text;
        continue;
      }
    }
    out.push_back(p);
  }
  parts = std::move(out);
}

// Puts text in place of bytes [off, off + len) of the file, which are text of
// one container. pos is where parts begin in the file. Every definition the
// text is in is rebuilt on the way back up. False: those bytes are not in parts.
bool splice(Store& s, std::vector<Part>& parts, size_t& pos, size_t off, size_t len, const std::string& text) {
  for (size_t i = 0; i < parts.size(); ++i) {
    if (parts[i].type == Part::Text) {
      size_t j = i, start = pos;
      std::string run;  // the text parts from here on: one text
      while (j < parts.size() && parts[j].type == Part::Text) run += parts[j++].text;
      if (off >= start && off < start + run.size()) {
        if (off + len > start + run.size()) throw std::runtime_error("the text is no longer one block of its file");
        run.replace(off - start, len, text);
        parts.erase(parts.begin() + i, parts.begin() + j);
        if (!run.empty()) {
          Part t;
          t.type = Part::Text;
          t.text = std::move(run);
          parts.insert(parts.begin() + i, std::move(t));
        }
        return true;
      }
      pos = start + run.size();
      i = j - 1;
    } else if (parts[i].type == Part::Frag) {
      pos += load_frag(s, parts[i].hash).text.size();
    } else {
      Def d = load_def(s, parts[i].hash);
      const Language* lang = language_by_name(d.lang);
      if (splice(s, d.parts, pos, off, len, text)) {
        if (!lang) throw std::runtime_error("no language adapter for " + d.lang);
        merge_texts(d.parts);
        parts[i].hash = finish_def(s, *lang, std::move(d));
        return true;
      }
    }
  }
  return false;
}

struct Span {
  size_t off, len, now;  // the text's bytes before, and how many it has after
};

// The first difference a change to a text makes to the definitions of its
// level and below; "" when none. a: as the file was, b: as it would be.
std::string chunks_differ(const std::vector<Chunk>& a, const std::vector<Chunk>& b, const Span& sp) {
  for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
    if (a[i].kind == b[i].kind && a[i].name == b[i].name) continue;
    if (b.size() > a.size()) return "add the " + b[i].kind + " " + b[i].name;
    return "take away the " + a[i].kind + " " + a[i].name + " (it would no longer be a definition of its own)";
  }
  if (b.size() > a.size()) return "add the " + b[a.size()].kind + " " + b[a.size()].name;
  if (a.size() > b.size())
    return "take away the " + a[b.size()].kind + " " + a[b.size()].name + " (it would no longer be a definition of its own)";
  for (size_t i = 0; i < a.size(); ++i) {
    const Chunk& x = a[i];
    const Chunk& y = b[i];
    std::string it = "the " + x.kind + " " + x.name;
    std::string moved = "change where " + it + " begins or ends";
    if (x.end <= sp.off) {  // before the text: as it was
      if (y.end > x.end)
        return "become part of " + it + ", which stands before it (its language reads the first lines of this text "
               "as a continuation of that definition)";
      if (y.begin != x.begin || y.end != x.end) return moved;
    } else if (x.begin >= sp.off + sp.len) {  // after it: moved by what the text grew or shrank
      if (y.begin + sp.len < x.begin + sp.now)
        return "become part of " + it + ", which follows it (a comment directly above a definition belongs to that "
               "definition: write it there with hs edit, or leave a blank line after it)";
      if (y.begin + sp.len != x.begin + sp.now || y.end + sp.len != x.end + sp.now) return moved;
    } else if (x.begin <= sp.off && x.end >= sp.off + sp.len) {  // the text is in it
      if (y.begin == x.begin && y.end + sp.len < x.end + sp.now)
        return "reach past the end of " + it + ", which it is in (what follows the last line of a definition stands "
               "outside it: that is another text, the next one in hs layout, or end:<file> at the end of the file)";
      if (y.begin != x.begin || y.end + sp.len != x.end + sp.now) return moved;
      if (std::string inner = chunks_differ(x.children, y.children, sp); !inner.empty()) return inner;
    }
    // Otherwise the language now finds a definition in what is stored as text
    // (it was split by an earlier version): the names above are what is checked.
  }
  return "";
}

std::string text_changed_message(const std::string& what, const std::string& handle, const fs::path& copy) {
  return "Not stored: " + what + " is not the text it was when you opened it: it was changed, moved or removed "
         "since. Your change is no longer valid and your lock no longer covers it. Open it as it is now (hs edit " +
         handle + "; if that id is gone, hs layout shows the text's new id): what you wrote stays in " +
         to_generic(copy) + ", or is put beside the new copy as <copy>.mine. Find out what changed and why "
         "(hs log, hs diff), work your change into the new text, and run hs update. To give your change up, "
         "delete " + to_generic(copy) + ".";
}

const Language& language_of(Store& s, const FileEntry& e, const std::string& file) {
  const Language* lang = e.kind == "file" ? language_by_name(load_file(s, e.hash).lang) : nullptr;
  if (!lang) throw std::runtime_error("no language adapter for " + file);
  return *lang;
}

// Stores the copy's text in place of the text at t. Returns false when the
// text is what is stored already.
bool store_text(Repo& repo, Namespace& ns, const Slot& t, std::string fresh, const fs::path& copy) {
  Store& s = repo.store();
  auto it = ns.files.find(t.file);
  if (it == ns.files.end() || it->second.kind != "file") throw std::runtime_error("no stored file " + t.file);
  const Language& lang = language_of(s, it->second, t.file);
  std::string before = render_entry(s, it->second);
  if (t.off > before.size() || before.compare(t.off, t.text.size(), t.text) != 0)
    throw std::runtime_error(t.file + " was changed while this was being stored: run hs update again");
  std::string eol = eol_of(before);
  fresh = with_line_endings_of(before, fresh);
  // A text is whole lines: definitions begin at the start of a line.
  bool followed = t.off + t.text.size() < before.size();
  if (!fresh.empty() && !ends_with(fresh, "\n") && (t.id.empty() ? followed : ends_with(t.text, "\n"))) fresh += eol;
  if (t.id.empty() && t.at_end && !fresh.empty() && !before.empty() && !ends_with(before, "\n")) fresh = eol + fresh;
  if (fresh == t.text) return false;
  std::string after = before.substr(0, t.off) + fresh + before.substr(t.off + t.text.size());
  if (std::string why = definitions_changed_by(lang, before, after, t.off, t.text.size()); !why.empty())
    throw std::runtime_error(
        "Not stored: this text would " + why + ". A text between definitions holds none and its change may not "
        "make, unmake or move the definitions around it. Write a new definition in an @hs:new section (hs new " +
        t.file + (t.container.empty() ? "" : ":" + t.container) + "), change an existing one by opening it "
        "(hs edit <name>), and keep in this text only what stands between them. Your text is still in " +
        to_generic(copy) + ".");
  FileTrail trail = load_file(s, it->second.hash);
  if (t.id.empty()) {
    Part p;
    p.type = Part::Text;
    p.text = fresh;
    if (t.at_end) trail.parts.push_back(std::move(p));
    else trail.parts.insert(trail.parts.begin(), std::move(p));
  } else {
    size_t pos = 0;
    if (!splice(s, trail.parts, pos, t.off, t.text.size(), fresh))
      throw std::runtime_error(t.file + " was changed while this was being stored: run hs update again");
  }
  merge_texts(trail.parts);
  FileEntry now{"file", put_file(s, trail)};
  if (render_entry(s, now) != after)
    throw std::runtime_error("storing " + where_of(t) + " would not give the file its new text; nothing was stored");
  analyze_file(s, now.hash, trail);
  ns.files[t.file] = now;
  return true;
}

// Stores the copy as the whole file. Returns false when nothing is to store.
bool store_file_copy(Repo& repo, Namespace& ns, const Copy& c, std::string fresh, const fs::path& copy) {
  Store& s = repo.store();
  auto it = ns.files.find(c.file);
  if (c.base.empty()) {  // a new file
    if (it != ns.files.end())
      throw std::runtime_error("Not stored: " + c.file + " was stored by someone else since you opened it as a new "
                               "file. Open the stored one (delete " + to_generic(copy) + " first if you want it "
                               "as it is stored; otherwise your text stays the copy): hs edit " + c.file);
    check_import_allowed(repo, c.file);
    if (!is_text(fresh)) throw std::runtime_error(c.file + ": expected UTF-8 text (store other files with hs import)");
    acquire_lock(repo, "file:" + c.file, c.file);  // its creator holds it
    ns.files[c.file] = FileEntry{"blob", s.put("blob", fresh)};
    return true;
  }
  if (it == ns.files.end() || it->second.kind != "blob" || it->second.hash != c.base)
    throw WriteRefused("original_changed", 0, text_changed_message(c.file, c.handle, copy));
  require_lock_key(repo, "file:" + c.file, c.file, c.key);
  std::string before = s.must_get(c.base).body;
  fresh = with_line_endings_of(before, fresh);
  if (fresh == before) return false;
  if (!is_text(fresh)) throw std::runtime_error(c.file + ": expected UTF-8 text (store other files with hs import)");
  ns.files[c.file] = FileEntry{"blob", s.put("blob", fresh)};
  return true;
}

}  // namespace

std::string definitions_changed_by(const Language& lang, const std::string& before, const std::string& after,
                                   size_t off, size_t len) {
  Span sp{off, len, after.size() - (before.size() - len)};
  return chunks_differ(lang.split(before), lang.split(after), sp);
}

bool opens_as_copy(Repo& repo, const std::string& name) {
  std::string h = trim(name);
  if (is_text_handle(h)) return true;
  Namespace ns = repo.work_ns();
  auto it = ns.files.find(norm_path(h));
  return it != ns.files.end() && it->second.kind == "blob";
}

bool names_copy_lock(Repo& repo, const std::string& name) {
  return !handle_of_lock_name(trim(name)).empty() || opens_as_copy(repo, name);
}

CopyLock copy_lock(Repo& repo, const std::string& name) {
  CopyLock out;
  out.handle = handle_of(name);
  if (is_text_handle(out.handle)) {
    Slot t = find_slot(repo, out.handle);
    out.target = slot_target(t);
    out.name = slot_name(t);
  } else {
    if (!repo.work_ns().files.count(out.handle)) throw std::runtime_error("no stored file " + out.handle);
    out.target = "file:" + out.handle;
    out.name = out.handle;
  }
  return out;
}

fs::path open_copy(Repo& repo, const std::string& name, LockInfo* lock, std::string* note) {
  Copy c;
  c.handle = handle_of(name);
  std::string text;
  LockInfo held;
  if (is_text_handle(c.handle)) {
    Slot t;
    for (int attempt = 0;; ++attempt) {
      t = find_slot(repo, c.handle);
      held = acquire_lock(repo, slot_target(t), slot_name(t));
      Slot now = find_slot(repo, c.handle);  // read under the lock: what the update must be based on
      if (now.id == t.id && now.text == t.text && now.off == t.off) break;
      release_lock(repo, held.target);
      if (attempt == 2) throw std::runtime_error(c.handle + " keeps changing: try again in a moment");
    }
    c.kind = "text";
    c.file = t.file;
    c.base = t.id.empty() ? "" : text_hash(t.text);
    c.path = "text/" + t.file + "." + (t.id.empty() ? (t.at_end ? "end" : "top") : t.id) +
             to_generic(from_utf8(t.file).extension());
    text = t.text;
  } else {
    Store& s = repo.store();
    auto stored = [&]() {
      Namespace ns = repo.work_ns();
      auto it = ns.files.find(c.handle);
      if (it == ns.files.end()) throw std::runtime_error("no stored file " + c.handle);
      if (it->second.kind != "blob")
        throw std::runtime_error(c.handle + " is split into definitions: open those by name, or its texts");
      return it->second.hash;
    };
    if (!is_text(s.must_get(stored()).body))
      throw std::runtime_error(c.handle + " is not text, so there is nothing to edit in place: replace it whole "
                               "by importing the new file (hs import).");
    held = acquire_lock(repo, "file:" + c.handle, c.handle);
    c.kind = "file";
    c.file = c.handle;
    c.base = stored();  // read under the lock
    c.path = "files/" + c.handle;
    text = s.must_get(c.base).body;
  }
  c.key = lock_key(held);
  if (lock) *lock = held;

  auto copies = load_copies(repo);
  fs::path p = copy_path(repo, c);
  bool keep = false;
  for (auto it = copies.begin(); it != copies.end(); ++it) {
    if (it->handle != c.handle) continue;
    fs::path old = copy_path(repo, *it);
    if (fs::exists(old)) {
      if (it->base == c.base && old == p) {
        keep = true;  // what the agent changed in it stays
      } else if (bytes_hash(*it, read_file(old)) != it->base && !(it->base.empty() && read_file(old).empty())) {
        fs::path aside = p;
        aside += ".mine";
        std::error_code ec;
        fs::create_directories(aside.parent_path(), ec);
        fs::remove(aside, ec);
        fs::rename(old, aside, ec);
        if (note)
          *note = "The stored text of " + c.handle + " changed since you opened it. The copy is the text as it is "
                  "now; what you had written is kept in " + to_generic(aside) + ": work it into the copy, then "
                  "delete it.";
      } else if (old != p) {
        std::error_code ec;
        fs::remove(old, ec);
      }
    }
    copies.erase(it);
    break;
  }
  if (!keep) write_file(p, text);
  copies.push_back(c);
  save_copies(repo, copies);
  return p;
}

fs::path open_new_file(Repo& repo, const std::string& file_in) {
  std::string file = norm_path(file_in);
  check_new_path(file);
  check_import_allowed(repo, file);
  if (repo.work_ns().files.count(file))
    throw std::runtime_error(file + " is stored already: open it with hs edit " + file);
  Copy c{"file", file, file, "", "", "files/" + file};
  auto copies = load_copies(repo);
  fs::path p = copy_path(repo, c);
  bool open = false;
  for (auto& x : copies) open = open || (x.handle == c.handle && x.base.empty() && fs::exists(copy_path(repo, x)));
  if (!open) {
    std::erase_if(copies, [&](const Copy& x) { return x.handle == c.handle; });
    write_file(p, "");
    copies.push_back(c);
    save_copies(repo, copies);
  }
  return p;
}

std::vector<fs::path> open_copies(Repo& repo) {
  std::vector<fs::path> out;
  for (auto& c : load_copies(repo))
    if (fs::path p = copy_path(repo, c); fs::exists(p)) out.push_back(p);
  return out;
}

std::vector<ScratchResult> apply_copies(Repo& repo, Namespace& ns, const std::string& reason,
                                        std::vector<std::string>* done) {
  (void)reason;  // kept by the caller's save, as the step's message
  auto copies = load_copies(repo);
  std::vector<ScratchResult> results(copies.size());
  std::vector<bool> said(copies.size(), false);
  auto finish = [&](size_t i, bool stored, const std::string& what) {
    said[i] = true;
    results[i].outcome.ok = true;
    if (stored) results[i].outcome.texts.push_back(what);
    else results[i].outcome.note = "unchanged, closed: " + what;
    if (done) done->push_back(copies[i].path);
  };
  auto fail = [&](size_t i, const std::string& error) {
    said[i] = true;
    results[i].outcome.ok = false;
    results[i].outcome.error = error;
  };
  // Texts first, each file's from its end backwards: where a text stands is
  // read from the rows as they are, and storing one moves what follows it.
  struct Job {
    size_t i;
    Slot t;
    std::string fresh;
  };
  std::vector<Job> jobs;
  for (size_t i = 0; i < copies.size(); ++i) {
    const Copy& c = copies[i];
    fs::path p = copy_path(repo, c);
    results[i].header = starts_with(c.handle, "text:") ? c.handle + " in " + c.file : c.handle;
    if (!fs::exists(p)) {  // the agent deleted it: given up
      if (done) done->push_back(c.path);
      continue;
    }
    if (c.kind != "text") continue;
    try {
      std::string fresh = read_file(p);
      if (c.base.empty() ? fresh.empty() : text_hash(fresh) == c.base) {  // untouched: closed, whatever is stored now
        finish(i, false, starts_with(c.handle, "text:") ? c.handle + " in " + c.file : c.handle);
        continue;
      }
      if (!is_text(fresh)) throw std::runtime_error(c.handle + ": expected UTF-8 text");
      Slot t;
      try {
        t = find_slot(repo, c.handle);
      } catch (std::exception&) {
        throw WriteRefused("original_changed", 0, text_changed_message(c.handle + " in " + c.file, c.handle, p));
      }
      if ((t.id.empty() ? std::string() : text_hash(t.text)) != c.base)
        throw WriteRefused("original_changed", 0, text_changed_message(where_of(t), c.handle, p));
      require_lock_key(repo, slot_target(t), slot_name(t), c.key);
      jobs.push_back({i, std::move(t), std::move(fresh)});
    } catch (std::exception& e) {
      fail(i, e.what());
    }
  }
  std::stable_sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) {
    return a.t.file != b.t.file ? a.t.file < b.t.file : a.t.off > b.t.off;
  });
  for (auto& j : jobs) {
    try {
      finish(j.i, store_text(repo, ns, j.t, j.fresh, copy_path(repo, copies[j.i])), where_of(j.t));
    } catch (std::exception& e) {
      fail(j.i, e.what());
    }
  }
  for (size_t i = 0; i < copies.size(); ++i) {
    const Copy& c = copies[i];
    fs::path p = copy_path(repo, c);
    if (c.kind != "file" || !fs::exists(p)) continue;
    try {
      std::string fresh = read_file(p);
      if (c.base.empty() && trim(fresh).empty()) continue;  // a new file nothing was written in yet: left open, quietly
      if (!c.base.empty() && hash_bytes("blob", fresh) == c.base) {  // untouched: closed, whatever is stored now
        finish(i, false, c.file);
        continue;
      }
      finish(i, store_file_copy(repo, ns, c, std::move(fresh), p), c.file);
    } catch (std::exception& e) {
      fail(i, e.what());
    }
  }
  std::vector<ScratchResult> out;
  for (size_t i = 0; i < copies.size(); ++i)
    if (said[i]) out.push_back(std::move(results[i]));
  return out;
}

void close_copies(Repo& repo, const std::vector<std::string>& done) {
  if (done.empty()) return;
  auto copies = load_copies(repo);
  std::vector<Copy> left;
  std::error_code ec;
  for (auto& c : copies) {
    if (std::find(done.begin(), done.end(), c.path) == done.end()) {
      left.push_back(c);
      continue;
    }
    fs::path p = copy_path(repo, c);
    fs::remove(p, ec);
    // Folders made for it, when nothing else is in them.
    for (fs::path d = p.parent_path(); d != repo.scratch_dir() && fs::is_empty(d, ec) && !ec; d = d.parent_path())
      fs::remove(d, ec);
  }
  save_copies(repo, left);
}

}  // namespace hs
