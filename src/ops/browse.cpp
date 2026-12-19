#include "ops/browse.h"

#include <httplib.h>
#include <sqlite3.h>

#include <chrono>
#include <fstream>
#include <iostream>
#include <thread>

#include "core/hash.h"
#include "core/version.h"
#include "web/dav.h"

#ifdef _WIN32
#include <shellapi.h>
#include <shlobj.h>
#include <winnetwk.h>
#else
#include <unistd.h>
#endif

namespace hs {

using json = nlohmann::json;

namespace {

const char* kSqliteMagic = "SQLite format 3";

fs::path home_dir() {
#ifdef _WIN32
  const char* h = std::getenv("USERPROFILE");
#else
  const char* h = std::getenv("HOME");
#endif
  return h && *h ? from_utf8(h) : fs::temp_directory_path();
}

// Where this user's running servers are written down.
fs::path state_dir() {
#if defined(_WIN32)
  const char* base = std::getenv("LOCALAPPDATA");
  fs::path dir = (base && *base ? from_utf8(base) : home_dir()) / "hashstash" / "browse";
#elif defined(__APPLE__)
  fs::path dir = home_dir() / "Library" / "Application Support" / "Hashstash" / "browse";
#else
  const char* base = std::getenv("XDG_STATE_HOME");
  fs::path dir = (base && *base ? from_utf8(base) : home_dir() / ".local" / "state") / "hashstash" / "browse";
#endif
  std::error_code ec;
  fs::create_directories(dir, ec);
  return dir;
}

long long own_pid() {
#ifdef _WIN32
  return (long long)GetCurrentProcessId();
#else
  return (long long)getpid();
#endif
}

bool is_sqlite_file(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  char head[16] = {0};
  in.read(head, sizeof head);
  return in.gcount() == 16 && std::string(head, 15) == kSqliteMagic;
}

// Does a hashstash browse server answer on this port?
bool answers(int port) {
  httplib::Client cli("127.0.0.1", port);
  cli.set_connection_timeout(0, 600000);
  cli.set_read_timeout(2, 0);
  auto res = cli.Options("/");
  return res && res->get_header_value("Server") == "hashstash" && res->has_header("DAV");
}

std::optional<BrowseSession> read_session(const fs::path& file) {
  try {
    json j = json::parse(read_file(file));
    BrowseSession s;
    s.port = j.value("port", 0);
    s.pid = j.value("pid", 0LL);
    s.started = j.value("started", 0LL);
    s.store = j.value("store", "");
    s.name = j.value("name", "");
    s.ref = j.value("ref", "");
    s.stop_path = j.value("stop_path", "");
    if (s.port > 0) return s;
  } catch (...) {
  }
  return std::nullopt;
}

fs::path session_file(int port) { return state_dir() / (std::to_string(port) + ".json"); }

#ifdef __APPLE__
fs::path mount_point(const BrowseSession& s) {
  return home_dir() / "Library" / "Application Support" / "Hashstash" / "mounts" / from_utf8(s.name + "-" + std::to_string(s.port));
}
bool is_mounted(const fs::path& at) {
  RunResult r = run_program(fs::path(), {"/sbin/mount"});
  return r.output.find(" on " + at.string() + " ") != std::string::npos;
}
#endif

std::optional<BrowseSession> session_for(const BrowseTarget& target, const std::string& ref) {
  for (auto& s : browse_sessions())
    if (s.store == target.key() && s.ref == ref) return s;
  return std::nullopt;
}

uint32_t fnv(const std::string& s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) h = (h ^ c) * 16777619u;
  return h;
}

}  // namespace

std::string BrowseTarget::key() const {
  std::string k = to_generic(store_file.empty() ? root / ".hs" / "store.db" : store_file);
#ifdef _WIN32
  for (auto& c : k) c = (char)std::tolower((unsigned char)c);
#endif
  return k;
}

json BrowseSession::to_json() const {
  return {{"port", port}, {"pid", pid}, {"started", started}, {"store", store}, {"name", name}, {"ref", ref},
          {"url", "http://127.0.0.1:" + std::to_string(port) + "/" + percent_encode_path(name) + "/"},
          {"location", browse_location(port, name)}};
}

std::unique_ptr<Repo> open_browse_repo(const BrowseTarget& target) {
  return target.store_file.empty() ? Repo::open_readonly(target.root) : Repo::open_store_file(target.store_file);
}

BrowseTarget browse_target(const fs::path& path_in) {
  std::error_code ec;
  fs::path p = fs::weakly_canonical(fs::absolute(path_in), ec);
  if (ec) p = fs::absolute(path_in);
  BrowseTarget t;
  if (fs::is_directory(p, ec)) {
    if (p.filename() == ".hs" && fs::exists(p / "store.db", ec)) {
      t.root = p.parent_path();
    } else {
      auto root = Repo::find_root(p);
      if (!root || !fs::exists(*root / ".hs" / "store.db", ec))
        throw std::runtime_error(to_generic(p) + " is not inside a hashstash project (no .hs folder with a store here or above)");
      t.root = *root;
    }
  } else if (fs::is_regular_file(p, ec)) {
    if (is_sqlite_file(p)) {
      if (p.filename() == "store.db" && p.parent_path().filename() == ".hs") t.root = p.parent_path().parent_path();
      else t.store_file = p;
    } else {
      // A pointer file: a line of JSON that says where the store is, relative to itself.
      json j;
      try {
        if (fs::file_size(p) > 4096) throw std::runtime_error("too large");
        j = json::parse(read_file(p));
      } catch (...) {
        throw std::runtime_error(to_generic(p) + " is not a hashstash store");
      }
      std::string rel = j.is_object() ? j.value("store", "") : "";
      fs::path db = fs::weakly_canonical(p.parent_path() / from_utf8(rel), ec);
      if (rel.empty() || db.filename() != "store.db" || db.parent_path().filename() != ".hs" || !fs::exists(db, ec))
        throw std::runtime_error(to_generic(p) + " points to no hashstash store (it says: " + (rel.empty() ? "nothing" : rel) + ")");
      t.root = db.parent_path().parent_path();
    }
  } else {
    throw std::runtime_error("no such file or folder: " + to_generic(path_in));
  }
  // Opening it read-only is the check that it is a store, and of this format.
  std::unique_ptr<Repo> repo;
  try {
    repo = open_browse_repo(t);
  } catch (OldStoreFormat& e) {
    throw std::runtime_error(std::string(e.what()) + " (convert it first: hs migrate)");
  } catch (std::exception& e) {
    throw std::runtime_error(to_generic(t.store_file.empty() ? t.root : t.store_file) +
                             " is not a hashstash store this version can read (" + e.what() + ")");
  }
  t.name = repo->config().project;
  if (t.name.empty()) t.name = repo->store().ref("project/name").value_or("");
  if (t.name.empty()) t.name = to_generic(t.store_file.empty() ? t.root.filename() : t.store_file.stem());
  return t;
}

std::vector<BrowseSession> browse_sessions() {
  std::vector<BrowseSession> out;
  std::error_code ec;
  for (auto& e : fs::directory_iterator(state_dir(), ec)) {
    if (e.path().extension() != ".json") continue;
    auto s = read_session(e.path());
    if (s && answers(s->port)) out.push_back(*s);
    else if (!s || now_seconds() - s->started > 10) fs::remove(e.path(), ec);  // left behind by a server that is gone
  }
  return out;
}

std::string browse_location(int port, const std::string& name) {
#if defined(_WIN32)
  return "\\\\127.0.0.1@" + std::to_string(port) + "\\" + name;
#elif defined(__APPLE__)
  BrowseSession s;
  s.port = port, s.name = name;
  return to_generic(mount_point(s));
#else
  return "dav://127.0.0.1:" + std::to_string(port) + "/" + percent_encode_path(name) + "/";
#endif
}

int browse_serve(const BrowseTarget& target, const BrowseOptions& options) {
  DavView view([target] { return open_browse_repo(target); }, target.name, options.ref);
  DavServer server(view);
  // The store's usual port: the same one each time, where it is free.
  int first = options.port ? options.port : 7440 + (int)(fnv(target.key() + "|" + options.ref) % 40);
  int port = server.listen_on(first, options.port ? 1 : 40);
  if (!port) throw std::runtime_error("no free port to serve the store on (tried from " + std::to_string(first) + ")");
  BrowseSession s;
  s.port = port, s.pid = own_pid(), s.started = now_seconds();
  s.store = target.key(), s.name = view.name(), s.ref = options.ref;
  s.stop_path = "/.hashstash-stop-" + random_hex(12);
  server.set_stop_path(s.stop_path);
  json j = s.to_json();
  j["stop_path"] = s.stop_path;
  write_file(session_file(port), j.dump(2));
  std::cout << "Serving " << s.name << " (" << s.store << ") read-only at " << j.value("url", "") << std::endl;
  server.serve(options.idle_minutes * 60);
  std::error_code ec;
  fs::remove(session_file(port), ec);
#ifdef __APPLE__
  if (is_mounted(mount_point(s))) run_program(fs::path(), {"/sbin/umount", mount_point(s).string()});
#endif
  return 0;
}

json browse_start(const BrowseTarget& target, const BrowseOptions& options) {
  json out;
  auto running = session_for(target, options.ref);
  out["started"] = !running;
  if (!running) {
    std::string exe = own_executable();
    if (exe.empty()) throw std::runtime_error("cannot tell where this program is, to start the server");
    std::vector<std::string> argv = {exe, "browse", to_generic(target.store_file.empty() ? target.root : target.store_file),
                                     "--serve", "--idle=" + std::to_string(options.idle_minutes)};
    if (options.port) argv.push_back("--port"), argv.push_back(std::to_string(options.port));
    if (!options.ref.empty()) argv.push_back("--at"), argv.push_back(options.ref);
    if (!spawn_detached(argv, state_dir() / "browse.log")) throw std::runtime_error("could not start the server");
    for (int i = 0; i < 80 && !running; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      running = session_for(target, options.ref);
    }
    if (!running) throw std::runtime_error("the server did not start; see " + to_generic(state_dir() / "browse.log"));
  }
  out.update(running->to_json());
  out["opened"] = false;
  if (!options.open) return out;
  const std::string url = out.value("url", "");
#if defined(_WIN32)
  // Explorer reaches it through the built-in WebDAV client (the WebClient service, started on demand).
  std::string location = browse_location(running->port, running->name);
  std::wstring wide(location.begin(), location.end());
  {
    int n = MultiByteToWideChar(CP_UTF8, 0, location.data(), (int)location.size(), nullptr, 0);
    wide.assign((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, location.data(), (int)location.size(), wide.data(), n);
  }
  // Connecting first is what starts that service when it is not running yet (as "net use" does);
  // Explorer alone would say the folder does not exist.
  NETRESOURCEW share{};
  share.dwType = RESOURCETYPE_DISK;
  share.lpRemoteName = wide.data();
  DWORD connected = WNetAddConnection2W(&share, nullptr, nullptr, 0);
  auto code = (INT_PTR)ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  if (connected != NO_ERROR && code > 32) out["note"] = "Windows could not connect to the folder itself (error " + std::to_string(connected) + "); Explorer was asked to open it anyway.";
  out["opened"] = code > 32;
  if (code <= 32)
    out["note"] = "Explorer could not open " + location + ". The Windows WebDAV client (the WebClient service) may be "
                  "turned off: start it (services.msc, WebClient) or open " + url + " in a browser.";
#elif defined(__APPLE__)
  fs::path at = mount_point(*running);
  std::error_code ec;
  fs::create_directories(at, ec);
  bool mounted = is_mounted(at);
  if (!mounted) {
    RunResult m = run_program(fs::path(), {"/sbin/mount_webdav", "-S", "-v", running->name, url, at.string()});
    mounted = m.code == 0;
    if (!mounted) out["note"] = "mount_webdav could not mount " + url + ": " + trim(m.output) + ". In Finder: Go > Connect to Server, " + url;
  }
  if (mounted) out["opened"] = run_program(fs::path(), {"/usr/bin/open", at.string()}).code == 0;
#else
  RunResult m = run_program(fs::path(), {"gio", "mount", out.value("location", "")});
  RunResult o = run_program(fs::path(), {"xdg-open", out.value("location", "")});
  out["opened"] = o.code == 0;
  if (o.code != 0)
    out["note"] = "Open " + out.value("location", "") + " in your file manager (a WebDAV address), or " + url + " in a browser." +
                  (m.code != 0 && !trim(m.output).empty() ? " (" + trim(m.output) + ")" : "");
#endif
  return out;
}

int browse_stop(const BrowseTarget* target) {
  int stopped = 0;
  for (auto& s : browse_sessions()) {
    if (target && s.store != target->key()) continue;
#ifdef __APPLE__
    if (is_mounted(mount_point(s))) run_program(fs::path(), {"/sbin/umount", mount_point(s).string()});
#endif
#ifdef _WIN32
    {
      std::string location = browse_location(s.port, s.name);
      std::wstring wide(location.begin(), location.end());
      WNetCancelConnection2W(wide.c_str(), 0, TRUE);
    }
#endif
    httplib::Client cli("127.0.0.1", s.port);
    cli.set_connection_timeout(1, 0);
    cli.set_read_timeout(2, 0);
    auto res = cli.Get(s.stop_path);
    if (res && res->status == 200) ++stopped;
    for (int i = 0; i < 30 && answers(s.port); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::error_code ec;
    fs::remove(session_file(s.port), ec);
  }
  return stopped;
}

json browse_export(Repo& repo, const fs::path& out_in) {
  fs::path out = fs::absolute(out_in);
  if (out.extension() != ".hashstash") out += ".hashstash";
  if (fs::exists(out)) throw std::runtime_error(to_generic(out) + " exists already: name another file, or delete it first");
  if (out.has_parent_path()) fs::create_directories(out.parent_path());
  // A consistent copy whatever is in the write-ahead log, with no files beside it.
  {
    Stmt st(repo.store().db(), "VACUUM INTO ?");
    st.bind(1, to_generic(out));
    st.step();
  }
  // The copy is for reading: it carries no locks (editing authority stays with
  // the store it came from) and needs no log file beside it.
  sqlite3* db = nullptr;
  if (sqlite3_open_v2(to_generic(out).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
    std::string why = db ? sqlite3_errmsg(db) : "out of memory";
    sqlite3_close(db);
    throw std::runtime_error("could not finish " + to_generic(out) + ": " + why);
  }
  char* err = nullptr;
  int rc = sqlite3_exec(db, "PRAGMA journal_mode=DELETE; DELETE FROM lock;", nullptr, nullptr, &err);
  std::string why = err ? err : "";
  sqlite3_free(err);
  sqlite3_close(db);
  if (rc != SQLITE_OK) throw std::runtime_error("could not finish " + to_generic(out) + ": " + why);
  return {{"file", to_generic(out)}, {"bytes", (unsigned long long)fs::file_size(out)}, {"project", repo.config().project},
          {"note", "A whole copy of the store as it is now, without locks. Open it with: hs browse " + to_generic(out)}};
}

fs::path browse_link(Repo& repo) {
  std::string name = repo.config().project.empty() ? to_generic(repo.root().filename()) : repo.config().project;
  fs::path file = repo.root() / from_utf8(name + ".hashstash");
  write_file(file, json{{"hashstash", "pointer"}, {"project", name}, {"store", ".hs/store.db"}}.dump() + "\n");
  return file;
}

void browse_message(const std::string& text, bool error) {
#ifdef _WIN32
  int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0);
  std::wstring wide((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), wide.data(), n);
  MessageBoxW(nullptr, wide.c_str(), L"Hashstash", MB_OK | (error ? MB_ICONWARNING : MB_ICONINFORMATION));
#elif defined(__APPLE__)
  std::string quoted;
  for (char c : text) quoted += (c == '"' || c == '\\') ? std::string("\\") + c : std::string(1, c);
  run_program(fs::path(), {"/usr/bin/osascript", "-e", "display dialog \"" + quoted + "\" with title \"Hashstash\" buttons {\"OK\"} default button 1" +
                                                              (error ? " with icon caution" : "")});
#else
  (error ? std::cerr : std::cout) << text << std::endl;
#endif
}

#ifdef _WIN32
namespace {
std::wstring widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}
void set_key(const std::wstring& key, const std::wstring& value_name, const std::string& value) {
  HKEY h;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &h, nullptr) != ERROR_SUCCESS)
    throw std::runtime_error("could not write to the registry");
  std::wstring w = widen(value);
  RegSetValueExW(h, value_name.empty() ? nullptr : value_name.c_str(), 0, REG_SZ, (const BYTE*)w.c_str(), (DWORD)((w.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(h);
}
}  // namespace
#endif

json browse_register(bool on, bool folders) {
#ifdef _WIN32
  const std::wstring classes = L"Software\\Classes\\";
  std::string exe = own_executable();
  for (auto& c : exe)
    if (c == '/') c = '\\';
  // conhost --headless: the client is a console program, and this starts it with no window at all.
  std::string command = "\"%SystemRoot%\\System32\\conhost.exe\" --headless \"" + exe + "\" browse \"%1\" --shell";
  {
    wchar_t expanded[2048];
    std::wstring w = widen(command);
    DWORD n = ExpandEnvironmentStringsW(w.c_str(), expanded, 2048);
    if (n && n < 2048) {
      int m = WideCharToMultiByte(CP_UTF8, 0, expanded, -1, nullptr, 0, nullptr, nullptr);
      std::string s((size_t)m, '\0');
      WideCharToMultiByte(CP_UTF8, 0, expanded, -1, s.data(), m, nullptr, nullptr);
      command = s.c_str();
    }
  }
  json out = {{"registered", on}, {"command", command}};
  if (on) {
    set_key(classes + L".hashstash", L"", "Hashstash.Store");
    set_key(classes + L"Hashstash.Store", L"", "Hashstash store");
    set_key(classes + L"Hashstash.Store\\DefaultIcon", L"", "%SystemRoot%\\System32\\imageres.dll,-1023");
    set_key(classes + L"Hashstash.Store\\shell\\open\\command", L"", command);
    if (folders) {
      set_key(classes + L"Directory\\shell\\Hashstash", L"", "Browse hashstash store");
      set_key(classes + L"Directory\\shell\\Hashstash\\command", L"", command);
    }
    out["note"] = std::string("Files named *.hashstash now open in Explorer as folders (for this user).") +
                  (folders ? " Folders have \"Browse hashstash store\" in their menu." : "") +
                  " hs browse --link puts one in a project folder; hs browse --unregister takes this back.";
  } else {
    RegDeleteTreeW(HKEY_CURRENT_USER, (classes + L"Hashstash.Store").c_str());
    RegDeleteTreeW(HKEY_CURRENT_USER, (classes + L"Directory\\shell\\Hashstash").c_str());
    HKEY h;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, (classes + L".hashstash").c_str(), 0, KEY_READ, &h) == ERROR_SUCCESS) {
      RegCloseKey(h);
      RegDeleteTreeW(HKEY_CURRENT_USER, (classes + L".hashstash").c_str());
    }
    out["note"] = "*.hashstash files and folders are no longer opened by hs.";
  }
  SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
  return out;
#elif defined(__APPLE__)
  (void)folders;
  return {{"registered", false},
          {"note", std::string(on ? "On macOS a small application opens *.hashstash files and project folders in Finder. Make it with: "
                                  : "Remove the application made by: ") +
                       "/opt/hashstash/share/hashstash/macos/register-browser.sh" + (on ? "" : " --remove") +
                       "  (in the source: tools/macos/register-browser.sh)"}};
#else
  (void)on, (void)folders;
  return {{"registered", false}, {"note", "There is no file type to register here: run hs browse <store> from a terminal."}};
#endif
}

}  // namespace hs
