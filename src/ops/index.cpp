#include "ops/index.h"

#include <map>
#include <set>
#include <unordered_map>

#include "ops/build.h"
#include "ops/repo.h"

namespace hs {

std::string module_node(const std::string& file) { return file + ":<module>"; }

void fix_lineage(const Store& s, Namespace& ns, const Namespace* previous) {
  std::set<std::string> live;
  std::set<std::string> unchanged;
  if (previous) {
    for (auto& [path, entry] : ns.files) {
      auto old = previous->files.find(path);
      if (old != previous->files.end() && old->second.kind == entry.kind && old->second.hash == entry.hash)
        unchanged.insert(path);
    }
    for (auto& [name, id] : ns.lineage)
      if (unchanged.count(name.substr(0, name.find(':')))) live.insert(name);
  }
  for (auto& [path, entry] : ns.files) {
    if (unchanged.count(path)) continue;
    for (auto& f : flatten_file(s, ns, path)) {
      live.insert(f.qname);
      if (!ns.lineage.count(f.qname)) ns.lineage[f.qname] = new_uuid();
    }
  }
  for (auto it = ns.lineage.begin(); it != ns.lineage.end();)
    it = live.count(it->first) ? std::next(it) : ns.lineage.erase(it);
  // Test links only between definitions that still exist.
  std::set<std::string> ids;
  for (auto& [q, id] : ns.lineage) ids.insert(id);
  for (auto it = ns.tests.begin(); it != ns.tests.end();) {
    if (!ids.count(it->first)) {
      it = ns.tests.erase(it);
      continue;
    }
    for (auto t = it->second.begin(); t != it->second.end();)
      t = ids.count(*t) ? std::next(t) : it->second.erase(t);
    it = it->second.empty() ? ns.tests.erase(it) : std::next(it);
  }
  for (auto it = ns.attach.begin(); it != ns.attach.end();)
    it = ids.count(it->first) ? std::next(it) : ns.attach.erase(it);
}

namespace {

struct Node {
  std::string qname, file, path, parent, kind, hash, lang;
};

std::vector<std::string> split_dots(const std::string& s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (true) {
    size_t d = s.find('.', i);
    out.push_back(s.substr(i, d == std::string::npos ? std::string::npos : d - i));
    if (d == std::string::npos) break;
    i = d + 1;
  }
  return out;
}

std::string join(const std::vector<std::string>& v, size_t from, size_t to, char sep = '.') {
  std::string out;
  for (size_t i = from; i < to; ++i) {
    if (i > from) out += sep;
    out += v[i];
  }
  return out;
}

// Python module names for a file path: "src/pkg/mod.py" -> src.pkg.mod, pkg.mod, mod.
std::vector<std::string> module_names(const std::string& file) {
  std::string m = file;
  for (const char* ext : {".pyi", ".py"})
    if (ends_with(m, ext)) {
      m.resize(m.size() - std::string(ext).size());
      break;
    }
  if (ends_with(m, "/__init__")) m.resize(m.size() - 9);
  for (auto& c : m)
    if (c == '/') c = '.';
  std::vector<std::string> out;
  auto parts = split_dots(m);
  for (size_t i = 0; i < parts.size(); ++i) out.push_back(join(parts, i, parts.size()));
  return out;
}

// The package a file belongs to, as path components ("pkg/sub/mod.py" -> pkg, sub).
std::vector<std::string> package_of(const std::string& file) {
  std::vector<std::string> parts;
  size_t i = 0;
  while (true) {
    size_t s = file.find('/', i);
    if (s == std::string::npos) break;
    parts.push_back(file.substr(i, s - i));
    i = s + 1;
  }
  return parts;
}

struct Resolver {
  std::vector<Node> nodes;
  std::map<std::pair<std::string, std::string>, std::string> by_file_path;  // (file, path) -> qname
  std::unordered_map<std::string, std::vector<std::string>> top_by_short;
  std::unordered_map<std::string, std::vector<std::string>> member_by_short;
  std::unordered_map<std::string, std::vector<std::string>> files_by_module;
  std::unordered_map<std::string, const Node*> by_qname;

  struct Target {
    std::string file;  // module file
    std::string path;  // "" when the alias names the module itself
  };

  std::optional<std::string> file_for_module(const std::string& module, int level,
                                             const std::string& from_file) {
    std::string full = module;
    if (level > 0) {
      auto pkg = package_of(from_file);
      if ((int)pkg.size() < level - 1) return std::nullopt;
      pkg.resize(pkg.size() - (level - 1));
      std::string base = join(pkg, 0, pkg.size());
      full = base.empty() ? module : (module.empty() ? base : base + "." + module);
      // Exact path match for relative imports.
      std::string p = full;
      for (auto& c : p)
        if (c == '.') c = '/';
      auto it = files_by_module.find(full);
      if (it != files_by_module.end())
        for (auto& f : it->second)
          if (f == p + ".py" || f == p + "/__init__.py" || f == p + ".pyi") return f;
    }
    auto it = files_by_module.find(full);
    if (it == files_by_module.end() || it->second.empty()) return std::nullopt;
    if (it->second.size() == 1) return it->second[0];
    // Prefer the shortest path (closest to the project root).
    std::string best = it->second[0];
    for (auto& f : it->second)
      if (f.size() < best.size()) best = f;
    return best;
  }

  std::unordered_map<std::string, Target> aliases(const std::vector<Import>& imports,
                                                  const std::string& file) {
    std::unordered_map<std::string, Target> out;
    for (auto& im : imports) {
      if (im.name.empty()) {  // import a.b [as c]
        auto f = file_for_module(im.module, im.level, file);
        if (!f) continue;
        if (!im.alias.empty()) out[im.alias] = {*f, ""};
        else out[im.module] = {*f, ""};  // used as "a.b.func"
      } else if (im.name == "*") {
        auto f = file_for_module(im.module, im.level, file);
        if (!f) continue;
        for (auto& n : nodes)
          if (n.file == *f && n.parent.empty() && n.kind != "module") out[n.path] = {*f, n.path};
      } else {  // from m import x [as y]
        std::string local = im.alias.empty() ? im.name : im.alias;
        auto f = file_for_module(im.module, im.level, file);
        if (f && by_file_path.count({*f, im.name})) {
          out[local] = {*f, im.name};
          continue;
        }
        std::string sub = im.module.empty() ? im.name : im.module + "." + im.name;
        if (auto g = file_for_module(sub, im.level, file)) out[local] = {*g, ""};
      }
    }
    return out;
  }

  struct Hit {
    std::string callee;
    std::string confidence;
  };

  // C++: definitions by their last name segment ("demo.Shape::normalize" -> "normalize").
  std::unordered_map<std::string, std::vector<std::string>> cpp_by_short;

  static std::string cpp_short(const std::string& s) {
    std::string last = s.substr(s.rfind('.') + 1);
    size_t c = last.rfind("::");
    if (c != std::string::npos) last = last.substr(c + 2);
    return last.substr(0, last.find('~') == 0 ? std::string::npos : last.find('~'));
  }

  template <class Exact>
  std::vector<Hit> resolve_cpp(const Node& caller, const std::string& name, Exact exact) {
    // Enclosing scopes of the caller, innermost first: "demo.Shape::f" gives
    // "demo.Shape", "demo", "". Each is tried as a prefix of the called name.
    std::vector<std::string> scopes;
    std::string p = caller.path;
    while (true) {
      size_t dot = p.rfind('.'), colons = p.rfind("::");
      size_t cut = std::string::npos;
      if (dot != std::string::npos && (colons == std::string::npos || dot > colons)) cut = dot;
      else if (colons != std::string::npos) cut = colons;
      if (cut == std::string::npos) break;
      p = p.substr(0, cut);
      scopes.push_back(p);
    }
    // "Shape::f" also scopes to its class written inside the same namespace.
    std::string own = caller.path.substr(caller.path.rfind('.') + 1);
    if (own.find("::") != std::string::npos) {
      std::string cls = own.substr(0, own.rfind("::"));
      std::string ns = caller.path.size() > own.size() ? caller.path.substr(0, caller.path.size() - own.size() - 1) : "";
      scopes.insert(scopes.begin(), ns.empty() ? cls : ns + "." + cls);
    }
    scopes.push_back("");
    std::string dotted = name;
    for (size_t c; (c = dotted.find("::")) != std::string::npos;) dotted.replace(c, 2, ".");
    for (auto& sc : scopes) {
      for (const std::string& n : {name, dotted}) {
        std::string path = sc.empty() ? n : sc + "." + n;
        if (auto h = exact(caller.file, path)) return {*h};
      }
      // A member declared in class "demo.Shape" but defined as "demo.Shape::name".
      if (!sc.empty())
        if (auto h = exact(caller.file, sc + "::" + name)) return {*h};
    }
    return by_short(cpp_by_short, cpp_short(dotted));
  }

  std::vector<Hit> by_short(const std::unordered_map<std::string, std::vector<std::string>>& index,
                            const std::string& name) {
    auto it = index.find(name);
    if (it == index.end() || it->second.empty()) return {{"", "external"}};
    if (it->second.size() == 1) return {{it->second[0], "likely"}};
    std::vector<Hit> out;
    for (size_t i = 0; i < it->second.size() && i < 5; ++i) out.push_back({it->second[i], "ambiguous"});
    return out;
  }

  std::vector<Hit> resolve(const Node& caller, const std::string& name,
                           const std::unordered_map<std::string, Target>& alias) {
    auto parts = split_dots(name);
    auto exact = [&](const std::string& file, const std::string& path) -> std::optional<Hit> {
      auto it = by_file_path.find({file, path});
      if (it == by_file_path.end()) return std::nullopt;
      return Hit{it->second, "exact"};
    };
    if (caller.lang == "cpp") return resolve_cpp(caller, name, exact);
    if (parts.size() == 1) {
      if (auto h = exact(caller.file, name)) return {*h};
      auto a = alias.find(name);
      if (a != alias.end() && !a->second.path.empty())
        if (auto h = exact(a->second.file, a->second.path)) return {*h};
      return by_short(top_by_short, name);
    }
    if ((parts[0] == "self" || parts[0] == "cls") && parts.size() == 2) {
      // Nearest enclosing class of the caller.
      const Node* n = &caller;
      while (n && n->kind != "class") {
        auto it = by_qname.find(n->parent);
        n = it == by_qname.end() ? nullptr : it->second;
      }
      if (n)
        if (auto h = exact(n->file, n->path + "." + parts[1])) return {*h};
      // A GDScript file is itself a class: self.f() in it calls its top-level f.
      if (!n)
        if (auto h = exact(caller.file, parts[1])) return {*h};
      return by_short(member_by_short, parts[1]);
    }
    // Longest prefix naming an imported module or definition.
    for (size_t i = parts.size() - 1; i >= 1; --i) {
      auto a = alias.find(join(parts, 0, i));
      if (a == alias.end()) continue;
      std::string rest = join(parts, i, parts.size());
      std::string path = a->second.path.empty() ? rest : a->second.path + "." + rest;
      if (auto h = exact(a->second.file, path)) return {*h};
      break;
    }
    // A class defined in the same file: Class.method(...)
    if (auto h = exact(caller.file, name)) return {*h};
    return by_short(member_by_short, parts.back());
  }
};

}  // namespace

void rebuild_index(Repo& repo, const Namespace* previous, const Namespace* current, const std::vector<std::string>* changed) {
  Store& s = repo.store();
  Namespace read;
  if (!current) {
    read = repo.work_ns();
    current = &read;
  }
  const Namespace& ns = *current;
  const bool incremental = previous != nullptr;
  std::set<std::string> changed_files, dirty, removed, symbols, modules, dependent_files;
  std::map<std::string, Node> old_nodes;
  std::map<std::string, std::pair<std::string, int>> old_meta;
  std::vector<FlatDef> flat;
  if (incremental && changed) {
    changed_files.insert(changed->begin(), changed->end());
  } else if (incremental) {
    for (auto& [path, entry] : ns.files) {
      auto old = previous->files.find(path);
      if (old == previous->files.end() || old->second.kind != entry.kind || old->second.hash != entry.hash)
        changed_files.insert(path);
    }
    for (auto& [path, entry] : previous->files)
      if (!ns.files.count(path)) changed_files.insert(path);
    for (auto& [name, id] : ns.lineage) {
      auto old = previous->lineage.find(name);
      if (old == previous->lineage.end() || old->second != id)
        changed_files.insert(name.substr(0, name.find(':')));
    }
  } else for (auto& [path, entry] : ns.files) changed_files.insert(path);

  auto glue = [&](const FileEntry& entry) {
    std::string text;
    if (entry.kind == "file")
      for (auto& part : load_file(s, entry.hash).parts)
        if (part.type == Part::Text) text += part.text;
    return text;
  };
  for (auto& path : changed_files) {
    if (incremental) {
      Stmt old(s.db(), "SELECT qname,parent,kind,hash,lang,lineage,seq FROM name_index WHERE file=?");
      old.bind(1, path);
      while (old.step()) {
        std::string name = old.text(0);
        old_nodes[name] = {name, path, name.substr(path.size()+1), old.text(1), old.text(2), old.text(3), old.text(4)};
        old_meta[name] = {old.text(5), (int)old.integer(6)};
      }
      auto before = previous->files.find(path);
      auto after = ns.files.find(path);
      bool was_source = before != previous->files.end() && before->second.kind == "file";
      bool is_source = after != ns.files.end() && after->second.kind == "file";
      if (was_source != is_source)
        for (auto& name : module_names(path)) modules.insert(name);
      if (was_source && is_source && glue(before->second) != glue(after->second))
        dependent_files.insert(path);
    }
    auto defs = flatten_file(s, ns, path);
    flat.insert(flat.end(), std::make_move_iterator(defs.begin()), std::make_move_iterator(defs.end()));
  }
  std::set<std::string> present;
  for (auto& f : flat) {
    present.insert(f.qname);
    auto old = old_nodes.find(f.qname);
    if (old == old_nodes.end() || old->second.kind != f.def.kind || old->second.lang != f.def.lang ||
        old->second.parent != f.parent) symbols.insert(Resolver::cpp_short(f.path));
    if (old == old_nodes.end() || old->second.hash != f.hash ||
        old_meta[f.qname] != std::make_pair(f.lineage, f.seq)) dirty.insert(f.qname);
  }
  for (auto& [path, entry] : ns.files)
    if (changed_files.count(path) && entry.kind == "file") {
      present.insert(module_node(path));
      dirty.insert(module_node(path));
    }
  for (auto& [name, old] : old_nodes)
    if (!present.count(name)) {
      removed.insert(name);
      dirty.insert(name);
      if (old.kind != "module") symbols.insert(Resolver::cpp_short(old.path));
    }

  // Re-resolve only references that could change: existing dependents, unresolved
  // calls to added names, ambiguous calls, and aliases/imports of changed symbols.
  if (incremental && (!symbols.empty() || !modules.empty())) {
    Stmt refs(s.db(), "SELECT caller,name,callee FROM edge");
    while (refs.step())
      if (symbols.count(Resolver::cpp_short(refs.text(1))) || removed.count(refs.text(2)))
        dirty.insert(refs.text(0));
    Stmt imports(s.db(), "SELECT n.qname,n.file,n.kind,i.module,i.name,i.level FROM name_index n JOIN def_import i ON i.hash=n.hash");
    while (imports.step()) {
      bool affected = symbols.count(Resolver::cpp_short(imports.text(4))) != 0;
      if (!modules.empty())
        affected = affected || modules.count(imports.text(3)) ||
            modules.count(imports.text(3)+"."+imports.text(4)) || imports.integer(5)>0;
      if (!affected) continue;
      if (imports.text(2) == "module") dependent_files.insert(imports.text(1));
      else dirty.insert(imports.text(0));
    }
  }
  for (auto& file : dependent_files) {
    Stmt names(s.db(), "SELECT qname FROM name_index WHERE file=?");
    names.bind(1, file);
    while (names.step()) dirty.insert(names.text(0));
  }

  s.transaction([&] {
    if (!incremental) s.exec("DELETE FROM name_index; DELETE FROM name_fts; DELETE FROM edge;");
    Stmt drop_name(s.db(), "DELETE FROM name_index WHERE qname=?");
    Stmt drop_fts(s.db(), "DELETE FROM name_fts WHERE qname=?");
    Stmt drop_edges(s.db(), "DELETE FROM edge WHERE caller=?");
    for (auto& name : dirty) {
      drop_edges.bind(1,name).run(); drop_edges.reset();
      if (old_nodes.count(name) || !incremental) {
        drop_name.bind(1,name).run(); drop_name.reset();
        drop_fts.bind(1,name).run(); drop_fts.reset();
      }
    }
    Stmt ins(s.db(), "INSERT OR REPLACE INTO name_index(qname,short,file,hash,lineage,kind,lang,parent,seq) VALUES (?,?,?,?,?,?,?,?,?)");
    Stmt fts(s.db(), "INSERT INTO name_fts(qname,short,signature,doc) VALUES (?,?,?,?)");
    Stmt info(s.db(), "SELECT signature,doc FROM def_info WHERE hash=?");
    // Analyses first, all at once (they parse in parallel): what the rows below read.
    std::map<std::string, FileTrail> trails;
    {
      std::vector<AnalysisWork> work;
      for (auto& f : flat)
        if (!incremental || dirty.count(f.qname)) work.push_back(AnalysisWork{f.hash, &f.def, nullptr});
      for (auto& path : changed_files) {
        auto entry=ns.files.find(path);
        if (entry==ns.files.end() || entry->second.kind!="file") continue;
        auto& trail=trails[path]=load_file(s,entry->second.hash);
        work.push_back(AnalysisWork{entry->second.hash, nullptr, &trail});
      }
      analyze_all(s, work);
    }
    for (auto& f : flat) {
      if (incremental && !dirty.count(f.qname)) continue;
      ins.bind(1,f.qname).bind(2,f.def.name).bind(3,f.file).bind(4,f.hash).bind(5,f.lineage)
          .bind(6,f.def.kind).bind(7,f.def.lang).bind(8,f.parent).bind(9,(long long)f.seq).run();
      ins.reset();
      std::string signature,doc;
      info.bind(1,f.hash);
      if (info.step()) { signature=info.text(0); doc=info.text(1); }
      info.reset();
      fts.bind(1,f.qname).bind(2,f.def.name).bind(3,signature).bind(4,doc).run(); fts.reset();
    }
    for (auto& path : changed_files) {
      auto entry=ns.files.find(path);
      if (entry==ns.files.end() || entry->second.kind!="file") continue;
      const FileTrail& trail=trails.at(path);
      ins.bind(1,module_node(path)).bind(2,"<module>").bind(3,path).bind(4,entry->second.hash).bind(5,"")
          .bind(6,"module").bind(7,trail.lang).bind(8,"").bind(9,-1LL).run();
      ins.reset();
    }
    auto mark = [&] {
      // Which state the index describes: the branch and its change count.
      Stmt done(s.db(), "INSERT OR REPLACE INTO meta(key,value) VALUES ('index_state',?)");
      done.bind(1,repo.branch()+"@"+std::to_string(ns.gen)).run();
    };
    if (incremental && dirty.empty()) { mark(); return; }
    Resolver r;
    Stmt nodes(s.db(), "SELECT qname,file,parent,kind,hash,lang FROM name_index");
    while (nodes.step()) {
      std::string name=nodes.text(0),file=nodes.text(1);
      r.nodes.push_back({name,file,name.substr(file.size()+1),nodes.text(2),nodes.text(3),nodes.text(4),nodes.text(5)});
    }
    for (auto& [path,entry] : ns.files)
      if (entry.kind=="file")
        for (auto& name : module_names(path)) r.files_by_module[name].push_back(path);
    for (auto& n : r.nodes) {
      r.by_qname[n.qname]=&n;
      if (n.kind=="module") continue;
      r.by_file_path[{n.file,n.path}]=n.qname;
      if (n.lang=="cpp") {
        if (n.kind!="namespace") r.cpp_by_short[r.cpp_short(n.path)].push_back(n.qname);
      } else if (n.parent.empty()) r.top_by_short[n.path].push_back(n.qname);
      else r.member_by_short[n.path.substr(n.path.rfind('.')+1)].push_back(n.qname);
    }
    Stmt imports(s.db(), "SELECT module,name,alias,level FROM def_import WHERE hash=?");
    auto imports_of = [&](const std::string& hash) {
      std::vector<Import> out;
      imports.bind(1,hash);
      while (imports.step()) out.push_back({imports.text(0),imports.text(1),imports.text(2),(int)imports.integer(3)});
      imports.reset();
      return out;
    };
    Stmt refs(s.db(), "SELECT name,line FROM def_ref WHERE hash=?");
    Stmt edge(s.db(), "INSERT INTO edge(caller,callee,name,line,confidence) VALUES (?,?,?,?,?)");
    std::unordered_map<std::string,std::unordered_map<std::string,Resolver::Target>> aliases;
    for (auto& n : r.nodes) {
      if (incremental && !dirty.count(n.qname)) continue;
      auto it=aliases.find(n.file);
      if (it==aliases.end()) it=aliases.emplace(n.file,r.aliases(imports_of(ns.files.at(n.file).hash),n.file)).first;
      auto local=it->second;
      if (n.kind!="module")
        for (auto& [key,value] : r.aliases(imports_of(n.hash),n.file)) local[key]=value;
      refs.bind(1,n.hash);
      while (refs.step())
        for (auto& hit : r.resolve(n,refs.text(0),local)) {
          edge.bind(1,n.qname).bind(2,hit.callee).bind(3,refs.text(0)).bind(4,refs.integer(1)).bind(5,hit.confidence).run();
          edge.reset();
        }
      refs.reset();
    }
    mark();
  });
}

}  // namespace hs
