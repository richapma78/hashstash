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
#include "ops/import_render.h"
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
struct StoredRegion {
  json region;
  std::string text;  // its bytes in the document
};
StoredRegion region_in(Repo& repo, const std::string& file, const std::string& target) {
  auto document = editor_document(repo, file);
  const std::string& code = document["code"].get_ref<const std::string&>();
  for (auto& region : document["regions"])
    if (region["target"] == target) {
      size_t from = region["start_byte"], to = region["end_byte"];
      return {region, from <= to && to <= code.size() ? code.substr(from, to - from) : std::string()};
    }
  throw std::runtime_error("the stored region no longer exists; refresh the document");
}
// Another agent's lock on this region, or on one that overlaps it.
std::optional<LockInfo> lock_in_the_way(Repo& repo, const std::string& target, const std::string& name) {
  for (auto& l : current_locks(repo))
    if (l.holder != repo.agent() && (l.target == target || checkout_names_overlap(l.name, name))) return l;
  return std::nullopt;
}
void add_lock_terms(Repo& repo, json& out, const LockInfo& held) {
  out["key"] = lock_key(held);
  out["expires_in_seconds"] = lock_seconds_left(held);
  out["until"] = format_time(held.expires);
  out["waiting"] = held.waiting;        // other agents queued for it
  out["terms"] = lock_terms(repo, held);
}
// After a write under a lock others are queued for: say so, with the time left.
json with_waiting(Repo& repo, json out, const LockInfo& held) {
  if (held.waiting > 0)
    out["lock"] = {{"waiting", held.waiting}, {"expires_in_seconds", lock_seconds_left(held)},
                   {"until", format_time(held.expires)}, {"note", lock_terms(repo, held)}};
  return out;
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
  std::string name = region_in(repo, file, target).region["name"];
  if (action == "release") return {{"released",release_lock(repo,target)}};
  if (action == "queue") {
    auto held = lock_in_the_way(repo, target, name);
    if (!held) throw std::runtime_error(name + " is not locked: lock it and make the change yourself");
    LockWait wait = queue_for_lock(repo, target, name, *held);
    json out = coordination(repo)->request(wait.request)->to_json();
    out["wait"] = wait.to_json();
    out["next"] = wait.instructions("acquire the checkout again");
    return out;
  }
  if (action != "acquire") throw std::runtime_error("checkout action must be acquire, queue or release");
  auto held = acquire_lock(repo,target,name);
  auto stored = region_in(repo, file, target);  // read under the lock: what a save must be based on
  json out = {{"checked_out",true},{"target",target},{"holder",held.holder},{"expires",held.expires},
              {"hash",stored.region["hash"]},{"original",stored.text}};
  add_lock_terms(repo, out, held);
  return out;
}

json editor_save(Repo& repo, const std::string& file, const std::string& target,
                 const std::string& key, const std::string& original, const std::string& code,
                 const std::string& reason, const std::string& base_in) {
  if (trim(reason).empty()) throw std::runtime_error("a change reason is required");
  auto stored = region_in(repo,file,target);
  json& region = stored.region;
  std::string name = region["name"];
  LockInfo held = require_lock_key(repo,target,name,key);
  require_original_text(name,original,stored.text);
  Hash base = region["hash"];
  if (!base_in.empty() && base_in != base) throw WriteRefused("original_changed",0,original_changed_message(name));
  Namespace ns = repo.work_ns();
  if (region["kind"] != "fragment") {
    auto outcome = replace_def(repo,ns,region["name"],code,base,reason);
    if (!outcome.ok) throw std::runtime_error(outcome.error);
    commit_edits(repo,ns,{&outcome},reason);
    return with_waiting(repo,{{"stored",outcome.changed},{"namespace",repo.work_ns_hash()}},held);
  }
  Store& s = repo.store();
  auto trail = load_file(s,ns.files.at(file).hash);
  bool changed = false;
  std::function<bool(std::vector<Part>&)> update = [&](std::vector<Part>& parts) {
    bool found = false;
    for (auto& part : parts) {
      if (part.type == Part::Frag) {
        Frag f = load_frag(s,part.hash);
        if (f.id != target) continue;
        if (part.hash != base) throw WriteRefused("original_changed",0,original_changed_message(name));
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
  repo.set_work_ns(ns,"update",reason);  // writes the fragment's row, checked to be the one read
  return with_waiting(repo,{{"stored",json::array({region["name"]})},{"namespace",repo.work_ns_hash()}},held);
}

json put_blob_text(Repo& repo, const std::string& file, const std::string& key,
                   const std::string& original, const std::string& code, const std::string& reason) {
  check_editor_path(file);
  check_import_allowed(repo, file);
  if (trim(reason).empty()) throw std::runtime_error("a change reason is required");
  if (!is_utf8(code) || code.find('\0') != std::string::npos) throw std::runtime_error("expected UTF-8 text");
  if (language_for_path(file)) throw std::runtime_error("edit parsed source through its stored definitions");
  Store& s = repo.store();
  std::string target = "file:" + file;
  // Changing a stored file is a write under its lock; a new file has nothing to lock yet.
  // The lock is asked for before anything is written: with a hub that is a
  // call to it, and no write to this store waits for one. The save writes the
  // file's row only if it is still the one read here.
  Namespace ns = repo.work_ns();
  auto old = ns.files.find(file);
  bool existed = old != ns.files.end();
  std::optional<LockInfo> held;
  if (existed) {
    held = require_lock_key(repo,target,file,key);
    if (old->second.kind != "blob") throw std::runtime_error("edit parsed source through its stored definitions");
    require_original_text(file,original,s.must_get(old->second.hash).body);
  } else {
    if (!trim(original).empty())
      throw WriteRefused("original_changed",0,"Not stored: there is no stored file " + file + " (it may have been "
                         "deleted since you read it). To create it, send an empty original; if you meant to change "
                         "an existing file, find out why it is gone (hs_log, hs_diff) before writing it again.");
    held = acquire_lock(repo,target,file);  // its creator holds it until the change is committed
  }
  Hash hash = s.put("blob",code);
  ns.files[file] = {"blob",hash};
  repo.set_work_ns(ns,"update",reason);
  json out = {{"file",file},{"hash",hash},{"namespace",repo.work_ns_hash()}};
  if (!existed) add_lock_terms(repo,out,*held);
  return with_waiting(repo,out,*held);
}

    json import_file_payload(Repo& repo, const std::string& file, const std::string& base,
                             const std::string& content, const std::string& encoding,
                             const std::string& reason) {
      check_editor_path(file);
      check_import_allowed(repo, file);
      if (trim(reason).empty()) throw std::runtime_error("a change reason is required");
      constexpr size_t limit = 256ull * 1024 * 1024;
      if (content.size() > ((limit + 2) / 3) * 4)
        throw std::runtime_error("import payload exceeds 256 MiB decoded limit");
      std::string bytes;
      if (encoding == "base64") {
        bytes = base64_decode(content);
        if (base64_encode(bytes) != content) throw std::runtime_error("expected canonical base64");
      } else if (encoding == "utf8") {
        if (!is_utf8(content)) throw std::runtime_error("expected UTF-8 text");
        bytes = content;
      } else throw std::runtime_error("encoding is utf8 or base64");
      if (bytes.size() > limit) throw std::runtime_error("import payload exceeds 256 MiB decoded limit");
      Store& s = repo.store();
      // Lock, parse and store the objects first; the save then writes rows only,
      // each checked to be what was read here.
      Namespace ns = repo.work_ns(), previous = ns;
      auto old = ns.files.find(file);
      if (old == ns.files.end() ? !base.empty() : old->second.hash != base)
        throw std::runtime_error("stored file changed; read its current hash before importing");
      acquire_lock(repo, "file:" + file, file);
      FileEntry entry = store_file_unless_same(s, file, bytes, old == ns.files.end() ? nullptr : &old->second);
      ns.files[file] = entry;
      fix_lineage(s, ns, &previous);
      repo.set_work_ns(ns, "import", reason);
      return {{"file",file}, {"kind",entry.kind}, {"hash",entry.hash},
              {"bytes",bytes.size()}, {"content_hash",hash_bytes("blob",bytes)},
              {"namespace",repo.work_ns_hash()}};
    }

    static std::map<std::string, std::pair<std::string, std::string>> decode_import_batch(const json& files) {
      constexpr size_t limit = 64ull * 1024 * 1024;
      if (!files.is_array() || files.empty() || files.size() > 1000)
        throw std::runtime_error("batch import requires 1 to 1000 files");
      std::map<std::string, std::pair<std::string, std::string>> decoded;
      size_t total = 0;
      for (const auto& item : files) {
        if (!item.is_object()) throw std::runtime_error("batch file must be an object");
        for (const char* field : {"file", "base", "content", "encoding"})
          if (!item.contains(field) || !item[field].is_string())
            throw std::runtime_error(std::string("batch file requires string ") + field);
        const auto& file = item["file"].get_ref<const std::string&>();
        check_editor_path(file);
        if (file.size() > 4096 || file.back() == '/' || file.find("//") != std::string::npos)
          throw std::runtime_error("batch file must have a bounded canonical relative path");
        if (decoded.count(file)) throw std::runtime_error("duplicate path in batch import: " + file);
        const auto& content = item["content"].get_ref<const std::string&>();
        if (content.size() > ((limit + 2) / 3) * 4)
          throw std::runtime_error("batch import exceeds 64 MiB decoded limit");
        std::string bytes;
        if (item["encoding"] == "base64") {
          bytes = base64_decode(content);
          if (base64_encode(bytes) != content) throw std::runtime_error("expected canonical base64");
        } else if (item["encoding"] == "utf8") {
          if (!is_utf8(content)) throw std::runtime_error("expected UTF-8 text");
          bytes = content;
        } else throw std::runtime_error("encoding is utf8 or base64");
        if (bytes.size() > limit - total) throw std::runtime_error("batch import exceeds 64 MiB decoded limit");
        total += bytes.size();
        decoded.emplace(file, std::make_pair(item["base"].get<std::string>(), std::move(bytes)));
      }
      // A file cannot also be a directory in a rendered batch.
      for (auto it = decoded.begin(); it != decoded.end(); ++it) {
        auto child = decoded.lower_bound(it->first + "/");
        if (child != decoded.end() && starts_with(child->first, it->first + "/"))
          throw std::runtime_error("file/directory collision in batch import");
      }
      return decoded;
    }

    static void check_import_batch_bases(const Namespace& ns,
        const std::map<std::string, std::pair<std::string, std::string>>& files) {
      for (const auto& [file, value] : files) {
        auto old = ns.files.find(file);
        if (old == ns.files.end() ? !value.first.empty() : old->second.hash != value.first)
          throw std::runtime_error("stored file changed; read its current hash before importing: " + file);
        for (size_t pos = file.find('/'); pos != std::string::npos; pos = file.find('/', pos + 1))
          if (ns.files.count(file.substr(0, pos))) throw std::runtime_error("stored file/directory collision");
        auto child = ns.files.lower_bound(file + "/");
        if (child != ns.files.end() && starts_with(child->first, file + "/"))
          throw std::runtime_error("stored file/directory collision");
      }
    }

    json import_files_payload(Repo& repo, const json& files, const std::string& reason) {
      if (trim(reason).empty() || reason.size() > 4096) throw std::runtime_error("a bounded change reason is required");
      auto decoded = decode_import_batch(files);
      {
        // [import] ignore: the batch is refused whole, naming what to leave out.
        std::vector<std::string> ignored;
        for (const auto& [file, value] : decoded) {
          std::string p = import_ignored(repo.config(), file);
          if (!p.empty()) ignored.push_back(file + " (\"" + p + "\")");
        }
        if (!ignored.empty()) {
          std::string list;
          for (size_t i = 0; i < ignored.size() && i < 20; ++i) list += (i ? ", " : "") + ignored[i];
          if (ignored.size() > 20) list += ", and " + std::to_string(ignored.size() - 20) + " more";
          throw std::runtime_error("nothing imported: " + std::to_string(ignored.size()) +
                                   " file(s) match [import] ignore patterns in .hs/config.toml and are not stored: " +
                                   list + ". Leave them out of the batch.");
        }
      }
      check_import_batch_bases(repo.work_ns(), decoded);
      std::vector<std::string> acquired;
      json receipts = json::array();
      size_t total = 0;
      try {
        for (const auto& [file, value] : decoded) {
          std::string target = "file:" + file;
          auto prior = lock_on(repo, target);
          acquire_lock(repo, target, file);
          if (!prior || prior->holder != repo.agent()) acquired.push_back(target);
        }
        Store& s = repo.store();
        Namespace ns = repo.work_ns(), previous = ns;
        check_import_batch_bases(ns, decoded);
        for (const auto& [file, value] : decoded) {
          auto stored = ns.files.find(file);
          FileEntry entry = store_file_unless_same(s, file, value.second, stored == ns.files.end() ? nullptr : &stored->second);
          ns.files[file] = entry;
          total += value.second.size();
          receipts.push_back({{"file", file}, {"kind", entry.kind}, {"hash", entry.hash},
              {"bytes", value.second.size()}, {"content_hash", hash_bytes("blob", value.second)}});
        }
        fix_lineage(s, ns, &previous);
        repo.set_work_ns(ns, "import", reason);  // all of the batch's rows, or none
      } catch (...) {
        auto original = std::current_exception();
        size_t cleanup_failures = 0;
        // Release only checkouts newly acquired by this batch, never prior ownership.
        for (auto it = acquired.rbegin(); it != acquired.rend(); ++it) {
          try { release_lock(repo, *it); } catch (...) { ++cleanup_failures; }
        }
        if (cleanup_failures) throw std::runtime_error("batch import failed; namespace rolled back; some new checkouts could not be released and retain their leases");
        std::rethrow_exception(original);
      }
      return {{"files", receipts}, {"count", receipts.size()}, {"bytes", total},
              {"namespace", repo.work_ns_hash()}};
    }
}
