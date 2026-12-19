#include "ops/layout.h"

#include <stdexcept>

#include "core/util.h"
#include "ops/locks.h"
#include "ops/query.h"
#include "ops/workrows.h"

namespace hs {

using json = nlohmann::json;

namespace {

std::string handle_of(const LayoutRow& r) {
  if (r.type == 't') return "text:" + r.id;
  if (r.type == 'f') return "frag:" + r.id;
  return r.qname;
}

// The row id a name stands for.
std::string row_id(Repo& repo, const std::string& name) {
  std::string n = trim(name);
  if (starts_with(n, "text:") || starts_with(n, "frag:")) return n.substr(5);
  IndexRow row = resolve_name(repo, n);
  return row.lineage.empty() ? "?" + row.qname : row.lineage;
}

// The first line of a text that says something, shortened.
std::string preview(const std::string& text) {
  for (auto& l : split_lines(text)) {
    std::string t = trim(l);
    if (t.empty()) continue;
    return t.size() > 72 ? t.substr(0, 69) + "..." : t;
  }
  return "";
}

bool inside(const std::string& name, const std::string& outer) {
  return name == outer || starts_with(name, outer + ".");
}

}  // namespace

json layout_of(Repo& repo, const std::string& file) {
  std::string path = file;
  std::replace(path.begin(), path.end(), '\\', '/');
  auto rows = work_rows_layout(repo, path);
  std::map<std::string, std::string> names;  // id -> handle
  for (auto& r : rows) names[r.id] = handle_of(r);
  json list = json::array();
  for (auto& r : rows) {
    json j = {{"block", handle_of(r)},
              {"type", r.type == 't' ? "text" : r.type == 'f' ? "fragment" : "definition"},
              {"depth", r.depth},
              {"in", r.container.empty() ? path : names[r.container]}};
    if (r.type == 'd') {
      j["kind"] = r.kind;
      j["name"] = r.name;
      j["holds"] = r.holds;
    }
    if (r.type != 'd' || r.holds == 0) {
      j["lines"] = count_lines(r.text);
      j["bytes"] = r.text.size();
      j["preview"] = preview(r.text);
    }
    list.push_back(std::move(j));
  }
  return {{"file", path}, {"rows", list}};
}

std::string layout_text(const json& layout) {
  std::string out = layout.value("file", "") + "\n";
  for (auto& r : layout["rows"]) {
    std::string line(2 + 2 * (size_t)r.value("depth", 0), ' ');
    line += r.value("block", "");
    std::string type = r.value("type", "");
    if (type == "definition") line += "  [" + r.value("kind", "") + "]";
    if (r.contains("lines")) {
      int n = r.value("lines", 0);
      line += "  " + std::to_string(n) + (n == 1 ? " line" : " lines");
      std::string p = r.value("preview", "");
      if (type != "definition") line += p.empty() ? "  (blank)" : "  | " + p;
    } else {
      size_t n = r.value("holds", (size_t)0);
      line += "  holds " + std::to_string(n) + (n == 1 ? " row" : " rows");
    }
    out += line + "\n";
  }
  return out;
}

json move_blocks(Repo& repo, const std::vector<LayoutMove>& moves, const std::string& reason) {
  if (moves.empty()) throw std::runtime_error("nothing to move was named");
  std::vector<WorkMove> list;
  for (auto& m : moves) {
    WorkMove w;
    for (auto& b : m.blocks) w.blocks.push_back(row_id(repo, b));
    int ways = (m.before.empty() ? 0 : 1) + (m.after.empty() ? 0 : 1) + (m.up > 0 ? 1 : 0) + (m.down > 0 ? 1 : 0);
    if (ways != 1) throw std::runtime_error("say where to once: before or after another block, or up or down by a number of rows");
    if (!m.before.empty()) {
      w.where = WorkMove::Before;
      w.anchor = row_id(repo, m.before);
    } else if (!m.after.empty()) {
      w.where = WorkMove::After;
      w.anchor = row_id(repo, m.after);
    } else {
      w.where = m.up > 0 ? WorkMove::Up : WorkMove::Down;
      w.steps = m.up > 0 ? m.up : m.down;
    }
    list.push_back(std::move(w));
  }
  // Other agents' locks, as they are now: the layout itself is not locked,
  // but someone who has a file or a whole definition out has its layout too.
  const std::string me = repo.agent();
  std::vector<LockInfo> theirs;
  for (auto& l : list_locks(repo))
    if (l.holder != me) theirs.push_back(l);
  MoveGuard guard;
  guard.block = [&](const MoveFacts& f) {
    for (auto& l : theirs) {
      if (l.target == "file:" + f.file) throw LockedError(f.file, l);
      for (const std::string& around : {f.from_name, f.to_name})
        if (around != f.file && inside(around, l.name)) throw LockedError(around, l);
    }
  };
  guard.renamed = [&](const std::string& id, const std::string& was, const std::string& now) {
    (void)now;
    for (auto& l : theirs)
      if (l.target == id || inside(l.name, was) || inside(was, l.name)) throw LockedError(was, l);
  };
  WorkSaved saved = work_rows_move(repo, list, WorkSaveOptions{"move", reason, false}, guard);
  json renamed = json::array();
  for (auto& [was, now] : saved.renamed) renamed.push_back({{"from", was}, {"to", now}});
  json out = {{"moved", saved.changed}, {"renamed", renamed}};
  if (!saved.files.empty()) out["file"] = saved.files.size() == 1 ? json(saved.files[0]) : json(saved.files);
  if (saved.step) out["step"] = saved.step;
  if (!saved.changed) out["note"] = "the blocks already stand there";
  return out;
}

}  // namespace hs
