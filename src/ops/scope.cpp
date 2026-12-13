#include "ops/scope.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>

#include "core/util.h"
#include "lang/lang.h"
#include "ops/build.h"
#include "ops/diff.h"
#include "ops/locks.h"
#include "ops/query.h"

namespace hs {
namespace {

const std::vector<Part> kNoParts;

// One piece of a scope (a file's crumbtrail, or a definition's parts): a line
// of its own text, a fragment, or a child definition.
struct Token {
  enum Type { Line, Frag, Child } type = Line;
  std::string text;     // Line: the text with its line ending
  Hash hash;            // Frag, Child
  std::string lineage;  // Child ("?<qname>" when the namespace has no id for it)
  std::string path;     // Child: its path in the file, "Server.handle"
  bool blank() const { return type == Line && trim(text).empty(); }
  // Pieces align on this: a child by who it is, whatever its text is now.
  std::string code() const { return type == Line ? "T" + text : type == Frag ? "F" + hash : "C" + lineage; }
};

// Where a scope is: the namespace, the file, and the path of the definition
// in it ("" for the file itself).
struct Side {
  const Namespace* ns = nullptr;
  std::string file, path;
};

std::vector<Token> tokens(const Store& s, const std::vector<Part>& parts, const Side& at) {
  std::vector<Token> out;
  std::map<std::string, int> seen;
  for (auto& p : parts) {
    if (p.type == Part::Text) {
      for (auto& l : split_lines(p.text)) {
        Token t;
        t.text = l;
        out.push_back(std::move(t));
      }
    } else if (p.type == Part::Frag) {
      Token t;
      t.type = Token::Frag;
      t.hash = p.hash;
      out.push_back(std::move(t));
    } else {
      Def d = load_def(s, p.hash);
      std::string name = member_name(d.name, ++seen[d.name]);
      Token t;
      t.type = Token::Child;
      t.hash = p.hash;
      t.path = at.path.empty() ? name : at.path + "." + name;
      std::string q = qualify(at.file, t.path);
      auto it = at.ns->lineage.find(q);
      t.lineage = it != at.ns->lineage.end() ? it->second : "?" + q;
      out.push_back(std::move(t));
    }
  }
  return out;
}

struct Op {
  char op;   // ' ' in both, '-' only before, '+' only after
  int a, b;  // index in each token list, -1 when absent
};

std::vector<Op> align(const std::vector<Token>& a, const std::vector<Token>& b) {
  std::vector<std::string> ca, cb;
  for (auto& t : a) ca.push_back(t.code());
  for (auto& t : b) cb.push_back(t.code());
  std::vector<Op> out;
  for (auto& o : diff_lines(ca, cb)) out.push_back({o.op, o.a, o.b});
  return out;
}

// Every lineage id of a namespace, built when first asked for.
class Ids {
 public:
  explicit Ids(const Namespace& n) : n_(n) {}
  bool has(const std::string& id) {
    if (!ids_) {
      ids_.emplace();
      for (auto& [q, i] : n_.lineage) ids_->insert(i);
    }
    return ids_->count(id) > 0;
  }

 private:
  const Namespace& n_;
  std::optional<std::set<std::string>> ids_;
};

// Lists what differs between two namespaces, one entry per target.
class Lister {
 public:
  Lister(const Store& s, const Namespace& a, const Namespace& b) : s_(s), a_(a), b_(b), a_ids_(a), b_ids_(b) {}
  std::vector<WorkChange> out;

  void add(const std::string& target, const std::string& kind, const std::string& name, const std::string& file) {
    if (seen_.insert(target).second) out.push_back({target, kind, name, file, ""});
  }

  // A definition that is only on one side, and everything in it.
  void whole(const Token& t, const Side& at, bool added) {
    std::string q = qualify(at.file, t.path);
    if (added ? a_ids_.has(t.lineage) : b_ids_.has(t.lineage)) {
      if (added) add(t.lineage, "moved", q, at.file);  // a removed one that moved is listed where it is now
    } else {
      add(t.lineage, added ? "added" : "removed", q, at.file);
    }
    Side in{at.ns, at.file, t.path};
    for (auto& c : tokens(s_, load_def(s_, t.hash).parts, in))
      if (c.type == Token::Child) whole(c, in, added);
  }

  // The same definition on both sides, with different content.
  void pair(const Token& ta, const Side& sa, const Token& tb, const Side& sb) {
    Def da = load_def(s_, ta.hash), db = load_def(s_, tb.hash);
    std::string q = qualify(sb.file, tb.path);
    if (da.name != db.name || da.kind != db.kind) add(tb.lineage, "renamed", q, sb.file);
    scope(da.parts, Side{sa.ns, sa.file, ta.path}, db.parts, Side{sb.ns, sb.file, tb.path}, tb.lineage, "changed", q);
  }

  void scope(const std::vector<Part>& a, const Side& sa, const std::vector<Part>& b, const Side& sb,
             const std::string& own, const std::string& own_kind, const std::string& own_name) {
    auto ta = tokens(s_, a, sa), tb = tokens(s_, b, sb);
    std::map<std::string, int> in_a, in_b;
    for (size_t i = 0; i < ta.size(); ++i)
      if (ta[i].type == Token::Child) in_a[ta[i].lineage] = (int)i;
    for (size_t i = 0; i < tb.size(); ++i)
      if (tb[i].type == Token::Child) in_b[tb[i].lineage] = (int)i;
    bool own_changed = false;
    for (auto& o : align(ta, tb)) {
      if (o.op == ' ') {
        if (ta[o.a].type == Token::Child && ta[o.a].hash != tb[o.b].hash) pair(ta[o.a], sa, tb[o.b], sb);
        continue;
      }
      const Token& t = o.op == '-' ? ta[o.a] : tb[o.b];
      if (t.type != Token::Child) {
        if (!t.blank()) own_changed = true;  // spacing alone is not a change
        continue;
      }
      if (o.op == '-') {
        if (!in_b.count(t.lineage)) whole(t, sa, false);
        continue;
      }
      auto it = in_a.find(t.lineage);
      if (it == in_a.end()) {
        whole(t, sb, true);
        continue;
      }
      add(t.lineage, "moved", qualify(sb.file, t.path), sb.file);
      if (ta[it->second].hash != t.hash) pair(ta[it->second], sa, t, sb);
    }
    if (own_changed) add(own, own_kind, own_name, sb.file);
  }

  // One path, in either namespace.
  void file(const std::string& f) {
    auto ia = a_.files.find(f), ib = b_.files.find(f);
    bool in_a = ia != a_.files.end(), in_b = ib != b_.files.end();
    if (!in_a && !in_b) return;
    if (!in_b) return add("file:" + f, "deleted file", f, f);
    if (in_a && ia->second.kind == ib->second.kind && ia->second.hash == ib->second.hash) return;
    if (ib->second.kind != "file" || (in_a && ia->second.kind != "file")) return add("file:" + f, in_a ? "file" : "new file", f, f);
    if (!in_a) add("file:" + f, "new file", f, f);
    scope(in_a ? load_file(s_, ia->second.hash).parts : kNoParts, Side{&a_, f, ""}, load_file(s_, ib->second.hash).parts,
          Side{&b_, f, ""}, "module:" + f, "module code", f);
  }

  void files() {
    for (auto& [f, e] : b_.files) file(f);
    for (auto& [f, e] : a_.files)
      if (!b_.files.count(f)) file(f);
  }

  // Test links, notes and git-ignore rules.
  void maps() {
    for (auto& [id, tests] : b_.tests) {
      auto it = a_.tests.find(id);
      if (it == a_.tests.end() || it->second != tests) add("tests:" + id, "test links", name_of(id), file_of(id));
    }
    for (auto& [id, tests] : a_.tests)
      if (!b_.tests.count(id)) add("tests:" + id, "test links", name_of(id), file_of(id));
    for (auto& [id, h] : b_.attach) {
      auto it = a_.attach.find(id);
      if (it == a_.attach.end() || it->second != h) add("notes:" + id, "notes", name_of(id), file_of(id));
    }
    for (auto& [id, h] : a_.attach)
      if (!b_.attach.count(id)) add("notes:" + id, "notes", name_of(id), file_of(id));
    for (auto& [p, why] : b_.git_ignore) {
      auto it = a_.git_ignore.find(p);
      if (it == a_.git_ignore.end() || it->second != why) add("ignore:" + p, "git-ignore rule", p, "");
    }
    for (auto& [p, why] : a_.git_ignore)
      if (!b_.git_ignore.count(p)) add("ignore:" + p, "git-ignore rule", p, "");
  }

 private:
  std::string name_of(const std::string& id) {
    if (!names_) {
      names_.emplace();
      for (auto& [q, i] : a_.lineage) (*names_)[i] = q;
      for (auto& [q, i] : b_.lineage) (*names_)[i] = q;
    }
    auto it = names_->find(id);
    return it == names_->end() ? id : it->second;
  }
  std::string file_of(const std::string& id) {
    std::string q = name_of(id);
    auto colon = q.find(':');
    return colon == std::string::npos ? "" : q.substr(0, colon);
  }

  const Store& s_;
  const Namespace& a_;
  const Namespace& b_;
  Ids a_ids_, b_ids_;
  std::set<std::string> seen_;
  std::optional<std::map<std::string, std::string>> names_;
};

// A definition placed in a composed file, for its lineage entries.
struct Node {
  std::string lineage;
  bool whole = true;  // as it is on one side: its members keep that side's ids
  const Namespace* from = nullptr;
  std::string from_file, from_path;
  std::vector<Node> kids;  // when put together here, one per child definition in order
};

// Puts a scope together: the base's pieces, with the taken changes of work.
class Composer {
 public:
  Composer(Store& s, const Namespace& a, const Namespace& b, const std::set<std::string>& take)
      : s_(s), a_(a), b_(b), take_(take), a_ids_(a) {}

  std::vector<Part> scope(const std::vector<Part>& a, const Side& sa, const std::vector<Part>& b, const Side& sb,
                          const std::string& own, std::vector<Node>& nodes) {
    auto ta = tokens(s_, a, sa), tb = tokens(s_, b, sb);
    std::map<std::string, int> in_a;
    for (size_t i = 0; i < ta.size(); ++i)
      if (ta[i].type == Token::Child) in_a[ta[i].lineage] = (int)i;
    auto ops = align(ta, tb);
    const bool own_taken = take_.count(own) > 0;
    // Every piece but blank lines: a removal or an addition happens when its change is taken.
    std::vector<int> keep(ops.size(), -1);
    for (size_t i = 0; i < ops.size(); ++i) {
      const Op& o = ops[i];
      if (o.op == ' ') {
        keep[i] = 1;
        continue;
      }
      const Token& t = o.op == '-' ? ta[o.a] : tb[o.b];
      if (t.blank()) continue;
      bool taken = t.type == Token::Child ? take_.count(t.lineage) > 0 : own_taken;
      keep[i] = (o.op == '+') == taken ? 1 : 0;
    }
    // Blank lines go with the nearest decided piece of their side in the same run of changes.
    std::vector<int> decided = keep;
    for (size_t i = 0; i < ops.size();) {
      if (ops[i].op == ' ') {
        ++i;
        continue;
      }
      size_t j = i;
      while (j < ops.size() && ops[j].op != ' ') ++j;
      bool has_a = false, has_b = false, kept_a = false, kept_b = false;
      for (size_t k = i; k < j; ++k) {
        if (decided[k] < 0) continue;
        if (ops[k].op == '-') has_a = true, kept_a = kept_a || decided[k] == 1;
        else has_b = true, kept_b = kept_b || decided[k] == 1;
      }
      for (size_t k = i; k < j; ++k) {
        if (decided[k] >= 0) continue;
        char side = ops[k].op;
        int d = -1;
        for (size_t m = k + 1; m < j && d < 0; ++m)
          if (ops[m].op == side && decided[m] >= 0) d = decided[m];
        for (size_t m = k; m > i && d < 0; --m)
          if (ops[m - 1].op == side && decided[m - 1] >= 0) d = decided[m - 1];
        if (d < 0) d = side == '+' ? (has_a ? !kept_a : 1) : (has_b ? !kept_b : 0);
        keep[k] = d;
      }
      i = j;
    }
    std::vector<Part> parts;
    for (size_t i = 0; i < ops.size(); ++i) {
      if (keep[i] != 1) continue;
      const Op& o = ops[i];
      const Token& t = o.op == '-' ? ta[o.a] : tb[o.b];
      if (t.type == Token::Line) {
        if (!parts.empty() && parts.back().type == Part::Text) parts.back().text += t.text;
        else parts.push_back(Part{Part::Text, t.text, {}});
        continue;
      }
      if (t.type == Token::Frag) {
        parts.push_back(Part{Part::Frag, {}, t.hash});
        continue;
      }
      Node node;
      Hash h;
      if (o.op == ' ') {
        h = pair(ta[o.a], sa, tb[o.b], sb, node);
      } else if (o.op == '-') {
        h = as_is(t, sa, node);  // its removal or move is not taken: it stays where the base has it
      } else {
        auto it = in_a.find(t.lineage);
        if (it != in_a.end()) h = pair(ta[it->second], sa, t, sb, node);  // moved within this scope
        else if (a_ids_.has(t.lineage)) h = as_is(t, sb, node);           // moved here from elsewhere
        else h = added(t, sb, node);
      }
      parts.push_back(Part{Part::Def, {}, h});
      nodes.push_back(std::move(node));
    }
    return parts;
  }

 private:
  enum Mix { None, All, Some };
  Mix mix(const std::vector<WorkChange>& changes) const {
    size_t n = 0;
    for (auto& c : changes) n += take_.count(c.target);
    return n == 0 ? None : n == changes.size() ? All : Some;
  }

  Hash as_is(const Token& t, const Side& at, Node& node) {
    node.lineage = t.lineage;
    node.whole = true;
    node.from = at.ns;
    node.from_file = at.file;
    node.from_path = t.path;
    return t.hash;
  }

  Hash finish(Def d) {
    if (const Language* lang = language_by_name(d.lang)) return finish_def(s_, *lang, std::move(d));
    return put_def(s_, d);
  }

  Hash pair(const Token& ta, const Side& sa, const Token& tb, const Side& sb, Node& node) {
    if (ta.hash == tb.hash) return as_is(ta, sa, node);
    Lister l(s_, a_, b_);
    l.pair(ta, sa, tb, sb);
    Mix m = mix(l.out);
    if (m == None) return as_is(ta, sa, node);
    if (m == All) return as_is(tb, sb, node);
    Def da = load_def(s_, ta.hash), db = load_def(s_, tb.hash);
    Def d = take_.count(tb.lineage) ? db : da;  // its own text decides its name and kind
    node.lineage = tb.lineage;
    node.whole = false;
    d.parts = scope(da.parts, Side{sa.ns, sa.file, ta.path}, db.parts, Side{sb.ns, sb.file, tb.path}, tb.lineage, node.kids);
    return finish(std::move(d));
  }

  // A new definition: with what its writer put in it, without what others added since.
  Hash added(const Token& tb, const Side& sb, Node& node) {
    Lister l(s_, a_, b_);
    l.whole(tb, sb, true);
    if (mix(l.out) == All) return as_is(tb, sb, node);
    Def d = load_def(s_, tb.hash);
    std::vector<Part> all = d.parts;
    node.lineage = tb.lineage;
    node.whole = false;
    d.parts = scope(kNoParts, Side{&a_, sb.file, tb.path}, all, Side{sb.ns, sb.file, tb.path}, tb.lineage, node.kids);
    return finish(std::move(d));
  }

  Store& s_;
  const Namespace& a_;
  const Namespace& b_;
  const std::set<std::string>& take_;
  Ids a_ids_;
};

void drop_lineage(Namespace& n, const std::string& file) {
  std::string prefix = file + ":";
  for (auto it = n.lineage.lower_bound(prefix); it != n.lineage.end() && starts_with(it->first, prefix);)
    it = n.lineage.erase(it);
}

void copy_lineage(Namespace& to, const Namespace& from, const std::string& file) {
  std::string prefix = file + ":";
  for (auto it = from.lineage.lower_bound(prefix); it != from.lineage.end() && starts_with(it->first, prefix); ++it)
    to.lineage[it->first] = it->second;
}

// The ids of everything inside a definition taken as it is from one side.
void copy_members(const Store& s, Namespace& out, const std::string& file, const std::string& path, const Def& d,
                  const Namespace& from, const std::string& from_file, const std::string& from_path) {
  std::map<std::string, int> seen;
  for (auto& p : d.parts) {
    if (p.type != Part::Def) continue;
    Def c = load_def(s, p.hash);
    std::string name = member_name(c.name, ++seen[c.name]);
    auto it = from.lineage.find(qualify(from_file, from_path + "." + name));
    if (it != from.lineage.end()) out.lineage[qualify(file, path + "." + name)] = it->second;
    copy_members(s, out, file, path + "." + name, c, from, from_file, from_path + "." + name);
  }
}

void assign_lineage(const Store& s, Namespace& out, const std::string& file, const std::string& prefix,
                    const std::vector<Part>& parts, const std::vector<Node>& nodes) {
  std::map<std::string, int> seen;
  size_t n = 0;
  for (auto& p : parts) {
    if (p.type != Part::Def || n >= nodes.size()) continue;
    const Node& node = nodes[n++];
    Def d = load_def(s, p.hash);
    std::string name = member_name(d.name, ++seen[d.name]);
    std::string path = prefix.empty() ? name : prefix + "." + name;
    if (!node.lineage.empty() && node.lineage[0] != '?') out.lineage[qualify(file, path)] = node.lineage;
    if (node.whole) copy_members(s, out, file, path, d, *node.from, node.from_file, node.from_path);
    else assign_lineage(s, out, file, path, d.parts, node.kids);
  }
}

template <class Map>
void take_keys(Map& out, const Map& base, const Map& work, const std::string& prefix, const std::set<std::string>& take) {
  for (auto& [k, v] : work) {
    auto it = base.find(k);
    if ((it == base.end() || it->second != v) && take.count(prefix + k)) out[k] = v;
  }
  for (auto& [k, v] : base)
    if (!work.count(k) && take.count(prefix + k)) out.erase(k);
}

// Who last wrote each wanted target: the agent of the newest history step that changed it.
std::map<std::string, std::string> owners(Repo& repo, const Hash& head_ns, const std::set<std::string>& wanted) {
  std::map<std::string, std::string> by;
  Store& s = repo.store();
  struct Row {
    std::string ns, agent, step;
  };
  std::vector<Row> rows;
  {
    Stmt st(s.db(), "SELECT ns, agent, step FROM history WHERE branch = ? ORDER BY id DESC LIMIT 600");
    st.bind(1, repo.branch());
    while (st.step()) rows.push_back({st.text(0), st.text(1), st.text(2)});
  }
  // Since the working state last was HEAD's, every difference is newer than
  // that. One agent alone since then wrote them all: nothing to compare.
  size_t end = rows.size();
  for (size_t i = 0; i < rows.size(); ++i)
    if (rows[i].ns == head_ns) {
      end = i;
      break;
    }
  if (end < rows.size()) {
    std::set<std::string> agents;
    for (size_t i = 0; i < end; ++i) agents.insert(rows[i].agent);
    if (agents.size() == 1) {
      for (auto& t : wanted) by[t] = *agents.begin();
      return by;
    }
  }
  std::map<std::string, std::shared_ptr<Namespace>> loaded;
  auto ns = [&](const std::string& h) {
    auto it = loaded.find(h);
    if (it != loaded.end()) return it->second;
    if (loaded.size() > 2) loaded.clear();
    return loaded[h] = std::make_shared<Namespace>(h.empty() || !s.has(h) ? Namespace{} : load_namespace(s, h));
  };
  for (size_t i = 0; i < end && by.size() < wanted.size();) {
    std::string older = i + 1 < rows.size() ? rows[i + 1].ns : std::string();
    if (older == rows[i].ns) {  // a step that left the state as it was
      ++i;
      continue;
    }
    // Verification puts another state in place for its run and the old one
    // back afterwards (the hub does, for a push): neither step wrote anything.
    if (rows[i].step == "verify") {
      size_t same = 0;
      for (size_t j = i + 1; j < rows.size() && !same; ++j)
        if (rows[j].ns == rows[i].ns) same = j;
      if (same) {
        i = same;
        continue;
      }
    }
    auto after = ns(rows[i].ns), before = ns(older);
    for (auto& c : changes_between(s, *before, *after))
      if (wanted.count(c.target) && !by.count(c.target)) by[c.target] = rows[i].agent;
    ++i;
  }
  return by;
}

std::vector<WorkChange> with_owners(Repo& repo, const Hash& head_ns, std::vector<WorkChange> changes) {
  std::set<std::string> wanted;
  for (auto& c : changes) wanted.insert(c.target);
  auto by = owners(repo, head_ns, wanted);
  for (auto& c : changes) {
    auto it = by.find(c.target);
    if (it != by.end()) c.by = it->second;
  }
  return changes;
}

bool code_change(const WorkChange& c) {
  return !starts_with(c.target, "tests:") && !starts_with(c.target, "notes:") && !starts_with(c.target, "ignore:");
}

// For reading: the notes and test links an agent changed along with a
// definition's code are part of that change, not entries of their own.
std::vector<WorkChange> folded(std::vector<WorkChange> list) {
  std::map<std::string, std::string> code;  // lineage -> who
  for (auto& c : list)
    if (code_change(c)) code[c.target] = c.by;
  std::vector<WorkChange> out;
  for (auto& c : list) {
    if (starts_with(c.target, "tests:") || starts_with(c.target, "notes:")) {
      auto it = code.find(c.target.substr(c.target.find(':') + 1));
      if (it != code.end() && it->second == c.by) continue;
    }
    out.push_back(std::move(c));
  }
  return out;
}

// Does this agent hold the lock over the change now?
bool holds_lock(Repo& repo, const WorkChange& c) {
  try {
    std::vector<std::string> targets;
    if (!starts_with(c.target, "module:") && !starts_with(c.target, "file:")) targets.push_back(c.target);
    if (!c.file.empty()) targets.push_back("file:" + c.file);
    for (auto& t : targets)
      if (auto l = lock_on(repo, t))
        if (l->holder == repo.agent()) return true;
  } catch (std::exception&) {
  }
  return false;
}

}  // namespace

std::vector<WorkChange> changes_between(const Store& s, const Namespace& a, const Namespace& b) {
  Lister l(s, a, b);
  l.files();
  l.maps();
  return std::move(l.out);
}

std::vector<WorkChange> work_changes(Repo& repo) {
  Store& s = repo.store();
  Hash base = repo.head_ns_hash(), work = repo.work_ns_hash();
  if (base == work) return {};
  return folded(with_owners(repo, base, changes_between(s, load_namespace(s, base), load_namespace(s, work))));
}

Namespace compose_namespace(Store& s, const Namespace& base, const Namespace& work, const std::set<std::string>& take) {
  Namespace out = base;
  std::vector<std::string> paths;
  for (auto& [f, e] : work.files) {
    auto it = base.files.find(f);
    if (it == base.files.end() || it->second.kind != e.kind || it->second.hash != e.hash) paths.push_back(f);
  }
  for (auto& [f, e] : base.files)
    if (!work.files.count(f)) paths.push_back(f);
  for (auto& f : paths) {
    Lister l(s, base, work);
    l.file(f);
    size_t n = 0;
    for (auto& c : l.out) n += take.count(c.target);
    if (n == 0) continue;
    auto ib = base.files.find(f), iw = work.files.find(f);
    if (n == l.out.size()) {  // all of it: the file as the working state has it
      drop_lineage(out, f);
      if (iw == work.files.end()) {
        out.files.erase(f);
      } else {
        out.files[f] = iw->second;
        copy_lineage(out, work, f);
      }
      continue;
    }
    // Some of it. Only a split file has parts to take: the others are one change each.
    if (iw == work.files.end() || iw->second.kind != "file") continue;
    bool in_base = ib != base.files.end();
    if (!in_base && !take.count("file:" + f)) continue;  // inside a new file that is not taken
    FileTrail before = in_base ? load_file(s, ib->second.hash) : FileTrail{};
    FileTrail now = load_file(s, iw->second.hash);
    FileTrail made;
    made.lang = now.lang;
    std::vector<Node> nodes;
    Composer c(s, base, work, take);
    made.parts = c.scope(before.parts, Side{&base, f, ""}, now.parts, Side{&work, f, ""}, "module:" + f, nodes);
    Hash h = put_file(s, made);
    analyze_file(s, h, made);
    out.files[f] = FileEntry{"file", h};
    drop_lineage(out, f);
    assign_lineage(s, out, f, "", made.parts, nodes);
  }
  take_keys(out.tests, base.tests, work.tests, "tests:", take);
  take_keys(out.attach, base.attach, work.attach, "notes:", take);
  take_keys(out.git_ignore, base.git_ignore, work.git_ignore, "ignore:", take);
  return out;
}

CommitScope commit_scope(Repo& repo, const std::vector<std::string>& names) {
  Store& s = repo.store();
  CommitScope sc;
  sc.base = repo.head_ns_hash();
  sc.work = repo.work_ns_hash();
  sc.ns = sc.work;
  if (sc.base == sc.work) return sc;
  Namespace base = load_namespace(s, sc.base), work = load_namespace(s, sc.work);
  auto changes = with_owners(repo, sc.base, changes_between(s, base, work));
  const std::string me = repo.agent();
  std::set<std::string> take;
  if (names.empty()) {
    for (auto& c : changes)
      if (c.by == me) take.insert(c.target);
  } else {
    for (auto& raw : names) {
      std::string n = trim(raw), path = n;
      std::replace(path.begin(), path.end(), '\\', '/');
      std::set<std::string> ids;  // the name as the index knows it: a short or dotted one
      try {
        auto rows = lookup(repo, n);
        if (rows.size() == 1) ids.insert(rows[0].lineage);
      } catch (std::exception&) {
      }
      bool found = false;
      for (auto& c : changes) {
        bool exact = c.name == n || c.target == n || ids.count(c.target) > 0;
        bool in_file = code_change(c) && c.file == path;
        if (!exact && !in_file) continue;
        found = true;
        if (c.by == me || c.by.empty() || (exact && holds_lock(repo, c))) {
          take.insert(c.target);
        } else if (exact) {
          throw std::runtime_error(c.name + " (" + c.kind + ") was last written by " + c.by + ", not by you (" + me +
                                   "). A commit takes only what its own agent wrote. To take this change over, lock it "
                                   "once " + c.by + "'s lock is gone (the lock shows you the text as it is now), then name it again.");
        }
      }
      if (!found) throw std::runtime_error(n + " has no uncommitted change (hs status lists them)");
    }
    // The test links and notes of a taken definition go with it: this agent's,
    // and those of the agent whose change to it was taken over.
    std::map<std::string, std::string> wrote;
    for (auto& c : changes)
      if (code_change(c)) wrote[c.target] = c.by;
    for (auto& c : changes) {
      if (code_change(c) || starts_with(c.target, "ignore:")) continue;
      std::string id = c.target.substr(c.target.find(':') + 1);
      if (take.count(id) && (c.by == me || c.by.empty() || c.by == wrote[id])) take.insert(c.target);
    }
  }
  std::map<std::string, std::string> by;
  for (auto& c : changes) by[c.target] = c.by;
  auto owned = [&](std::vector<WorkChange> list) {
    for (auto& c : list) {
      auto it = by.find(c.target);
      if (it != by.end()) c.by = it->second;
    }
    return list;
  };
  if (take.empty()) {
    sc.ns = sc.base;
    sc.left = folded(changes);
    return sc;
  }
  if (take.size() == changes.size()) {
    sc.taken = folded(changes);
    return sc;
  }
  Namespace made = compose_namespace(s, base, work, take);
  s.transaction([&] { sc.ns = put_namespace(s, made); });
  // What it really holds: a change inside something that was not taken stays out.
  sc.taken = folded(owned(changes_between(s, base, made)));
  sc.left = folded(owned(changes_between(s, made, work)));
  if (sc.taken.empty()) sc.ns = sc.base;
  return sc;
}

std::string left_summary(const std::vector<WorkChange>& left, size_t max_names) {
  std::map<std::string, std::vector<std::string>> per;
  for (auto& c : left) per[c.by].push_back(c.name + (code_change(c) ? "" : " (" + c.kind + ")"));
  std::string out;
  for (auto& [who, list] : per) {
    out += "  " + std::to_string(list.size()) + (who.empty() ? " with no known writer" : " of " + who) + ":";
    for (size_t i = 0; i < list.size() && i < max_names; ++i) out += (i ? ", " : " ") + list[i];
    if (list.size() > max_names) out += ", and " + std::to_string(list.size() - max_names) + " more";
    out += "\n";
  }
  return out;
}

std::string nothing_taken_message(Repo& repo, const CommitScope& scope) {
  return "nothing of yours to commit. A commit takes only what its own agent wrote, and you are " + repo.agent() +
         " (HS_AGENT sets the name; use the one you worked under). The uncommitted changes:\n" + left_summary(scope.left) +
         "To take over a change, lock it once its writer's lock is gone and name it in the commit; a change with no "
         "known writer is taken when you name it.";
}

}  // namespace hs
