#include "ops/workrows.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <set>
#include <stdexcept>

#include "core/util.h"
#include "lang/lang.h"
#include "ops/index.h"
#include "ops/locks.h"
#include "ops/repo.h"
#include "ops/scope.h"

namespace hs {

// ------------------------------------------------------------ order keys

std::string okey_between(const std::string& a, const std::string& b) {
  if (!b.empty() && a >= b) return a + "n";  // not ordered: never asked for by a sound store
  std::string out;
  size_t i = 0;
  for (;;) {
    int da = i < a.size() ? a[i] - 'a' : 0;
    int db = b.empty() ? 26 : i < b.size() ? b[i] - 'a' : 26;
    if (da == db) {
      out.push_back((char)('a' + da));
      ++i;
      continue;
    }
    if (db - da > 1) {
      out.push_back((char)('a' + (da + db) / 2));
      return out;
    }
    // Neighbouring digits: keep a's, then anything above the rest of a.
    out.push_back((char)('a' + da));
    ++i;
    for (;;) {
      int d = i < a.size() ? a[i] - 'a' : 0;
      if (d < 25) {
        out.push_back((char)('a' + (d + 26) / 2));  // above d, never 'a'
        return out;
      }
      out.push_back('z');
      ++i;
    }
  }
}

static void spread(const std::string& a, const std::string& b, size_t n, std::vector<std::string>& out) {
  if (n == 0) return;
  std::string mid = okey_between(a, b);
  size_t left = (n - 1) / 2;
  spread(a, mid, left, out);
  out.push_back(mid);
  spread(mid, b, n - 1 - left, out);
}

std::vector<std::string> okey_spread(const std::string& a, const std::string& b, size_t n) {
  std::vector<std::string> out;
  out.reserve(n);
  spread(a, b, n, out);
  return out;
}

namespace {

// ------------------------------------------------------------ a file as blocks

// A block: a definition, a fragment of one, or a text between blocks. What a
// definition is depends on the file's language (a function, a class, a scene
// node, a resource section): the rows only know that it is a named block.
struct Item {
  std::string id;         // d: lineage id, "?<qname>" without one; f: "F<container>:<crumb>"; t: "T..." (rows only)
  char type = 'd';
  std::string container;  // "f:<path>" or the id of the definition it is in
  std::string okey;       // rows only
  std::string lang, kind, name;
  std::string text;       // t: the text. d: its text when nothing is placed in it
  Hash frag;              // f: the fragment object
  std::string norm, own;  // d: norm and lines of its own text, valid for the text hashing to own
  int lines = 0;
  Hash tree;              // d: its def object
  std::string qname;
  std::vector<int> kids;
  bool same_content(const Item& o) const {
    return type == o.type && lang == o.lang && kind == o.kind && name == o.name && text == o.text && frag == o.frag;
  }
};

struct Image {
  std::string path;
  bool present = false;
  std::string kind, lang;  // file | blob
  Hash hash;
  std::vector<Item> items;  // parents before their children
  std::vector<int> top;
  std::map<std::string, int> by_id;  // blocks with an id (a text read from an object has none)
  std::string root() const { return "f:" + path; }
};

std::string own_hash(const std::string& text) { return hash_bytes("own", text); }

int nonblank_lines(const std::string& text) {
  int n = 0;
  for (auto& l : split_lines(text))
    if (!trim(l).empty()) ++n;
  return n;
}

int add_item(Image& im, Item x, std::vector<int>& kids) {
  int at = (int)im.items.size();
  if (!x.id.empty()) im.by_id[x.id] = at;
  im.items.push_back(std::move(x));
  kids.push_back(at);
  return at;
}

bool only_text(const std::vector<Part>& parts) {
  for (auto& p : parts)
    if (p.type != Part::Text) return false;
  return true;
}

// Turns parts into items: text parts that follow each other are one text.
// own receives the scope's own text (its texts and fragments, in order).
void explode_parts(const Store& s, const Namespace& ns, Image& im, const std::vector<Part>& parts,
                   const std::string& container, const std::string& prefix, std::vector<int>& kids,
                   std::string* own) {
  std::string pending;
  auto flush = [&] {
    if (pending.empty()) return;
    Item t;
    t.type = 't';
    t.container = container;
    t.text = std::move(pending);
    pending.clear();
    add_item(im, std::move(t), kids);
  };
  std::map<std::string, int> seen, frags;
  for (auto& p : parts) {
    if (p.type == Part::Text) {
      pending += p.text;
      if (own) *own += p.text;
      continue;
    }
    flush();
    Item x;
    x.container = container;
    if (p.type == Part::Frag) {
      Frag f = load_frag(s, p.hash);
      x.type = 'f';
      x.frag = p.hash;
      int n = ++frags[f.id];
      x.id = "F" + container + ":" + f.id + (n > 1 ? "~" + std::to_string(n) : "");
      if (own) *own += f.text;
      add_item(im, std::move(x), kids);
      continue;
    }
    Def d = load_def(s, p.hash);
    std::string name = member_name(d.name, ++seen[d.name]);
    std::string path = prefix.empty() ? name : prefix + "." + name;
    x.qname = qualify(im.path, path);
    auto it = ns.lineage.find(x.qname);
    bool known = it != ns.lineage.end() && !it->second.empty() && it->second[0] != '?' &&
                 !im.by_id.count(it->second);
    x.id = known ? it->second : "?" + x.qname;
    x.lang = d.lang;
    x.kind = d.kind;
    x.name = d.name;
    x.norm = d.norm;
    x.lines = d.lines;
    x.tree = p.hash;
    std::string id = x.id;
    int at = add_item(im, std::move(x), kids);
    std::string own_text;
    std::vector<int> ks;
    if (only_text(d.parts)) {  // nothing placed in it: its text is in its own row
      for (auto& q : d.parts) own_text += q.text;
      im.items[at].text = own_text;
    } else {
      explode_parts(s, ns, im, d.parts, id, path, ks, &own_text);
    }
    Item& y = im.items[at];
    y.kids = std::move(ks);
    y.own = own_hash(own_text);
  }
  flush();
}

Image explode(const Store& s, const Namespace& ns, const std::string& path) {
  Image im;
  im.path = path;
  auto it = ns.files.find(path);
  if (it == ns.files.end()) return im;
  im.present = true;
  im.kind = it->second.kind;
  im.hash = it->second.hash;
  if (im.kind != "file") return im;
  FileTrail t = load_file(s, im.hash);
  im.lang = t.lang;
  explode_parts(s, ns, im, t.parts, im.root(), "", im.top, nullptr);
  return im;
}

// Builds the tree of a file's items. With a store the objects are stored;
// without, only hashed. Texts that follow each other become one text part, so
// the tree does not depend on how the text is divided into rows. Sets each
// definition's tree and qname, and its norm, lines and own when its own text
// is not the one they were made for.
struct Assembler {
  Store* out;       // null: hash only
  const Store& in;  // fragments are read here
  Image& im;
  std::map<std::string, std::string> names;  // qname -> id, definitions with a lineage id

  void parts(const std::vector<int>& kids, const std::string& lead, const std::string& prefix,
             std::vector<Part>& made, std::string& own) {
    std::string pending = lead;
    own += lead;
    auto flush = [&] {
      if (pending.empty()) return;
      made.push_back(Part{Part::Text, pending, {}});
      pending.clear();
    };
    std::map<std::string, int> seen;
    for (int k : kids) {
      Item& x = im.items[k];
      if (x.type == 't') {
        pending += x.text;
        own += x.text;
        continue;
      }
      flush();
      if (x.type == 'f') {
        made.push_back(Part{Part::Frag, {}, x.frag});
        own += load_frag(in, x.frag).text;
        continue;
      }
      std::string name = member_name(x.name, ++seen[x.name]);
      std::string path = prefix.empty() ? name : prefix + "." + name;
      x.qname = qualify(im.path, path);
      Def d;
      d.lang = x.lang;
      d.kind = x.kind;
      d.name = x.name;
      std::string own_text;
      parts(x.kids, x.text, path, d.parts, own_text);
      std::string oh = own_hash(own_text);
      if (oh != x.own) {  // its own text is another one now: two writers each added to it
        if (const Language* lang = language_by_name(x.lang)) x.norm = lang->analyze(own_text).norm;
        x.lines = nonblank_lines(own_text);
        x.own = oh;
      }
      d.norm = x.norm;
      d.lines = x.lines;
      x.tree = out ? put_def(*out, d) : hash_def(d);
      made.push_back(Part{Part::Def, {}, x.tree});
      if (x.id.empty() || x.id[0] != '?') names[x.qname] = x.id;
    }
    flush();
  }

  Hash file() {
    FileTrail t;
    t.lang = im.lang;
    std::string own;
    parts(im.top, "", "", t.parts, own);
    return out ? put_file(*out, t) : hash_file(t);
  }
};

// ------------------------------------------------------------ rows

struct FileRow {
  std::string kind, lang;
  Hash hash;
};

struct BlockRow : Item {
  std::string file;
};

// One row of a container, as the layout has it.
struct Kid {
  std::string id, okey;
  char type = 'd';
  std::string text;  // t only
};

std::string present(const std::string& v) { return "=" + v; }

// Where a block is put while its place is worked out: in no container.
const char* const kAside = "~";

struct Change {
  std::string kind, key, before, after;
};

std::string new_text_id() {
  std::string u = new_uuid(), out = "T";
  for (char c : u)
    if (c != '-' && out.size() < 17) out.push_back(c);  // 64 bits: short enough to type, unique in a branch
  return out;
}

// The rows of one branch.
class Rows {
 public:
  Rows(Store& s, std::string branch) : s_(s), b_(std::move(branch)) {}
  long long writes = 0;
  // Set when the rows were made to differ from what the writer's result
  // says: a link to a definition that is not there, notes of two writers put
  // together. The state is then read from the rows, not taken from the result.
  bool adjusted = false;
  std::vector<Change> log;
  std::set<std::string> gone;  // definitions deleted and not written again: their links and notes go too

  std::optional<FileRow> file_row(const std::string& path) {
    Stmt st(s_.db(), "SELECT kind, lang, hash FROM wfile WHERE branch = ? AND path = ?");
    st.bind(1, b_).bind(2, path);
    if (!st.step()) return std::nullopt;
    return FileRow{st.text(0), st.text(1), st.text(2)};
  }
  void put_file_row(const std::string& path, const FileRow& f) {
    Stmt st(s_.db(), "INSERT OR REPLACE INTO wfile(branch, path, kind, lang, hash) VALUES (?, ?, ?, ?, ?)");
    st.bind(1, b_).bind(2, path).bind(3, f.kind).bind(4, f.lang).bind(5, f.hash).run();
    ++writes;
  }
  void del_file_row(const std::string& path) {
    Stmt st(s_.db(), "DELETE FROM wfile WHERE branch = ? AND path = ?");
    st.bind(1, b_).bind(2, path).run();
    ++writes;
  }
  void set_file_hash(const std::string& path, const Hash& h) {
    Stmt st(s_.db(), "UPDATE wfile SET hash = ? WHERE branch = ? AND path = ?");
    st.bind(1, h).bind(2, b_).bind(3, path).run();
  }

  std::optional<BlockRow> block(const std::string& id) {
    Stmt st(s_.db(), "SELECT p.file, p.container, p.okey, b.type, b.lang, b.kind, b.name, b.text, b.frag, "
                     "b.norm, b.lines, b.own, b.tree, b.qname FROM wblock b JOIN wplace p ON p.branch = b.branch "
                     "AND p.block = b.id WHERE b.branch = ? AND b.id = ?");
    st.bind(1, b_).bind(2, id);
    if (!st.step()) return std::nullopt;
    BlockRow r;
    r.id = id;
    read(st, r);
    return r;
  }
  // A block's content row and its placement row.
  void insert_block(const Item& x, const std::string& file, const std::string& container, const std::string& okey) {
    Stmt b(s_.db(), "INSERT INTO wblock(branch, id, type, lang, kind, name, text, frag, norm, lines, own, tree, qname) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    b.bind(1, b_).bind(2, x.id).bind(3, std::string(1, x.type)).bind(4, x.lang).bind(5, x.kind).bind(6, x.name)
        .bind_blob(7, x.text).bind(8, x.frag).bind(9, x.norm).bind(10, (long long)x.lines).bind(11, x.own)
        .bind(12, x.tree).bind(13, x.qname).run();
    Stmt p(s_.db(), "INSERT INTO wplace(branch, block, file, container, okey) VALUES (?, ?, ?, ?, ?)");
    p.bind(1, b_).bind(2, x.id).bind(3, file).bind(4, container).bind(5, okey).run();
    ++writes;
    gone.erase(x.id);
  }
  // A text between blocks: a row of its own, with a place of its own.
  std::string insert_text(const std::string& text, const std::string& file, const std::string& container,
                          const std::string& okey) {
    Item t;
    t.type = 't';
    t.id = new_text_id();
    t.text = text;
    insert_block(t, file, container, okey);
    return t.id;
  }
  void update_content(const Item& x) {
    Stmt st(s_.db(), "UPDATE wblock SET type = ?, lang = ?, kind = ?, name = ?, text = ?, frag = ?, norm = ?, lines = ?, "
                     "own = ? WHERE branch = ? AND id = ?");
    st.bind(1, std::string(1, x.type)).bind(2, x.lang).bind(3, x.kind).bind(4, x.name).bind_blob(5, x.text)
        .bind(6, x.frag).bind(7, x.norm).bind(8, (long long)x.lines).bind(9, x.own).bind(10, b_).bind(11, x.id).run();
    ++writes;
  }
  void set_text(const std::string& id, const std::string& text) {
    Stmt st(s_.db(), "UPDATE wblock SET text = ? WHERE branch = ? AND id = ?");
    st.bind_blob(1, text).bind(2, b_).bind(3, id).run();
    ++writes;
  }
  // What the rebuild found: not a change of content.
  void set_derived(const Item& x) {
    Stmt st(s_.db(), "UPDATE wblock SET norm = ?, lines = ?, own = ?, tree = ?, qname = ? WHERE branch = ? AND id = ?");
    st.bind(1, x.norm).bind(2, (long long)x.lines).bind(3, x.own).bind(4, x.tree).bind(5, x.qname).bind(6, b_)
        .bind(7, x.id).run();
  }
  void delete_row(const std::string& id) {
    Stmt b(s_.db(), "DELETE FROM wblock WHERE branch = ? AND id = ?");
    b.bind(1, b_).bind(2, id).run();
    Stmt p(s_.db(), "DELETE FROM wplace WHERE branch = ? AND block = ?");
    p.bind(1, b_).bind(2, id).run();
    ++writes;
  }
  void delete_block(const std::string& id) {
    delete_row(id);
    gone.insert(id);
  }
  // The texts placed in a block go with it.
  void delete_texts_in(const std::string& container) {
    for (auto& k : kids(container))
      if (k.type == 't') delete_row(k.id);
  }
  // A block and everything placed in it.
  void delete_subtree(const std::string& id) {
    for (auto& k : kids(id)) {
      if (k.type == 't') delete_row(k.id);
      else delete_subtree(k.id);
    }
    delete_block(id);
  }
  // Only the placement row: where the block is.
  void set_place(const std::string& id, const std::string& file, const std::string& container, const std::string& okey) {
    Stmt st(s_.db(), "UPDATE wplace SET file = ?, container = ?, okey = ? WHERE branch = ? AND block = ?");
    st.bind(1, file).bind(2, container).bind(3, okey).bind(4, b_).bind(5, id).run();
    ++writes;
  }
  // Everything placed in a block follows it to its file.
  void set_file_below(const std::string& id, const std::string& file) {
    for (auto& k : kids(id)) {
      Stmt st(s_.db(), "UPDATE wplace SET file = ? WHERE branch = ? AND block = ? AND file <> ?");
      st.bind(1, file).bind(2, b_).bind(3, k.id).bind(4, file).run();
      if (k.type == 'd') set_file_below(k.id, file);
    }
  }
  // The rows placed in a container, in their order.
  std::vector<Kid> kids(const std::string& container) {
    Stmt st(s_.db(), "SELECT p.block, p.okey, b.type, CASE WHEN b.type = 't' THEN b.text ELSE x'' END "
                     "FROM wplace p INDEXED BY wplace_order JOIN wblock b ON b.branch = p.branch AND b.id = p.block "
                     "WHERE p.branch = ? AND p.container = ? ORDER BY p.okey, p.block");
    st.bind(1, b_).bind(2, container);
    std::vector<Kid> out;
    while (st.step()) {
      Kid k;
      k.id = st.text(0);
      k.okey = st.text(1);
      std::string type = st.text(2);
      k.type = type.empty() ? 'd' : type[0];
      k.text = st.blob(3);
      out.push_back(std::move(k));
    }
    return out;
  }
  // Every row placed in a file: its id, type and container.
  std::vector<Kid> rows_of_file(const std::string& path) {
    Stmt st(s_.db(), "SELECT p.block, p.container, b.type FROM wplace p INDEXED BY wplace_file JOIN wblock b "
                     "ON b.branch = p.branch AND b.id = p.block WHERE p.branch = ? AND p.file = ?");
    st.bind(1, b_).bind(2, path);
    std::vector<Kid> out;
    while (st.step()) {
      Kid k;
      k.id = st.text(0);
      k.okey = st.text(1);  // here: the container
      std::string type = st.text(2);
      k.type = type.empty() ? 'd' : type[0];
      out.push_back(std::move(k));
    }
    return out;
  }
  // The key of the block after (key, id) in a container; "" when it is the last.
  std::string next_key(const std::string& container, const std::string& key, const std::string& id) {
    Stmt st(s_.db(), "SELECT okey FROM wplace INDEXED BY wplace_order WHERE branch = ? AND container = ? "
                     "AND (okey, block) > (?, ?) ORDER BY okey, block LIMIT 1");
    st.bind(1, b_).bind(2, container).bind(3, key).bind(4, id);
    return st.step() ? st.text(0) : std::string();
  }
  std::string prev_key(const std::string& container, const std::string& key, const std::string& id) {
    Stmt st(s_.db(), "SELECT okey FROM wplace INDEXED BY wplace_order WHERE branch = ? AND container = ? "
                     "AND (okey, block) < (?, ?) ORDER BY okey DESC, block DESC LIMIT 1");
    st.bind(1, b_).bind(2, container).bind(3, key).bind(4, id);
    return st.step() ? st.text(0) : std::string();
  }
  std::string last_key(const std::string& container) {
    Stmt st(s_.db(), "SELECT okey FROM wplace INDEXED BY wplace_order WHERE branch = ? AND container = ? "
                     "ORDER BY okey DESC, block DESC LIMIT 1");
    st.bind(1, b_).bind(2, container);
    return st.step() ? st.text(0) : std::string();
  }

  // qname -> id of the definitions the rows place in a file (those with a lineage id).
  std::map<std::string, std::string> names(const std::string& path) {
    Stmt st(s_.db(), "SELECT b.qname, b.id FROM wplace p INDEXED BY wplace_file JOIN wblock b ON b.branch = p.branch "
                     "AND b.id = p.block WHERE p.branch = ? AND p.file = ? AND b.type = 'd' AND substr(b.id, 1, 1) <> '?'");
    st.bind(1, b_).bind(2, path);
    std::map<std::string, std::string> out;
    while (st.step()) out[st.text(0)] = st.text(1);
    return out;
  }
  bool is_def(const std::string& id) {
    Stmt st(s_.db(), "SELECT 1 FROM wblock WHERE branch = ? AND id = ? AND type = 'd'");
    st.bind(1, b_).bind(2, id);
    return st.step();
  }

  // A file as its rows have it.
  Image image(const std::string& path) {
    Image im;
    im.path = path;
    auto f = file_row(path);
    if (!f) return im;
    im.present = true;
    im.kind = f->kind;
    im.lang = f->lang;
    im.hash = f->hash;
    if (im.kind != "file") return im;
    // Read by the file's index and put in order here: a query that also
    // asked for the order could be answered from the order index instead, by
    // going through every placement of the branch for each file.
    Stmt st(s_.db(), "SELECT p.file, p.container, p.okey, b.type, b.lang, b.kind, b.name, b.text, b.frag, "
                     "b.norm, b.lines, b.own, b.tree, b.qname, p.block FROM wplace p INDEXED BY wplace_file "
                     "JOIN wblock b ON b.branch = p.branch AND b.id = p.block WHERE p.branch = ? AND p.file = ?");
    st.bind(1, b_).bind(2, path);
    std::vector<BlockRow> rows;
    while (st.step()) {
      BlockRow r;
      r.id = st.text(14);
      read(st, r);
      rows.push_back(std::move(r));
    }
    std::sort(rows.begin(), rows.end(), [](const BlockRow& x, const BlockRow& y) {
      if (x.container != y.container) return x.container < y.container;
      if (x.okey != y.okey) return x.okey < y.okey;
      return x.id < y.id;
    });
    for (auto& r : rows) {
      im.by_id[r.id] = (int)im.items.size();
      im.items.push_back(std::move(r));
    }
    for (size_t i = 0; i < im.items.size(); ++i) {
      const std::string& c = im.items[i].container;
      if (c == im.root()) {
        im.top.push_back((int)i);
        continue;
      }
      auto it = im.by_id.find(c);
      if (it == im.by_id.end())
        throw std::logic_error("working rows of " + path + ": block " + im.items[i].id + " is in " + c + ", which is not in the file");
      im.items[it->second].kids.push_back((int)i);
    }
    return im;
  }

  // Test links, notes, ignore rules.
  bool has_test(const std::string& def, const std::string& test) {
    Stmt st(s_.db(), "SELECT 1 FROM wtest WHERE branch = ? AND def = ? AND test = ?");
    st.bind(1, b_).bind(2, def).bind(3, test);
    return st.step();
  }
  void set_test(const std::string& def, const std::string& test, bool on) {
    if (has_test(def, test) == on) return;
    Stmt st(s_.db(), on ? "INSERT INTO wtest(branch, def, test) VALUES (?, ?, ?)"
                        : "DELETE FROM wtest WHERE branch = ? AND def = ? AND test = ?");
    st.bind(1, b_).bind(2, def).bind(3, test).run();
    ++writes;
    log.push_back({"test", def + " " + test, on ? "" : present("1"), on ? present("1") : ""});
  }
  std::string attach(const std::string& def) {
    Stmt st(s_.db(), "SELECT hash FROM wattach WHERE branch = ? AND def = ?");
    st.bind(1, b_).bind(2, def);
    return st.step() ? st.text(0) : std::string();
  }
  void set_attach(const std::string& def, const std::string& hash) {
    std::string cur = attach(def);
    if (cur == hash) return;
    if (hash.empty()) {
      Stmt st(s_.db(), "DELETE FROM wattach WHERE branch = ? AND def = ?");
      st.bind(1, b_).bind(2, def).run();
    } else {
      Stmt st(s_.db(), "INSERT OR REPLACE INTO wattach(branch, def, hash) VALUES (?, ?, ?)");
      st.bind(1, b_).bind(2, def).bind(3, hash).run();
    }
    ++writes;
    log.push_back({"notes", def, cur.empty() ? "" : present(cur), hash.empty() ? "" : present(hash)});
  }
  std::optional<std::string> ignore(const std::string& pattern) {
    Stmt st(s_.db(), "SELECT why FROM wignore WHERE branch = ? AND pattern = ?");
    st.bind(1, b_).bind(2, pattern);
    if (!st.step()) return std::nullopt;
    return st.text(0);
  }
  void set_ignore(const std::string& pattern, const std::optional<std::string>& why) {
    auto cur = ignore(pattern);
    if (cur == why) return;
    if (!why) {
      Stmt st(s_.db(), "DELETE FROM wignore WHERE branch = ? AND pattern = ?");
      st.bind(1, b_).bind(2, pattern).run();
    } else {
      Stmt st(s_.db(), "INSERT OR REPLACE INTO wignore(branch, pattern, why) VALUES (?, ?, ?)");
      st.bind(1, b_).bind(2, pattern).bind(3, *why).run();
    }
    ++writes;
    log.push_back({"ignore", pattern, cur ? present(*cur) : "", why ? present(*why) : ""});
  }
  // The links and notes of a definition that is gone go with it.
  void drop_links(const std::string& id) {
    std::vector<std::pair<std::string, std::string>> links;
    {
      Stmt st(s_.db(), "SELECT def, test FROM wtest WHERE branch = ? AND def = ?");
      st.bind(1, b_).bind(2, id);
      while (st.step()) links.emplace_back(st.text(0), st.text(1));
    }
    {
      Stmt st(s_.db(), "SELECT def, test FROM wtest INDEXED BY wtest_test WHERE branch = ? AND test = ?");
      st.bind(1, b_).bind(2, id);
      while (st.step()) links.emplace_back(st.text(0), st.text(1));
    }
    for (auto& [d, t] : links) set_test(d, t, false);
    if (!links.empty() || !attach(id).empty()) adjusted = true;
    set_attach(id, "");
  }

 private:
  static void read(Stmt& st, BlockRow& r) {
    r.file = st.text(0);
    r.container = st.text(1);
    r.okey = st.text(2);
    std::string type = st.text(3);
    r.type = type.empty() ? 'd' : type[0];
    r.lang = st.text(4);
    r.kind = st.text(5);
    r.name = st.text(6);
    r.text = st.blob(7);
    r.frag = st.text(8);
    r.norm = st.text(9);
    r.lines = (int)st.integer(10);
    r.own = st.text(11);
    r.tree = st.text(12);
    r.qname = st.text(13);
  }
  Store& s_;
  std::string b_;
};

[[noreturn]] void refuse(const std::string& name, const std::string& what) {
  throw WriteRefused("original_changed", 0,
                     "Not stored: " + name + " " + what + " in the store since you read it: another agent's change "
                     "got there first. Your change was made on text that is no longer the stored text, so it is no "
                     "longer valid and your lock no longer covers it: treat the lock as expired. Lock " + name +
                     " again (hs_lock; on the command line hs lock, or hs edit to open it again) to get the text as "
                     "it is now and a new key. Find out what changed and why (hs_log, hs_diff, hs_context), merge "
                     "your change into it, and write that with the new key and the new original text.");
}

// ------------------------------------------------------------ the plan

// What differs between the state a writer read and the state it made.
struct Plan {
  std::vector<std::string> paths;          // files whose entry or names differ
  std::map<std::string, Image> b, m;       // those files, in base and in result
  struct Ref {
    const Image* im;
    int at;
    const Item& item() const { return im->items[at]; }
  };
  std::map<std::string, Ref> b_ids, m_ids;
  std::map<std::string, Hash> canon;       // each result file as its rows rebuild it
  std::vector<std::pair<std::string, std::string>> tests_add, tests_del;
  std::vector<std::string> attach_keys, ignore_keys;
  std::vector<WorkChange> targets;         // per target, for who wrote what
  bool empty() const {
    return paths.empty() && tests_add.empty() && tests_del.empty() && attach_keys.empty() && ignore_keys.empty();
  }
};

void index_ids(std::map<std::string, Plan::Ref>& ids, const Image& im) {
  for (size_t i = 0; i < im.items.size(); ++i) {
    if (im.items[i].type == 't') continue;  // a text has no id outside the rows
    auto [it, fresh] = ids.emplace(im.items[i].id, Plan::Ref{&im, (int)i});
    if (!fresh)
      throw std::runtime_error("lineage id " + im.items[i].id + " names two definitions: " + it->second.item().qname +
                               " and " + im.items[i].qname);
  }
}

// owners: work out who wrote what (Plan::targets; see WorkSaveOptions::owners).
Plan make_plan(const Store& s, const Namespace& base, const Namespace& result, bool owners = true) {
  Plan p;
  std::set<std::string> paths;
  for (auto& [f, e] : result.files) {
    auto it = base.files.find(f);
    if (it == base.files.end() || it->second.kind != e.kind || it->second.hash != e.hash) paths.insert(f);
  }
  for (auto& [f, e] : base.files)
    if (!result.files.count(f)) paths.insert(f);
  auto file_of = [](const std::string& q) { return q.substr(0, q.find(':')); };
  for (auto& [q, id] : result.lineage) {
    auto it = base.lineage.find(q);
    if (it == base.lineage.end() || it->second != id) paths.insert(file_of(q));
  }
  for (auto& [q, id] : base.lineage)
    if (!result.lineage.count(q)) paths.insert(file_of(q));
  p.paths.assign(paths.begin(), paths.end());
  for (auto& f : p.paths) {
    p.b[f] = explode(s, base, f);
    p.m[f] = explode(s, result, f);
  }
  for (auto& f : p.paths) {
    index_ids(p.b_ids, p.b[f]);
    index_ids(p.m_ids, p.m[f]);
    if (p.m[f].present && p.m[f].kind == "file") {
      Image copy = p.m[f];
      Assembler a{nullptr, s, copy, {}};
      p.canon[f] = a.file();
    }
  }
  for (auto& [def, tests] : result.tests) {
    auto it = base.tests.find(def);
    for (auto& t : tests)
      if (it == base.tests.end() || !it->second.count(t)) p.tests_add.emplace_back(def, t);
  }
  for (auto& [def, tests] : base.tests) {
    auto it = result.tests.find(def);
    for (auto& t : tests)
      if (it == result.tests.end() || !it->second.count(t)) p.tests_del.emplace_back(def, t);
  }
  for (auto& [def, h] : result.attach) {
    auto it = base.attach.find(def);
    if (it == base.attach.end() || it->second != h) p.attach_keys.push_back(def);
  }
  for (auto& [def, h] : base.attach)
    if (!result.attach.count(def)) p.attach_keys.push_back(def);
  for (auto& [pat, why] : result.git_ignore) {
    auto it = base.git_ignore.find(pat);
    if (it == base.git_ignore.end() || it->second != why) p.ignore_keys.push_back(pat);
  }
  for (auto& [pat, why] : base.git_ignore)
    if (!result.git_ignore.count(pat)) p.ignore_keys.push_back(pat);
  if (owners && !p.empty()) p.targets = changes_between(s, base, result);
  return p;
}

// Notes and context are lists of entries with ids: two writers' additions both stay.
Hash merge_attach(Store& s, const Hash& base, const Hash& mine, const Hash& theirs) {
  Attach b = base.empty() ? Attach{} : load_attach(s, base);
  Attach m = mine.empty() ? Attach{} : load_attach(s, mine);
  Attach out = theirs.empty() ? Attach{} : load_attach(s, theirs);
  auto note_eq = [](const Note& x, const Note& y) {
    return x.from == y.from && x.to == y.to && x.text == y.text && x.author == y.author && x.time == y.time && x.stale == y.stale;
  };
  for (auto& n : b.notes) {  // removed or changed by this writer
    auto in_m = std::find_if(m.notes.begin(), m.notes.end(), [&](const Note& x) { return x.id == n.id; });
    auto in_o = std::find_if(out.notes.begin(), out.notes.end(), [&](const Note& x) { return x.id == n.id; });
    if (in_o == out.notes.end()) continue;
    if (in_m == m.notes.end()) out.notes.erase(in_o);
    else if (!note_eq(*in_m, n)) *in_o = *in_m;
  }
  for (auto& n : m.notes) {
    bool in_b = std::any_of(b.notes.begin(), b.notes.end(), [&](const Note& x) { return x.id == n.id; });
    bool in_o = std::any_of(out.notes.begin(), out.notes.end(), [&](const Note& x) { return x.id == n.id; });
    if (!in_b && !in_o) out.notes.push_back(n);
  }
  for (auto& c : b.context) {
    bool in_m = std::any_of(m.context.begin(), m.context.end(), [&](const ContextEntry& x) { return x.id == c.id; });
    if (in_m) continue;
    auto in_o = std::find_if(out.context.begin(), out.context.end(), [&](const ContextEntry& x) { return x.id == c.id; });
    if (in_o != out.context.end()) out.context.erase(in_o);
  }
  for (auto& c : m.context) {
    bool in_b = std::any_of(b.context.begin(), b.context.end(), [&](const ContextEntry& x) { return x.id == c.id; });
    bool in_o = std::any_of(out.context.begin(), out.context.end(), [&](const ContextEntry& x) { return x.id == c.id; });
    if (!in_b && !in_o) out.context.push_back(c);
  }
  if (out.notes.empty() && out.context.empty()) return "";
  return put_attach(s, out);
}

// The children of a container that keep their place: the longest run of them
// that is in the same order in base and result. The others are placed anew.
std::set<std::string> kept_in_order(const std::vector<std::string>& before, const std::vector<std::string>& after) {
  std::map<std::string, int> pos;
  for (size_t i = 0; i < before.size(); ++i) pos[before[i]] = (int)i;
  std::vector<int> seq;       // positions in before, in after's order
  std::vector<std::string> who;
  for (auto& id : after) {
    auto it = pos.find(id);
    if (it == pos.end()) continue;
    seq.push_back(it->second);
    who.push_back(id);
  }
  // Longest increasing subsequence.
  std::vector<int> tails, tail_at, prev(seq.size(), -1);
  for (size_t i = 0; i < seq.size(); ++i) {
    auto it = std::lower_bound(tails.begin(), tails.end(), seq[i]);
    size_t k = it - tails.begin();
    if (it == tails.end()) {
      tails.push_back(seq[i]);
      tail_at.push_back((int)i);
    } else {
      *it = seq[i];
      tail_at[k] = (int)i;
    }
    prev[i] = k ? tail_at[k - 1] : -1;
  }
  std::set<std::string> kept;
  for (int i = tail_at.empty() ? -1 : tail_at.back(); i >= 0; i = prev[i]) kept.insert(who[i]);
  return kept;
}

std::string encode_file(const std::optional<FileRow>& f) { return f ? present(f->kind + " " + f->hash) : ""; }

struct Applied {
  std::map<std::string, std::optional<FileRow>> old_files;            // before this save
  std::map<std::string, std::map<std::string, std::string>> old_names;
};

// A file's tree, from its rows: stored, with what it gives each of its
// definitions (tree, qualified name). Then the history of the file and of the
// names in it. Returns the tree's hash (none: the file is gone or not split).
std::optional<Hash> rebuild_file(Store& s, Rows& r, const std::string& f, const Applied& done,
                                 std::map<std::string, std::string>& names) {
  std::optional<Hash> made;
  Image im = r.image(f);
  if (im.present && im.kind == "file") {
    std::vector<Item> was = im.items;
    Assembler a{&s, s, im, {}};
    Hash h = a.file();
    names = std::move(a.names);
    for (size_t i = 0; i < im.items.size(); ++i) {
      const Item& x = im.items[i];
      if (x.type != 'd') continue;
      if (x.tree != was[i].tree || x.qname != was[i].qname || x.own != was[i].own || x.norm != was[i].norm ||
          x.lines != was[i].lines)
        r.set_derived(x);
    }
    if (h != im.hash) r.set_file_hash(f, h);
    made = h;
  }
  static const std::optional<FileRow> none;
  static const std::map<std::string, std::string> no_names;
  auto of = done.old_files.find(f);
  auto on = done.old_names.find(f);
  std::string before = encode_file(of == done.old_files.end() ? none : of->second), after = encode_file(r.file_row(f));
  if (before != after) r.log.push_back({"file", f, before, after});
  const auto& old = on == done.old_names.end() ? no_names : on->second;
  for (auto& [q, id] : names) {
    auto it = old.find(q);
    if (it == old.end() || it->second != id)
      r.log.push_back({"name", q, it == old.end() ? "" : present(it->second), present(id)});
  }
  for (auto& [q, id] : old)
    if (!names.count(q)) r.log.push_back({"name", q, present(id), ""});
  return made;
}

// Applies a plan to the rows, inside a transaction: files, then blocks (gone,
// then new and changed), then their order, then links and notes, and last each
// touched file's tree rebuilt from its rows. A row that no longer holds what
// the base had refuses the save, unless force is set (then the result wins).
class Applier {
 public:
  Applier(Store& s, Rows& r, const Plan& plan, const Namespace& base, const Namespace& result, bool force,
          bool check_rebuild)
      : s_(s), r_(r), plan_(plan), base_(base), result_(result), force_(force), check_(check_rebuild) {}

  Applied run() {
    for (auto& f : plan_.paths) {
      done_.old_files[f] = r_.file_row(f);
      done_.old_names[f] = r_.names(f);
    }
    for (auto& f : plan_.paths) file(f);
    for (auto& [id, ref] : plan_.b_ids)
      if (!plan_.m_ids.count(id)) gone(id, ref.item());
    for (auto& [id, ref] : plan_.m_ids) block(id, ref);
    order();
    links();
    for (auto& f : plan_.paths) rebuild(f);
    return std::move(done_);
  }

 private:
  static std::string shown(const Item& x) { return x.qname.empty() ? x.id : x.qname; }

  // A file's own row: there or not, blob or split, and its language.
  void file(const std::string& f) {
    const Image& bi = plan_.b.at(f);
    const Image& mi = plan_.m.at(f);
    auto cur = r_.file_row(f);
    // The file's rows, but for the blocks this save places somewhere and the
    // texts inside those.
    auto drop_blocks = [&] {
      for (auto& k : r_.rows_of_file(f)) {
        if (plan_.m_ids.count(k.id)) continue;
        if (k.type != 't') r_.delete_block(k.id);
        else if (!plan_.m_ids.count(k.okey)) r_.delete_row(k.id);  // okey: its container here
      }
    };
    auto as_base = [&] { return cur && cur->kind == bi.kind && cur->hash == bi.hash; };
    FileRow want{mi.kind, mi.lang, mi.kind == "blob" ? mi.hash : ""};
    if (!mi.present) {  // deleted
      if (!cur) return;
      if (!force_ && !(bi.present && as_base())) refuse(f, "was changed");
      drop_blocks();
      r_.del_file_row(f);
      return;
    }
    if (!bi.present) {  // new
      if (cur) {
        if (cur->kind == "blob" && mi.kind == "blob" && cur->hash == mi.hash) return;
        if (!force_) refuse(f, "was created");
        drop_blocks();
      }
      r_.put_file_row(f, want);
      return;
    }
    if (bi.kind != "file" || mi.kind != "file") {  // a blob changed, or the file is split differently now
      if (bi.kind == mi.kind && bi.hash == mi.hash) return;
      if (cur && cur->kind == mi.kind && mi.kind == "blob" && cur->hash == mi.hash) return;
      if (!force_ && !as_base()) refuse(f, cur ? "was changed" : "was removed");
      if (!cur || cur->kind == "file") drop_blocks();
      r_.put_file_row(f, want);
      return;
    }
    // A split file on both sides.
    if (!cur || cur->kind != "file") {
      if (!force_) refuse(f, cur ? "was changed" : "was removed");
      r_.put_file_row(f, want);
      return;
    }
    if (bi.lang == mi.lang || cur->lang == mi.lang) return;
    if (cur->lang != bi.lang && !force_) refuse(f, "was changed");
    r_.put_file_row(f, FileRow{"file", mi.lang, cur->hash});
  }

  // A block the result no longer has. The texts placed in it go with it.
  void gone(const std::string& id, const Item& bx) {
    auto cur = r_.block(id);
    if (!cur) return;
    auto kids = r_.kids(id);
    if (!force_) {
      if (!cur->same_content(bx) || cur->own != bx.own) refuse(shown(bx), "was changed");
      for (auto& k : kids)
        if (k.type != 't' && !plan_.b_ids.count(k.id)) refuse(shown(bx), "was added to");
    } else {
      for (auto& k : kids)
        if (k.type != 't' && !plan_.b_ids.count(k.id) && !plan_.m_ids.count(k.id)) r_.delete_subtree(k.id);
    }
    for (auto& k : kids)
      if (k.type == 't') r_.delete_row(k.id);
    r_.delete_block(id);
  }

  // A block of the result: new, or with other content, or in another
  // container than the base had it. Where it stands among the others there
  // is the layout's business (order).
  void block(const std::string& id, const Plan::Ref& ref) {
    const Item& mx = ref.item();
    const std::string& file = ref.im->path;
    auto bit = plan_.b_ids.find(id);
    auto cur = r_.block(id);
    auto add = [&] {
      r_.insert_block(mx, file, kAside, "");
      place_.insert(id);
    };
    if (bit == plan_.b_ids.end()) {  // new
      if (cur) {
        if (cur->same_content(mx) && cur->container == mx.container && cur->file == file) return;
        if (!force_) refuse(shown(mx), "was created");
        r_.delete_texts_in(id);
        r_.delete_block(id);
        restored_.insert(id);
      }
      add();
      return;
    }
    const Item& bx = bit->second.item();
    const std::string& old_file = bit->second.im->path;
    bool moved = bx.container != mx.container || old_file != file;
    if (!cur) {
      if (bx.same_content(mx) && !moved) return;  // not this writer's change: someone removed it
      if (!force_) refuse(shown(mx), "was removed");
      add();
      restored_.insert(id);
      return;
    }
    if (!bx.same_content(mx)) {
      if (!cur->same_content(mx)) {
        if (!cur->same_content(bx) && !force_) refuse(shown(mx), "was changed");
        r_.update_content(mx);
      }
    } else if ((bx.own != mx.own || bx.norm != mx.norm || bx.lines != mx.lines) && cur->own == bx.own) {
      r_.set_derived(mx);  // its own text changed through what is placed in it
    }
    if (moved && !(cur->container == mx.container && cur->file == file)) {
      if (!(cur->container == bx.container && cur->file == old_file) && !force_) refuse(shown(mx), "was moved");
      place_.insert(id);
    }
  }

  // A container of the result: its children as the result has them, and as
  // the base did (none: the container is not in the base).
  struct Scope {
    std::string container, file, name;
    const Image* mi = nullptr;
    const std::vector<int>* m = nullptr;
    const Image* bi = nullptr;
    const std::vector<int>* b = nullptr;
  };
  std::vector<Scope> scopes() const {
    std::vector<Scope> out;
    for (auto& f : plan_.paths) {
      const Image& mi = plan_.m.at(f);
      if (!mi.present || mi.kind != "file") continue;
      const Image& bi = plan_.b.at(f);
      bool based = bi.present && bi.kind == "file";
      out.push_back({mi.root(), f, f, &mi, &mi.top, based ? &bi : nullptr, based ? &bi.top : nullptr});
      for (auto& x : mi.items) {
        if (x.type != 'd') continue;
        auto in_b = plan_.b_ids.find(x.id);
        const Item* bx = in_b == plan_.b_ids.end() ? nullptr : &in_b->second.item();
        if (x.kids.empty() && (!bx || bx->kids.empty())) continue;
        out.push_back({x.id, f, shown(x), &mi, &x.kids, bx ? in_b->second.im : nullptr, bx ? &bx->kids : nullptr});
      }
    }
    return out;
  }

  // The layout. Blocks that need a place: the new and the moved, and those
  // whose order changed among the children the base already had there. They
  // are set aside first, so the neighbours looked up are the ones that stay.
  void order() {
    auto all = scopes();
    for (auto& sc : all) {
      if (!sc.b) continue;
      std::vector<std::string> stay_b, stay_m;
      for (int k : *sc.b) {
        const Item& x = sc.bi->items[k];
        if (x.type != 't' && !place_.count(x.id)) stay_b.push_back(x.id);
      }
      for (int k : *sc.m) {
        const Item& x = sc.mi->items[k];
        if (x.type != 't' && !place_.count(x.id)) stay_m.push_back(x.id);
      }
      auto kept = kept_in_order(stay_b, stay_m);
      std::set<std::string> was(stay_b.begin(), stay_b.end());
      for (auto& id : stay_m)
        if (!kept.count(id) && was.count(id)) place_.insert(id);
    }
    if (force_) {
      // The result wins: a container someone removed is put back when the
      // result places something in it. Children before their parents.
      for (auto it = all.rbegin(); it != all.rend(); ++it) {
        if (it->container == it->mi->root() || r_.is_def(it->container)) continue;
        bool needed = false;
        for (int k : *it->m) {
          const Item& x = it->mi->items[k];
          needed = needed || (x.type != 't' && place_.count(x.id));
        }
        if (!needed) continue;
        r_.insert_block(plan_.m_ids.at(it->container).item(), it->file, kAside, "");
        place_.insert(it->container);
        restored_.insert(it->container);
      }
    }
    for (auto& id : place_) r_.set_place(id, "", kAside, "");
    for (auto& sc : all) arrange(sc);
  }

  // A child of the base in a container, and where its text is among the rows.
  struct Old {
    bool text = false;
    std::string id, value;
    int first = -1, last = -1;  // its rows (texts that follow each other read as one); -1: not there as it was
    int lo = -1, hi = 0;        // where it was looked for: between these rows
  };
  // An entry of the result's order: a row that stays (a), a block to place
  // (p), a new text (n), or nothing of this save's (s).
  struct Out {
    char what = 's';
    std::string id, text;
    std::string k1, i1, k2, i2;  // a: the key and id of its first and of its last row
  };

  // Rows s.. that are unused texts and together read as text: the last of
  // them, or -1.
  static int match_at(const std::vector<Kid>& rows, const std::vector<char>& used, const std::string& text, int s,
                      int hi) {
    size_t off = 0;
    for (int j = s; j < hi && rows[j].type == 't' && !used[j]; ++j) {
      const std::string& t = rows[j].text;
      if (off + t.size() > text.size() || text.compare(off, t.size(), t) != 0) return -1;
      off += t.size();
      if (off == text.size()) return j;
    }
    return -1;
  }
  // The rows between lo and hi that read as text. end_first: the ones right
  // before hi are tried first (a text stays with the block after it when
  // something is added in front of it); then the first that fit.
  static bool find_text(const std::vector<Kid>& rows, std::vector<char>& used, const std::string& text, int lo, int hi,
                        bool end_first, int& first, int& last) {
    auto take = [&](int s, int e) {
      for (int j = s; j <= e; ++j) used[j] = 1;
      first = s;
      last = e;
      return true;
    };
    if (text.empty() || hi - lo < 2) return false;
    for (int s = hi - 1; end_first && s > lo && rows[s].type == 't' && !used[s]; --s)
      if (match_at(rows, used, text, s, hi) == hi - 1) return take(s, hi - 1);
    for (int s = lo + 1; s < hi; ++s) {
      int e = match_at(rows, used, text, s, hi);
      if (e >= 0) return take(s, e);
    }
    return false;
  }

  // Pairs of equal texts, in order: the longest such list (for short lists),
  // else the equal ones at both ends.
  static std::vector<int> same_texts(const std::vector<const std::string*>& b, const std::vector<const std::string*>& m) {
    std::vector<int> pair(m.size(), -1);
    size_t nb = b.size(), nm = m.size();
    if (nb * nm > 250000) {
      size_t i = 0;
      while (i < nb && i < nm && *b[i] == *m[i]) {
        pair[i] = (int)i;
        ++i;
      }
      size_t e = 0;
      while (e < nb - i && e < nm - i && *b[nb - 1 - e] == *m[nm - 1 - e]) {
        pair[nm - 1 - e] = (int)(nb - 1 - e);
        ++e;
      }
      return pair;
    }
    std::vector<std::vector<int>> len(nb + 1, std::vector<int>(nm + 1, 0));
    for (size_t i = nb; i-- > 0;)
      for (size_t j = nm; j-- > 0;)
        len[i][j] = *b[i] == *m[j] ? len[i + 1][j + 1] + 1 : std::max(len[i + 1][j], len[i][j + 1]);
    for (size_t i = 0, j = 0; i < nb && j < nm;) {
      if (*b[i] == *m[j]) {
        pair[j] = (int)i;
        ++i;
        ++j;
      } else if (len[i + 1][j] >= len[i][j + 1]) {
        ++i;
      } else {
        ++j;
      }
    }
    return pair;
  }

  // One container's layout: which of its texts stay, change or go, and a
  // place for every block and text that needs one. A run of them goes right
  // after the row before it that stays (as the rows have it now, whoever else
  // added there since); with none before, right before the one after; with
  // neither, at the end.
  void arrange(const Scope& sc) {
    const bool root = sc.container == sc.mi->root();
    const bool based = sc.b && !restored_.count(sc.container);
    const size_t nm = sc.m->size();
    auto mx = [&](size_t i) -> const Item& { return sc.mi->items[(*sc.m)[i]]; };
    bool touched = !based || sc.b->size() != nm;
    for (size_t i = 0; i < nm && !touched; ++i) {
      const Item& b = sc.bi->items[(*sc.b)[i]];
      const Item& m = mx(i);
      touched = b.type != m.type || (m.type == 't' ? b.text != m.text : b.id != m.id);
    }
    for (size_t i = 0; i < nm && !touched; ++i) touched = mx(i).type != 't' && place_.count(mx(i).id);
    if (!touched) return;
    if (!root && !r_.is_def(sc.container)) {
      if (!force_) refuse(sc.name, "was removed");
      return;
    }
    std::vector<Kid> rows = r_.kids(sc.container);
    std::map<std::string, int> at;  // the blocks among them
    for (size_t i = 0; i < rows.size(); ++i)
      if (rows[i].type != 't') at[rows[i].id] = (int)i;
    std::vector<char> used(rows.size(), 0);

    // What the writer started from here: the base's children, each text found
    // among the rows; without a base, the rows themselves.
    std::vector<Old> olds;
    if (based) {
      for (int k : *sc.b) {
        const Item& x = sc.bi->items[k];
        Old o;
        o.text = x.type == 't';
        o.id = x.id;
        if (o.text) o.value = x.text;
        olds.push_back(std::move(o));
      }
      int lo = -1;
      for (size_t i = 0; i < olds.size(); ++i) {
        Old& o = olds[i];
        if (!o.text) {
          auto it = at.find(o.id);
          if (it != at.end() && it->second > lo) lo = it->second;
          continue;
        }
        int hi = (int)rows.size();
        bool last_here = true;  // no other text of the base before the next block that is here
        for (size_t j = i + 1; j < olds.size(); ++j) {
          if (olds[j].text) {
            last_here = false;
            continue;
          }
          auto it = at.find(olds[j].id);
          if (it != at.end() && it->second > lo) {
            hi = it->second;
            break;
          }
        }
        o.lo = lo;
        o.hi = hi;
        if (find_text(rows, used, o.value, lo, hi, last_here, o.first, o.last)) lo = o.last;
      }
    } else {
      for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].type != 't') {
          Old o;
          o.id = rows[i].id;
          olds.push_back(std::move(o));
          continue;
        }
        used[i] = 1;
        if (!olds.empty() && olds.back().text) {
          olds.back().value += rows[i].text;
          olds.back().last = (int)i;
          continue;
        }
        Old o;
        o.text = true;
        o.value = rows[i].text;
        o.first = o.last = (int)i;
        olds.push_back(std::move(o));
      }
    }

    // The blocks both have here, in the same order in both: between two of
    // them the texts of the base are paired with the texts of the result.
    std::vector<std::string> ids_b, ids_m;
    for (auto& o : olds)
      if (!o.text && !place_.count(o.id)) ids_b.push_back(o.id);
    for (size_t i = 0; i < nm; ++i)
      if (mx(i).type != 't' && !place_.count(mx(i).id)) ids_m.push_back(mx(i).id);
    std::set<std::string> fixed = kept_in_order(ids_b, ids_m);

    std::vector<Out> out;
    auto stays = [&](int first, int last) {
      Out a;
      a.what = 'a';
      a.k1 = rows[first].okey;
      a.i1 = rows[first].id;
      a.k2 = rows[last].okey;
      a.i2 = rows[last].id;
      out.push_back(std::move(a));
    };
    auto block_entry = [&](const Item& x) {
      Out e;
      e.id = x.id;
      auto it = at.find(x.id);
      if (place_.count(x.id)) e.what = 'p';
      else if (it != at.end()) return stays(it->second, it->second);
      out.push_back(std::move(e));
    };
    auto fresh = [&](const std::string& text) {
      Out e;
      e.what = 'n';
      e.text = text;
      out.push_back(std::move(e));
    };
    size_t bi = 0, mi = 0;
    while (bi < olds.size() || mi < nm) {
      std::vector<size_t> bt, mt;
      for (; bi < olds.size() && !(!olds[bi].text && fixed.count(olds[bi].id)); ++bi)
        if (olds[bi].text) bt.push_back(bi);
      size_t m0 = mi;
      bool placed = false;
      for (; mi < nm && !(mx(mi).type != 't' && fixed.count(mx(mi).id)); ++mi) {
        if (mx(mi).type == 't') mt.push_back(mi);
        else placed = true;
      }
      std::vector<const std::string*> tb, tm;
      for (size_t k : bt) tb.push_back(&olds[k].value);
      for (size_t k : mt) tm.push_back(&mx(k).text);
      std::vector<int> same = same_texts(tb, tm);
      // partner[j]: the base text the j-th text of the result continues, or -1.
      std::vector<int> partner(mt.size(), -1);
      std::vector<char> kept_b(bt.size(), 0);
      for (size_t j = 0, pb = 0; j <= mt.size();) {
        size_t j2 = j;
        while (j2 < mt.size() && same[j2] < 0) ++j2;
        size_t b_end = j2 < mt.size() ? (size_t)same[j2] : bt.size();
        for (size_t k = 0; j + k < j2 && pb + k < b_end; ++k) {
          partner[j + k] = (int)(pb + k);
          kept_b[pb + k] = 1;
        }
        if (j2 < mt.size()) {
          partner[j2] = same[j2];
          kept_b[same[j2]] = 1;
        }
        pb = b_end + 1;
        j = j2 + 1;
      }
      // The base's texts the result no longer has here.
      for (size_t k = 0; k < bt.size(); ++k) {
        const Old& o = olds[bt[k]];
        if (kept_b[k] || o.first < 0) continue;
        for (int r = o.first; r <= o.last; ++r) r_.delete_row(rows[r].id);
      }
      size_t j = 0;
      for (size_t i = m0; i < mi; ++i) {
        const Item& x = mx(i);
        if (x.type != 't') {
          block_entry(x);
          continue;
        }
        int p = partner[j++];
        if (p < 0) {
          fresh(x.text);
          continue;
        }
        Old& o = olds[bt[p]];
        const std::string& was = o.value;
        if (was == x.text) {  // not this writer's text: it stays as the rows have it
          if (o.first >= 0) stays(o.first, o.last);
          else out.push_back(Out{});
          continue;
        }
        if (o.first < 0) {  // changed by this writer, and no longer there as it was
          int first = -1, last = -1;
          if (find_text(rows, used, x.text, o.lo, o.hi, true, first, last)) stays(first, last);  // already as the result has it
          else if (force_) fresh(x.text);
          else refuse(sc.name, "(a text between its blocks) was changed");
          continue;
        }
        // Text put in front of or behind a text, with blocks added here: the
        // old text is left as it is and the addition is a row of its own, so
        // writers adding at one place never rewrite the same row.
        if (placed && x.text.size() > was.size() && starts_with(x.text, was)) {
          stays(o.first, o.last);
          fresh(x.text.substr(was.size()));
        } else if (placed && x.text.size() > was.size() && ends_with(x.text, was)) {
          fresh(x.text.substr(0, x.text.size() - was.size()));
          stays(o.first, o.last);
        } else {
          r_.set_text(rows[o.first].id, x.text);
          for (int r = o.first + 1; r <= o.last; ++r) r_.delete_row(rows[r].id);
          stays(o.first, o.first);
        }
      }
      if (mi < nm) {  // the block that ends this stretch
        block_entry(mx(mi));
        ++mi;
        ++bi;
      } else if (bi < olds.size()) {
        ++bi;
      }
    }

    int before = -1;  // the last entry so far that has a place
    for (size_t i = 0; i < out.size();) {
      if (out[i].what == 'a') before = (int)i;
      if (out[i].what != 'p' && out[i].what != 'n') {
        ++i;
        continue;
      }
      std::vector<size_t> todo;
      size_t j = i;
      for (; j < out.size() && out[j].what != 'a'; ++j)
        if (out[j].what != 's') todo.push_back(j);
      std::string lo, hi;
      if (before >= 0) {
        lo = out[before].k2;
        hi = r_.next_key(sc.container, lo, out[before].i2);
      } else if (j < out.size()) {
        hi = out[j].k1;
        lo = r_.prev_key(sc.container, hi, out[j].i1);
      } else {
        lo = r_.last_key(sc.container);
      }
      auto keys = okey_spread(lo, hi, todo.size());
      for (size_t k = 0; k < todo.size(); ++k) {
        Out& e = out[todo[k]];
        if (e.what == 'p') {
          r_.set_place(e.id, sc.file, sc.container, keys[k]);
          r_.set_file_below(e.id, sc.file);
        } else {
          e.id = r_.insert_text(e.text, sc.file, sc.container, keys[k]);
        }
        e.what = 'a';
        e.k1 = e.k2 = keys[k];
        e.i1 = e.i2 = e.id;
        before = (int)todo[k];
      }
      i = j;
    }

    if (nm == 0) {  // nothing is placed in it now: whatever the rows still have there is not this writer's
      for (auto& k : r_.kids(sc.container)) {
        if (!force_) refuse(sc.name, "was added to");
        if (k.type == 't') r_.delete_row(k.id);
        else r_.delete_subtree(k.id);
      }
    }
  }

  // Test links, notes, ignore rules.
  void links() {
    for (auto& id : std::set<std::string>(r_.gone)) r_.drop_links(id);
    for (auto& [def, test] : plan_.tests_del) r_.set_test(def, test, false);
    for (auto& [def, test] : plan_.tests_add) {
      if (r_.is_def(def) && r_.is_def(test)) r_.set_test(def, test, true);
      else r_.adjusted = true;
    }
    auto value = [](const std::map<std::string, Hash>& m, const std::string& k) {
      auto it = m.find(k);
      return it == m.end() ? std::string() : it->second;
    };
    for (auto& def : plan_.attach_keys) {
      std::string b = value(base_.attach, def), m = value(result_.attach, def), cur = r_.attach(def);
      std::string wanted = m;
      if (!r_.is_def(def)) m.clear();
      else if (cur != b && cur != m && !force_) m = merge_attach(s_, b, m, cur);  // another writer's notes stay too
      if (m != wanted) r_.adjusted = true;
      r_.set_attach(def, m);
    }
    auto rule = [](const std::map<std::string, std::string>& m, const std::string& k) -> std::optional<std::string> {
      auto it = m.find(k);
      if (it == m.end()) return std::nullopt;
      return it->second;
    };
    for (auto& pat : plan_.ignore_keys) {
      auto b = rule(base_.git_ignore, pat), m = rule(result_.git_ignore, pat), cur = r_.ignore(pat);
      if (cur == m) continue;
      if (cur != b && !force_) refuse("the git-ignore rule " + pat, "was changed");
      r_.set_ignore(pat, m);
    }
  }

  // A touched file's tree, from its rows.
  void rebuild(const std::string& f) {
    std::map<std::string, std::string> names;
    auto h = rebuild_file(s_, r_, f, done_, names);
    if (h && check_) check(f, *h, names);
  }

  // Nobody else saved since the base was read, so the rows must rebuild the
  // very file the writer made, with the names it gave. Anything else is a
  // fault in this code: the save is abandoned rather than stored wrong.
  void check(const std::string& f, const Hash& h, const std::map<std::string, std::string>& names) const {
    auto want = plan_.canon.find(f);
    if (want == plan_.canon.end() || want->second != h)
      throw std::logic_error("internal error: the rows of " + f + " do not rebuild the file that was saved (#" +
                             short_hash(h) + " for #" + short_hash(want == plan_.canon.end() ? "" : want->second) +
                             "). Nothing was stored.");
    std::map<std::string, std::string> expect;
    std::string prefix = f + ":";
    for (auto it = result_.lineage.lower_bound(prefix); it != result_.lineage.end() && starts_with(it->first, prefix); ++it)
      expect[it->first] = it->second;
    if (expect != names)
      throw std::logic_error("internal error: the rows of " + f + " do not give the names that were saved. Nothing was stored.");
  }


  Store& s_;
  Rows& r_;
  const Plan& plan_;
  const Namespace& base_;
  const Namespace& result_;
  bool force_, check_;
  Applied done_;
  std::set<std::string> place_;     // blocks that get a new place
  std::set<std::string> restored_;  // containers written anew: what the rows had in them does not count
};

Applied apply_plan(Store& s, Rows& r, const Plan& plan, const Namespace& base, const Namespace& result, bool force,
                   bool check_rebuild) {
  return Applier(s, r, plan, base, result, force, check_rebuild).run();
}

void set_stamp(Store& s, const std::string& branch, long long gen) {
  Stmt st(s.db(), "INSERT OR REPLACE INTO wstate(branch, gen) VALUES (?, ?)");
  st.bind(1, branch).bind(2, gen).run();
}

long long now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

long long add_step(Repo& repo, long long gen, const std::string& step, const std::string& commit,
                   const std::string& message) {
  Store& s = repo.store();
  Stmt st(s.db(), "INSERT INTO wstep(branch, gen, time, step, commit_hash, agent, message) VALUES (?, ?, ?, ?, ?, ?, ?)");
  st.bind(1, repo.branch()).bind(2, gen).bind(3, now_seconds()).bind(4, step).bind(5, commit)
      .bind(6, repo.agent()).bind(7, message).run();
  long long id = 0;
  {
    Stmt last(s.db(), "SELECT last_insert_rowid()");
    if (last.step()) id = last.integer(0);
  }
  int keep = repo.config().history_keep;
  if (keep > 0) {
    Stmt old(s.db(), "SELECT id FROM wstep WHERE branch = ? ORDER BY id DESC LIMIT 1 OFFSET ?");
    old.bind(1, repo.branch()).bind(2, (long long)keep);
    if (old.step()) {
      long long last = old.integer(0);
      Stmt c(s.db(), "DELETE FROM wchange WHERE step IN (SELECT id FROM wstep WHERE branch = ? AND id <= ?)");
      c.bind(1, repo.branch()).bind(2, last).run();
      Stmt d(s.db(), "DELETE FROM wstep WHERE branch = ? AND id <= ?");
      d.bind(1, repo.branch()).bind(2, last).run();
    }
  }
  return id;
}

// The rows were written: the change count, the step with what it changed, who
// wrote what, this process's copy of the state, and the index of the touched
// files. t2 receives the time the index update began.
void seal(Repo& repo, Rows& r, const WorkStamp& stamp, const Applied& done, const std::vector<std::string>& paths,
          Namespace after, const std::vector<WorkChange>& targets, const WorkSaveOptions& opt, WorkSaved& out,
          long long& t2) {
  Store& s = repo.store();
  const std::string branch = repo.branch();
  out.changed = true;
  out.gen = stamp.gen + 1;
  out.files = paths;
  set_stamp(s, branch, out.gen);
  out.step = add_step(repo, out.gen, opt.step, "", opt.message);
  {
    Stmt c(s.db(), "INSERT INTO wchange(step, seq, kind, key, before, after) VALUES (?, ?, ?, ?, ?, ?)");
    long long seq = 0;
    for (auto& ch : r.log) {
      c.bind(1, out.step).bind(2, seq++).bind(3, ch.kind).bind(4, ch.key).bind(5, ch.before).bind(6, ch.after).run();
      c.reset();
    }
    Stmt o(s.db(), "INSERT OR REPLACE INTO wowner(branch, target, agent, step) VALUES (?, ?, ?, ?)");
    for (auto& t : targets) {
      o.bind(1, branch).bind(2, t.target).bind(3, repo.agent()).bind(4, out.step).run();
      o.reset();
    }
  }
  // The index follows: only the touched files differ from before. What they
  // were is all it needs of the previous state.
  Namespace previous;
  for (auto& [f, old] : done.old_files) {
    if (old) previous.files[f] = FileEntry{old->kind, old->hash};
    auto names = done.old_names.find(f);
    if (names != done.old_names.end())
      for (auto& [q, id] : names->second) previous.lineage[q] = id;
  }
  after.gen = out.gen;
  auto now = std::make_shared<const Namespace>(std::move(after));
  repo.adopt_work(now);
  t2 = now_ms();
  if (stamp.exists) rebuild_index(repo, &previous, now.get(), &paths);
  else rebuild_index(repo, nullptr, now.get());
}

}  // namespace

// ------------------------------------------------------------ reading

WorkStamp work_rows_stamp(const Store& s, const std::string& branch) {
  Stmt st(s.db(), "SELECT gen FROM wstate WHERE branch = ?");
  st.bind(1, branch);
  if (!st.step()) return {};
  return WorkStamp{true, st.integer(0)};
}

Namespace work_rows_load(const Store& s, const std::string& branch) {
  Namespace n;
  {
    Stmt st(s.db(), "SELECT path, kind, hash FROM wfile WHERE branch = ?");
    st.bind(1, branch);
    while (st.step()) n.files[st.text(0)] = FileEntry{st.text(1), st.text(2)};
  }
  {
    Stmt st(s.db(), "SELECT qname, id FROM wblock WHERE branch = ? AND type = 'd' AND substr(id, 1, 1) <> '?'");
    st.bind(1, branch);
    while (st.step()) n.lineage[st.text(0)] = st.text(1);
  }
  {
    Stmt st(s.db(), "SELECT def, test FROM wtest WHERE branch = ?");
    st.bind(1, branch);
    while (st.step()) n.tests[st.text(0)].insert(st.text(1));
  }
  {
    Stmt st(s.db(), "SELECT def, hash FROM wattach WHERE branch = ?");
    st.bind(1, branch);
    while (st.step()) n.attach[st.text(0)] = st.text(1);
  }
  {
    Stmt st(s.db(), "SELECT pattern, why FROM wignore WHERE branch = ?");
    st.bind(1, branch);
    while (st.step()) n.git_ignore[st.text(0)] = st.text(1);
  }
  return n;
}

// ------------------------------------------------------------ saving

WorkSaved work_rows_save(Repo& repo, const Namespace* base_in, const Namespace& result, const WorkSaveOptions& opt) {
  Store& s = repo.store();
  const std::string branch = repo.branch();
  WorkSaved out;
  Plan plan;
  long long t0 = now_ms(), t1 = t0, t2 = t0;
  // Before the write lock: reading objects, working out what changed, and
  // the copy of the result that becomes the state when nobody else saved.
  Namespace after;
  if (base_in) {
    plan = make_plan(s, *base_in, result, opt.owners);
    after = result;
    after.base.reset();
  }
  s.transaction([&] {
    t1 = now_ms();
    WorkStamp stamp = work_rows_stamp(s, branch);
    Rows r(s, branch);
    Namespace loaded;
    const Namespace* base = base_in;
    bool contended = false;
    if (!base) {  // a replacement: against the rows as they are now
      loaded = stamp.exists ? work_rows_load(s, branch) : Namespace{};
      base = &loaded;
      plan = make_plan(s, loaded, result, opt.owners);
    } else if (!stamp.exists) {  // the base was HEAD's namespace: its rows are written first
      Plan first = make_plan(s, Namespace{}, *base, false);  // HEAD's rows: written by nobody here
      Rows quiet(s, branch);
      apply_plan(s, quiet, first, Namespace{}, *base, true, true);
    } else {
      contended = base->gen != stamp.gen;
    }
    out.gen = stamp.gen;
    Applied done = apply_plan(s, r, plan, *base, result, opt.force, !contended);
    if (r.writes == 0) {  // everything it wanted was already there
      if (!stamp.exists) {
        Namespace read = work_rows_load(s, branch);
        set_stamp(s, branch, 0);
        read.gen = 0;
        auto now = std::make_shared<const Namespace>(std::move(read));
        repo.adopt_work(now);
        rebuild_index(repo, nullptr, now.get());
      }
      t2 = now_ms();
      return;
    }
    // The state now. When nobody else saved since the base was read it is the
    // result itself, each touched file at the tree its rows rebuilt (checked
    // above); otherwise the rows are read.
    if (!contended && !r.adjusted) {
      if (!base_in) {
        after = result;
        after.base.reset();
      }
      for (auto& f : plan.paths) {
        auto row = r.file_row(f);
        if (row) after.files[f] = FileEntry{row->kind, row->hash};
        else after.files.erase(f);
      }
    } else {
      after = work_rows_load(s, branch);
    }
    seal(repo, r, stamp, done, plan.paths, std::move(after), plan.targets, opt, out, t2);
  });
  long long t3 = now_ms();
  out.plan_ms = t1 - t0;
  out.write_ms = t2 - t1;
  out.index_ms = out.changed ? t3 - t2 : 0;
  return out;
}

// ------------------------------------------------------------ layout

std::vector<LayoutRow> work_rows_layout(Repo& repo, const std::string& file) {
  repo.work_ns_hash();  // a branch without rows gets them
  Store& s = repo.store();
  std::vector<LayoutRow> out;
  s.snapshot([&] {
    Rows r(s, repo.branch());
    Image im = r.image(file);
    if (!im.present) throw std::runtime_error("no file " + file);
    if (im.kind != "file") throw std::runtime_error(file + " is not split into blocks");
    std::function<void(const std::vector<int>&, int, const std::string&)> walk =
        [&](const std::vector<int>& kids, int depth, const std::string& container) {
          for (int k : kids) {
            const Item& x = im.items[k];
            LayoutRow row;
            row.id = x.id;
            row.type = x.type;
            row.container = container;
            row.depth = depth;
            row.kind = x.kind;
            row.name = x.name;
            row.qname = x.qname;
            if (x.type == 't') row.text = x.text;
            else if (x.type == 'f') row.text = load_frag(s, x.frag).text;
            else if (x.kids.empty()) row.text = x.text;
            row.holds = x.kids.size();
            out.push_back(std::move(row));
            if (x.type == 'd') walk(x.kids, depth + 1, x.id);
          }
        };
    walk(im.top, 0, "");
  });
  return out;
}

std::string work_row_file(Repo& repo, const std::string& id) {
  repo.work_ns_hash();  // a branch without rows gets them
  Stmt st(repo.store().db(), "SELECT file FROM wplace WHERE branch = ? AND block = ? AND container <> ?");
  st.bind(1, repo.branch()).bind(2, id).bind(3, std::string(kAside));
  return st.step() ? st.text(0) : std::string();
}

WorkSaved work_rows_move(Repo& repo, const std::vector<WorkMove>& moves, const WorkSaveOptions& opt,
                         const MoveGuard& guard) {
  Store& s = repo.store();
  const std::string branch = repo.branch();
  WorkSaved out;
  long long t0 = now_ms(), t1 = t0, t2 = t0;
  Namespace base = repo.work_ns();  // a branch without rows gets them here
  base.base.reset();
  s.transaction([&] {
    t1 = now_ms();
    WorkStamp stamp = work_rows_stamp(s, branch);
    if (!stamp.exists) throw std::runtime_error("the working state has no rows to move");
    out.gen = stamp.gen;
    Rows r(s, branch);
    Applied done;
    std::vector<std::string> paths;
    auto name_of = [&](const std::string& container, const std::string& file) {
      if (container == "f:" + file) return file;
      auto c = r.block(container);
      return c ? (c->qname.empty() ? c->id : c->qname) : container;
    };
    for (auto& mv : moves) {
      // The rows to move, as they are now.
      std::vector<BlockRow> blocks;
      std::set<std::string> moving;
      for (auto& id : mv.blocks) {
        if (!moving.insert(id).second) continue;
        auto b = r.block(id);
        if (!b || b->container == kAside) throw std::runtime_error("no block " + id + " in the working state");
        blocks.push_back(std::move(*b));
      }
      if (blocks.empty()) throw std::runtime_error("nothing to move was named");
      const std::string file = blocks[0].file;
      for (auto& b : blocks)
        if (b.file != file) throw std::runtime_error("the blocks to move are in different files: " + file + " and " + b.file);
      if (!done.old_files.count(file)) {
        done.old_files[file] = r.file_row(file);
        done.old_names[file] = r.names(file);
        paths.push_back(file);
      }
      // Where they go: a container, and a position among the rows there that
      // do not move.
      std::string dest;
      std::vector<Kid> there;
      size_t at = 0;
      auto others = [&](const std::string& container) {
        std::vector<Kid> v;
        for (auto& k : r.kids(container))
          if (!moving.count(k.id)) v.push_back(std::move(k));
        return v;
      };
      if (mv.where == WorkMove::Before || mv.where == WorkMove::After) {
        auto a = r.block(mv.anchor);
        if (!a || a->container == kAside) throw std::runtime_error("no block " + mv.anchor + " to move next to");
        if (a->file != file) throw std::runtime_error("a block is moved within its file: " + mv.anchor + " is in " + a->file);
        if (moving.count(a->id)) throw std::runtime_error("a block cannot be moved next to itself");
        for (std::string c = a->container; c != "f:" + file;) {  // not into something that moves
          if (moving.count(c)) throw std::runtime_error("a block cannot be moved into itself");
          auto up = r.block(c);
          if (!up) break;
          c = up->container;
        }
        dest = a->container;
        there = others(dest);
        for (at = 0; at < there.size() && there[at].id != a->id; ++at) {
        }
        if (mv.where == WorkMove::After) ++at;
      } else {
        dest = blocks[0].container;
        for (auto& b : blocks)
          if (b.container != dest)
            throw std::runtime_error("to move blocks up or down they must be in one place; these are not. Name the row "
                                     "to put them before or after instead");
        std::vector<Kid> all = r.kids(dest);
        for (auto& k : all) {
          if (moving.count(k.id)) break;
          ++at;
        }
        there = others(dest);
        for (int step = 0; step < std::max(1, mv.steps); ++step) {
          bool up = mv.where == WorkMove::Up;
          if (up && at > 0) {
            --at;
            continue;
          }
          if (!up && at < there.size()) {
            ++at;
            continue;
          }
          if (dest == "f:" + file) break;  // the top or the end of the file
          auto c = r.block(dest);          // past the edge of its container: out of it
          if (!c) break;
          std::string inner = dest;
          dest = c->container;
          there = others(dest);
          for (at = 0; at < there.size() && there[at].id != inner; ++at) {
          }
          if (!up) ++at;
        }
      }
      for (auto& b : blocks) {
        if (b.type == 'f' && b.container != dest)
          throw std::runtime_error("a fragment stays in its definition: " + b.id);
        if (guard.block) {
          MoveFacts facts;
          facts.file = file;
          facts.id = b.id;
          facts.type = b.type;
          facts.name = b.qname;
          facts.from = b.container == "f:" + file ? "" : b.container;
          facts.to = dest == "f:" + file ? "" : dest;
          facts.from_name = name_of(b.container, file);
          facts.to_name = name_of(dest, file);
          guard.block(facts);
        }
      }
      // Already there, in that order: nothing to write.
      std::vector<std::string> want, have;
      for (size_t i = 0; i <= there.size(); ++i) {
        if (i == at)
          for (auto& b : blocks) want.push_back(b.id);
        if (i < there.size()) want.push_back(there[i].id);
      }
      for (auto& k : r.kids(dest)) have.push_back(k.id);
      if (want == have) continue;
      std::string lo = at > 0 ? there[at - 1].okey : std::string();
      std::string hi = at < there.size() ? there[at].okey : std::string();
      auto keys = okey_spread(lo, hi, blocks.size());
      for (size_t k = 0; k < blocks.size(); ++k) r.set_place(blocks[k].id, file, dest, keys[k]);
    }
    if (r.writes == 0) {
      t2 = now_ms();
      return;
    }
    // Only placement rows were written. The trees follow from the rows.
    bool contended = base.gen != stamp.gen;
    Namespace after = contended ? Namespace{} : base;
    Namespace was, is;  // the touched files before and after, for who changed what
    for (auto& f : paths) {
      std::map<std::string, std::string> names;
      rebuild_file(s, r, f, done, names);
      auto old = done.old_files[f];
      auto row = r.file_row(f);
      if (old) was.files[f] = FileEntry{old->kind, old->hash};
      for (auto& [q, id] : done.old_names[f]) was.lineage[q] = id;
      if (row) is.files[f] = FileEntry{row->kind, row->hash};
      for (auto& [q, id] : names) is.lineage[q] = id;
      std::map<std::string, std::string> name_was;  // id -> name
      for (auto& [q, id] : done.old_names[f]) name_was[id] = q;
      for (auto& [q, id] : names) {
        auto it = name_was.find(id);
        if (it == name_was.end() || it->second == q) continue;
        if (guard.renamed) guard.renamed(id, it->second, q);
        out.renamed.emplace_back(it->second, q);
      }
      if (contended) continue;
      if (row) after.files[f] = FileEntry{row->kind, row->hash};
      for (auto& [q, id] : done.old_names[f]) after.lineage.erase(q);
      for (auto& [q, id] : names) after.lineage[q] = id;
    }
    if (contended) after = work_rows_load(s, branch);
    seal(repo, r, stamp, done, paths, std::move(after), changes_between(s, was, is), opt, out, t2);
  });
  long long t3 = now_ms();
  out.plan_ms = t1 - t0;
  out.write_ms = t2 - t1;
  out.index_ms = out.changed ? t3 - t2 : 0;
  return out;
}

// ------------------------------------------------------------ history

long long work_rows_record(Repo& repo, const std::string& step, const std::string& commit, const std::string& message) {
  Store& s = repo.store();
  long long id = 0;
  s.transaction([&] {
    WorkStamp stamp = work_rows_stamp(s, repo.branch());
    id = add_step(repo, stamp.gen, step, commit, message);
  });
  return id;
}

Namespace work_rows_at(Repo& repo, long long step_id) {
  Store& s = repo.store();
  Namespace n;
  s.snapshot([&] {
    {
      Stmt st(s.db(), "SELECT branch FROM wstep WHERE id = ?");
      st.bind(1, step_id);
      if (!st.step()) throw std::runtime_error("no history entry @" + std::to_string(step_id) + " (it may have been pruned)");
      if (st.text(0) != repo.branch())
        throw std::runtime_error("history entry @" + std::to_string(step_id) + " is on branch " + st.text(0));
    }
    n = work_rows_load(s, repo.branch());
    Stmt st(s.db(), "SELECT c.kind, c.key, c.before FROM wchange c JOIN wstep t ON t.id = c.step "
                    "WHERE t.branch = ? AND t.id > ? ORDER BY c.step DESC, c.seq DESC");
    st.bind(1, repo.branch()).bind(2, step_id);
    while (st.step()) {
      std::string kind = st.text(0), key = st.text(1), before = st.text(2);
      bool had = !before.empty();
      std::string v = had ? before.substr(1) : std::string();
      if (kind == "file") {
        if (!had) n.files.erase(key);
        else n.files[key] = FileEntry{v.substr(0, v.find(' ')), v.substr(v.find(' ') + 1)};
      } else if (kind == "name") {
        if (!had) n.lineage.erase(key);
        else n.lineage[key] = v;
      } else if (kind == "test") {
        std::string def = key.substr(0, key.find(' ')), test = key.substr(key.find(' ') + 1);
        if (had) n.tests[def].insert(test);
        else {
          auto it = n.tests.find(def);
          if (it != n.tests.end()) {
            it->second.erase(test);
            if (it->second.empty()) n.tests.erase(it);
          }
        }
      } else if (kind == "notes") {
        if (!had) n.attach.erase(key);
        else n.attach[key] = v;
      } else if (kind == "ignore") {
        if (!had) n.git_ignore.erase(key);
        else n.git_ignore[key] = v;
      }
    }
  });
  return n;
}

std::map<std::string, std::string> work_rows_owners(Repo& repo, const std::vector<std::string>& targets) {
  std::map<std::string, std::string> by;
  Stmt st(repo.store().db(), "SELECT agent FROM wowner WHERE branch = ? AND target = ?");
  for (auto& t : targets) {
    st.bind(1, repo.branch()).bind(2, t);
    if (st.step()) by[t] = st.text(0);
    st.reset();
  }
  return by;
}

// ------------------------------------------------------------ checking

std::vector<std::string> work_rows_check(Repo& repo) {
  Store& s = repo.store();
  std::vector<std::string> wrong;
  s.snapshot([&] {
    Rows r(s, repo.branch());
    std::vector<std::string> paths;
    {
      Stmt st(s.db(), "SELECT path FROM wfile WHERE branch = ? AND kind = 'file'");
      st.bind(1, repo.branch());
      while (st.step()) paths.push_back(st.text(0));
    }
    size_t placed = 0;
    for (auto& f : paths) {
      try {
        Image im = r.image(f);
        std::vector<Item> was = im.items;
        placed += im.items.size();
        Assembler a{nullptr, s, im, {}};
        Hash h = a.file();
        if (h != im.hash) wrong.push_back(f + ": rows rebuild #" + short_hash(h) + ", recorded #" + short_hash(im.hash));
        for (auto& x : im.items) {
          if (x.type == 'd' && !x.text.empty() && !x.kids.empty())
            wrong.push_back(f + ": " + x.qname + " has text in its own row and blocks placed in it");
          if (x.type != 'd' && !x.kids.empty())
            wrong.push_back(f + ": blocks are placed in " + x.id + ", which is not a definition");
          if (x.type == 't' && x.text.empty()) wrong.push_back(f + ": text row " + x.id + " is empty");
        }
        for (size_t i = 0; i < im.items.size(); ++i)
          if (im.items[i].type == 'd' && (im.items[i].tree != was[i].tree || im.items[i].qname != was[i].qname))
            wrong.push_back(f + ": " + im.items[i].qname + " is recorded as " + was[i].qname + " #" + short_hash(was[i].tree));
      } catch (std::exception& e) {
        wrong.push_back(f + ": " + e.what());
      }
    }
    Stmt st(s.db(), "SELECT count(*) FROM wplace WHERE branch = ?");
    st.bind(1, repo.branch());
    if (st.step() && (size_t)st.integer(0) != placed)
      wrong.push_back(std::to_string(st.integer(0) - (long long)placed) + " blocks are placed in no file");
  });
  return wrong;
}

}  // namespace hs
