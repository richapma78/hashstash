#include "ops/editor.h"
#include <algorithm>
#include <functional>
#include <map>
#include <stdexcept>
#include "core/model.h"
#include "lang/lang.h"
#include "ops/build.h"
#include "ops/edit.h"
#include "ops/index.h"
#include "ops/history.h"
#include "ops/locks.h"
#include "ops/work.h"

namespace hs {
using json = nlohmann::json;

namespace {
void check_editor_path(const std::string& file) {
  if (file.empty() || file.front() == '/' || file.find('\\') != std::string::npos ||
      file.find(':') != std::string::npos || file.find('\0') != std::string::npos)
    throw std::runtime_error("expected a project-relative path with forward slashes");
  for (const auto& part : from_utf8(file))
    if (part == ".." || part == "." || part == ".hs" || part == ".git")
      throw std::runtime_error("metadata and parent paths cannot be stored as source");
}
json region_in(Repo& repo, const std::string& file, const std::string& target) {
  auto document = editor_document(repo, file);
  for (auto& region : document["regions"])
    if (region["target"] == target) return region;
  throw std::runtime_error("the stored region no longer exists; refresh the document");
}
}

json editor_files(Repo& repo, const std::string& prefix) {
  json files = json::array();
  for (auto& [file, entry] : repo.work_ns().files)
    if (starts_with(file, prefix))
      files.push_back({{"path", file}, {"kind", entry.kind}, {"hash", entry.hash}});
  return {{"namespace", repo.work_ns_hash()}, {"files", files}};
}

json editor_document(Repo& repo, const std::string& file, const std::string& ref) {
  check_editor_path(file);
  Hash ns_hash = resolve_ns(repo,ref);
  Namespace ns = load_namespace(repo.store(),ns_hash);
  auto entry = ns.files.find(file);
  if (entry == ns.files.end()) throw std::runtime_error("no stored file " + file);
  Store& s = repo.store();
  std::string text;
  json regions = json::array();
  int line = 0, character = 0;
  auto append = [&](const std::string& bytes) {
    text += bytes;
    for (unsigned char c : bytes) {
      if (c == '\n') { ++line; character = 0; }
      else if ((c & 0xc0) != 0x80) character += c >= 0xf0 ? 2 : 1;
    }
  };
  std::function<void(const std::vector<Part>&, const std::string&)> walk;
  walk = [&](const std::vector<Part>& parts, const std::string& parent) {
    std::map<std::string, int> seen;
    for (auto& part : parts) {
      if (part.type == Part::Text) { append(part.text); continue; }
      json r = {{"hash", part.hash}, {"start_line", line}, {"start_character", character}};
      size_t start = text.size(), slot = regions.size();
      if (part.type == Part::Frag) {
        Frag f = load_frag(s, part.hash);
        r["name"] = file + ":" + parent + "#" + f.id;
        r["target"] = f.id; r["kind"] = "fragment"; r["label"] = f.label;
        regions.push_back(r);
        append(f.text);
      } else {
        Def d = load_def(s, part.hash);
        std::string member = member_name(d.name, ++seen[d.name]);
        std::string path = parent.empty() ? member : parent + "." + member;
        std::string name = qualify(file, path);
        r["name"] = name; r["target"] = ns.lineage.at(name); r["kind"] = d.kind;
        r["label"] = d.name;
        regions.push_back(r);
        walk(d.parts, path);
      }
      regions[slot]["end_line"] = line;
      regions[slot]["end_character"] = character;
      regions[slot]["start_byte"] = start;
      regions[slot]["end_byte"] = text.size();
    }
  };
  std::string language;
  if (entry->second.kind == "blob") append(s.must_get(entry->second.hash).body);
  else {
    auto trail = load_file(s, entry->second.hash);
    language = trail.lang;
    walk(trail.parts, "");
  }
  bool binary = !is_utf8(text) || text.find('\0') != std::string::npos;
  return {{"file",file}, {"hash",entry->second.hash}, {"namespace",ns_hash},
          {"kind",entry->second.kind}, {"language",language}, {"binary",binary},
          {"code",binary ? "" : text}, {"regions",regions}};
}

json checkout_queues(Repo& repo, const std::string& target) {
  auto c = coordination(repo);
  std::map<std::string, json> groups;
  auto held_locks=c->locks();
  for (auto& l : held_locks) {
    if (!target.empty() && target != l.target) continue;
    groups[l.target] = {{"target",l.target}, {"name",l.name}, {"holder",l.holder},
      {"work",l.work}, {"expires",l.expires}, {"waiting",json::array()}};
  }
  RequestFilter filter;
  filter.target = target;
  auto requests = c->requests(filter);
  std::sort(requests.begin(), requests.end(), [](const Request& a, const Request& b) {
    return a.priority != b.priority ? a.priority > b.priority : a.id < b.id;
  });
  for (auto& r : requests) {
    if (!r.is_open()) continue;
    if (!groups.count(r.target)) groups[r.target] = {{"target",r.target},{"name",r.name},
      {"holder",""},{"work",""},{"expires",0},{"waiting",json::array()}};
    if(groups[r.target]["holder"]=="")for(auto& held:held_locks)
      if(held.holder!=r.requester&&checkout_names_overlap(held.name,r.name)) {
        groups[r.target]["holder"]=held.holder;groups[r.target]["work"]=held.work;
        groups[r.target]["expires"]=held.expires;groups[r.target]["blocked_by"]=held.target;break;
      }
    auto& waiting = groups[r.target]["waiting"];
    auto item = r.to_json();
    item["position"] = waiting.size()+1;
    waiting.push_back(item);
  }
  json out = json::array();
  for (auto& [id, group] : groups) out.push_back(group);
  return out;
}

json editor_checkout(Repo& repo, const std::string& file, const std::string& target,
                     const std::string& action) {
  json region = region_in(repo, file, target);
  std::string name = region["name"];
  if (action == "release") return {{"released",release_lock(repo,target)}};
  if (action == "queue") {
    Request r;
    r.kind = "lock"; r.target = target; r.name = name; r.requester = repo.agent();
    r.requester_work = current_work_id(repo);
    return coordination(repo)->add_request(r).to_json();
  }
  if (action != "acquire") throw std::runtime_error("checkout action must be acquire, queue or release");
  auto held = acquire_lock(repo,target,name);
  return {{"checked_out",true},{"target",target},{"holder",held.holder},{"expires",held.expires}};
}

json editor_save(Repo& repo, const std::string& file, const std::string& target,
                 const std::string& base, const std::string& code, const std::string& reason) {
  if (base.empty() || trim(reason).empty()) throw std::runtime_error("a base hash and change reason are required");
  json region = region_in(repo,file,target);
  if (region["hash"] != base) throw std::runtime_error("stored region changed; refresh and reconcile your edit");
  acquire_lock(repo,target,region["name"]);
  Namespace ns = repo.work_ns();
  if (region["kind"] != "fragment") {
    auto outcome = replace_def(repo,ns,region["name"],code,base,reason);
    if (!outcome.ok) throw std::runtime_error(outcome.error);
    commit_edits(repo,ns,{&outcome},reason);
    return {{"stored",outcome.changed},{"namespace",repo.work_ns_hash()}};
  }
  Store& s = repo.store();
  Hash before = repo.work_ns_hash();
  auto trail = load_file(s,ns.files.at(file).hash);
  bool changed = false;
  std::function<bool(std::vector<Part>&)> update = [&](std::vector<Part>& parts) {
    bool found = false;
    for (auto& part : parts) {
      if (part.type == Part::Frag) {
        Frag f = load_frag(s,part.hash);
        if (f.id != target) continue;
        if (part.hash != base) throw std::runtime_error("stored fragment changed; refresh and reconcile your edit");
        f.text = code; part.hash = put_frag(s,f); found = true;
      } else if (part.type == Part::Def) {
        Def d = load_def(s,part.hash);
        if (update(d.parts)) {
          part.hash = finish_def(s,*language_by_name(d.lang),d);
          found = true;
        }
      }
    }
    return found;
  };
  changed = update(trail.parts);
  if (!changed) throw std::runtime_error("fragment no longer exists");
  ns.files[file] = {"file",put_file(s,trail)};
  s.transaction([&] {
    if (repo.work_ns_hash() != before) throw std::runtime_error("working store changed; retry from current definitions");
    repo.set_work_ns(ns,"update",reason);
  });
  return {{"stored",json::array({region["name"]})},{"namespace",repo.work_ns_hash()}};
}

json put_blob_text(Repo& repo, const std::string& file, const std::string& base,
                   const std::string& code, const std::string& reason) {
  check_editor_path(file);
  if (trim(reason).empty()) throw std::runtime_error("a change reason is required");
  if (!is_utf8(code) || code.find('\0') != std::string::npos) throw std::runtime_error("expected UTF-8 text");
  if (language_for_path(file)) throw std::runtime_error("edit parsed source through its stored definitions");
  Store& s = repo.store();
  Hash hash;
  s.transaction([&] {
    Namespace ns = repo.work_ns();
    auto old = ns.files.find(file);
    if (old == ns.files.end() ? !base.empty() : old->second.kind != "blob" || old->second.hash != base)
      throw std::runtime_error("stored file changed; read its current hash before saving");
    acquire_lock(repo,"file:"+file,file);
    hash = s.put("blob",code);
    ns.files[file] = {"blob",hash};
    repo.set_work_ns(ns,"update",reason);
  });
  return {{"file",file},{"hash",hash},{"namespace",repo.work_ns_hash()}};
}
}
