#include "ops/import_render.h"

#include <algorithm>
#include <set>

#include "ops/build.h"
#include "ops/index.h"

namespace hs {

namespace {

const std::set<std::string> kSkipDirs = {
    ".git", ".hs", ".hg", ".svn", "__pycache__", "node_modules", ".venv", "venv",
    ".mypy_cache", ".pytest_cache", ".ruff_cache", ".tox", ".eggs", ".idea", ".vs"};

struct Ignore {
  std::vector<std::string> patterns;  // relative to the import root
  void load(const fs::path& file) {
    if (!fs::exists(file)) return;
    for (auto& raw : split_lines(read_file(file))) {
      std::string l = trim(raw);
      if (l.empty() || l[0] == '#' || l[0] == '!') continue;  // negation not supported yet
      patterns.push_back(l);
    }
  }
  bool match(const std::string& rel, bool dir) const {
    std::string name = rel.substr(rel.rfind('/') + 1);
    for (auto p : patterns) {
      bool dir_only = ends_with(p, "/");
      if (dir_only) {
        if (!dir) continue;
        p.pop_back();
      }
      bool anchored = p.find('/') != std::string::npos;
      if (anchored) {
        if (p[0] == '/') p = p.substr(1);
        if (glob_match(p, rel)) return true;
      } else if (glob_match(p, name)) {
        return true;
      }
    }
    return false;
  }
};

// .gitignore-style match of one pattern (without its "!") against a stored path.
bool pattern_matches(std::string p, const std::string& path) {
  if (starts_with(p, "/")) p = p.substr(1);  // anchored at the project root
  bool dir_only = ends_with(p, "/");
  if (dir_only) p.pop_back();
  if (p.empty()) return false;
  if (!dir_only && glob_match(p, path)) return true;
  if (glob_match(p + "/**", path)) return true;  // a folder: everything in it
  if (p.find('/') != std::string::npos) return false;
  // No slash: a name at any depth.
  return (!dir_only && glob_match("**/" + p, path)) || glob_match("**/" + p + "/**", path);
}

bool negates(const Config& c) {
  for (auto& p : c.ignore)
    if (starts_with(p, "!")) return true;
  return false;
}

}  // namespace

std::string import_ignored(const Config& config, const std::string& path) {
  return deciding_pattern(config.ignore, path);
}

std::string deciding_pattern(const std::vector<std::string>& patterns, const std::string& path_in) {
  std::string path = path_in;
  std::replace(path.begin(), path.end(), '\\', '/');
  std::string decided;
  for (auto& raw : patterns) {
    std::string p = trim(raw);
    if (p.empty() || p[0] == '#') continue;
    bool back = p[0] == '!';
    if (back) p = p.substr(1);
    if (pattern_matches(p, path)) decided = back ? "" : p;
  }
  return decided;
}

void check_import_allowed(const Repo& repo, const std::string& path) {
  std::string p = import_ignored(repo.config(), path);
  if (p.empty()) return;
  throw std::runtime_error(path + " matches the [import] ignore pattern \"" + p + "\" in .hs/config.toml, so it is "
                           "not stored. To store it anyway, remove that pattern or add \"!" + path + "\" after it.");
}

std::vector<SizeWarning> size_warnings(const Repo& repo, const std::vector<FlatDef>& defs) {
  std::vector<SizeWarning> out;
  int limit = repo.config().warn_lines;
  if (limit <= 0) return out;
  for (auto& d : defs)
    if (d.def.lines > limit && d.def.kind != "namespace")
      out.push_back({d.qname, d.def.lines, limit,
                     d.def.kind == "class"
                         ? "move code out of the class body into methods or helpers"
                         : "split into smaller helper functions"});
  return out;
}

ImportResult import_path(Repo& repo, const fs::path& src_in, const std::string& prefix_in, bool resplit) {
  ImportResult res;
  Store& s = repo.store();
  fs::path src = fs::absolute(src_in);
  if (!fs::exists(src)) throw std::runtime_error("no such path: " + to_generic(src_in));
  std::string prefix = prefix_in;
  while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
  if (!prefix.empty()) prefix += "/";

  Ignore gitignore, ig;
  fs::path base = fs::is_directory(src) ? src : src.parent_path();
  gitignore.load(base / ".gitignore");
  ig.load(base / ".hsignore");
  // [import] ignore is matched against the stored path (see import_ignored). A
  // folder it covers is skipped whole unless a "!pattern" might bring back
  // something inside it; then its files are looked at one by one.
  const Config& cfg = repo.config();
  bool cfg_negates = negates(cfg);
  // Git ignore rules exclude untracked files, not tracked source files such as
  // Godot's x86 directories and Visual Studio solutions.
  std::set<std::string> tracked;
  auto git_files = run_command(base, "git ls-files -z -- .");
  if (git_files.code == 0) {
    size_t pos = 0;
    while (pos < git_files.output.size()) {
      size_t end = git_files.output.find('\0', pos);
      if (end == std::string::npos) break;
      tracked.insert(git_files.output.substr(pos, end - pos));
      pos = end + 1;
    }
  }
  auto tracked_path = [&](const std::string& rel, bool directory) {
    if (!directory) return tracked.count(rel) != 0;
    auto it = tracked.lower_bound(rel + "/");
    return it != tracked.end() && starts_with(*it, rel + "/");
  };

  Namespace ns = repo.work_ns();
  Namespace previous = ns;
  std::vector<std::string> imported;
  auto take = [&](const fs::path& file, const std::string& rel) {
    std::string bytes = read_file(file);
    auto old = ns.files.find(prefix + rel);
    FileEntry e = store_file_unless_same(s, prefix + rel, bytes, old == ns.files.end() ? nullptr : &old->second, resplit);
    if (old == ns.files.end() || old->second.kind != e.kind || old->second.hash != e.hash)
      res.changed_files.push_back(prefix + rel);
    ns.files[prefix + rel] = e;
    imported.push_back(prefix + rel);
    if (e.kind == "file") ++res.files;
    else ++res.blobs;
  };

  s.transaction([&] {
    if (fs::is_regular_file(src)) {
      check_import_allowed(repo, prefix + to_generic(src.filename()));
      take(src, to_generic(src.filename()));
    } else {
      fs::path hs_dir = fs::absolute(repo.hs_dir());
      auto it = fs::recursive_directory_iterator(src, fs::directory_options::skip_permission_denied);
      for (auto end = fs::recursive_directory_iterator(); it != end; ++it) {
        const fs::path& p = it->path();
        std::string rel = to_generic(fs::relative(p, src));
        bool dir = it->is_directory();
        std::string name = to_generic(p.filename());
        bool metadata = dir && (name == ".git" || name == ".hs" || p == hs_dir ||
            ((name == ".godot" || name == ".import") && fs::exists(p.parent_path() / "project.godot")));
        bool generated = dir && (kSkipDirs.count(name) ||
            ((name == "build" || name == "dist") && p.parent_path() == src) ||
            ((name == ".godot" || name == ".import") && fs::exists(p.parent_path() / "project.godot")));
        bool cfg_ignored = (!dir || !cfg_negates) && !import_ignored(cfg, prefix + rel).empty();
        bool ignored = ig.match(rel, dir) || cfg_ignored || (!tracked_path(rel, dir) && (generated || gitignore.match(rel, dir)));
        if (dir && (metadata || ignored)) {
          it.disable_recursion_pending();
          ++res.skipped;
          res.skipped_paths.push_back(rel + "/");
          continue;
        }
        if (dir || !it->is_regular_file()) continue;
        if (ignored) {
          ++res.skipped;
          res.skipped_paths.push_back(rel);
          continue;
        }
        take(p, rel);
      }
    }
    fix_lineage(s, ns, &previous);
    repo.set_work_ns(ns, "import", "import " + to_generic(src_in));
  });

  std::vector<FlatDef> defs;
  for (auto& f : imported) {
    auto d = flatten_file(s, ns, f);
    res.defs += (int)d.size();
    defs.insert(defs.end(), d.begin(), d.end());
  }
  res.warnings = size_warnings(repo, defs);
  for (auto& path : res.changed_files)
    for (auto& def : flatten_file(s, ns, path)) res.changed_defs.push_back(def.qname);
  return res;
}

std::vector<std::string> remove_files(Repo& repo, const std::vector<std::string>& paths,
                                      const std::string& message) {
  Store& s = repo.store();
  std::vector<std::string> removed;
  s.transaction([&] {
    Namespace ns = repo.work_ns();
    for (std::string p : paths) {
      std::replace(p.begin(), p.end(), '\\', '/');
      while (!p.empty() && p.back() == '/') p.pop_back();
      if (p.empty()) throw std::runtime_error("hs rm --file: an empty path would remove everything");
      bool any = false;
      for (auto it = ns.files.begin(); it != ns.files.end();) {
        if (it->first == p || it->first.rfind(p + "/", 0) == 0) {
          removed.push_back(it->first);
          it = ns.files.erase(it);
          any = true;
        } else ++it;
      }
      if (!any) throw std::runtime_error("no file or folder named '" + p + "'");
    }
    fix_lineage(s, ns);
    repo.set_work_ns(ns, "rm", message.empty() ? "remove " + std::to_string(removed.size()) + " file(s)" : message);
  });
  return removed;
}

static int64_t file_mtime(const fs::path& p) {
  std::error_code ec;
  auto t = fs::last_write_time(p, ec);
  return ec ? 0 : (int64_t)t.time_since_epoch().count();
}

RenderResult render_to(Repo& repo, const fs::path& out_in, const Hash& ns_hash,
                       const std::function<bool(const std::string& path)>& skip, bool full) {
  RenderResult res;
  Store& s = repo.store();
  Namespace ns = load_namespace(s, ns_hash.empty() ? repo.work_ns_hash() : ns_hash);
  fs::path out = fs::absolute(out_in);
  std::string key = to_generic(out);
  fs::create_directories(out);

  struct Written {
    std::string hash;
    int64_t size = -1;
    int64_t mtime = 0;
  };
  std::map<std::string, Written> previous;
  {
    Stmt st(s.db(), "SELECT path, hash, size, mtime FROM render_manifest WHERE out_dir = ?");
    st.bind(1, key);
    while (st.step()) previous[st.text(0)] = {st.text(1), st.integer(2), st.integer(3)};
  }
  s.transaction([&] {
    Stmt del(s.db(), "DELETE FROM render_manifest WHERE out_dir = ?");
    del.bind(1, key).run();
    Stmt add(s.db(), "INSERT INTO render_manifest(out_dir, path, hash, size, mtime) VALUES (?, ?, ?, ?, ?)");
    for (auto& [path, e] : ns.files) {
      if (skip && skip(path)) {
        ++res.ignored;
        continue;
      }
      fs::path target = out / from_utf8(path);
      std::error_code ec;
      auto prev = previous.find(path);
      if (!full && prev != previous.end() && prev->second.hash == e.hash && prev->second.size >= 0) {
        auto size = fs::file_size(target, ec);
        if (!ec && (int64_t)size == prev->second.size && file_mtime(target) == prev->second.mtime) {
          ++res.unchanged;  // the store says it is the same content and nobody touched the file: no render
          ++res.reused;
          add.bind(1, key).bind(2, path).bind(3, e.hash).bind(4, (long long)prev->second.size).bind(5, (long long)prev->second.mtime).run();
          add.reset();
          continue;
        }
      }
      std::string bytes;
      try {
        bytes = render_entry(s, e);
      } catch (const PurgedObject&) {
        // Its content was deleted on purpose (hs cleanup): leave whatever is
        // on disk alone and say so; the rest of the tree still renders.
        ++res.purged;
        res.purged_paths.push_back(path);
        continue;
      }
      bool same = false;
      if (fs::exists(target)) {
        if (fs::file_size(target, ec) == bytes.size()) same = read_file(target) == bytes;
      }
      if (same) ++res.unchanged;
      else {
        write_file(target, bytes);
        ++res.written;
      }
      add.bind(1, key).bind(2, path).bind(3, e.hash).bind(4, (long long)bytes.size()).bind(5, (long long)file_mtime(target)).run();
      add.reset();
    }
    std::set<std::string> kept(res.purged_paths.begin(), res.purged_paths.end());
    for (auto& [path, h] : previous) {
      if (kept.count(path)) continue;
      if (ns.files.count(path) && !(skip && skip(path))) continue;
      std::error_code ec;
      if (fs::remove(out / from_utf8(path), ec)) ++res.deleted;
    }
  });
  return res;
}

}  // namespace hs
