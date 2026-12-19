#pragma once
// hs browse: a store opened in the file manager, like a folder.
//
// What can be opened (the path given, or the folder hs is run in):
//   a project folder, or anything inside one          its .hs/store.db
//   a store.db named directly                          that store
//   <name>.hashstash                                   either a whole store in one file (hs browse
//                                                      --export makes one: a consistent copy without
//                                                      locks), or a small pointer file beside a
//                                                      project's .hs (hs browse --link makes one), so
//                                                      there is something to double-click
// A file that is not a hashstash store of this format is refused, and nothing
// is written to it: stores are opened read-only.
//
// The store is served by a small program in the background (web/dav.h) on
// this machine's loopback address; the file manager is pointed at it:
//   Windows   \\127.0.0.1@<port>\<name>   (the built-in WebDAV client)
//   macOS     mounted with mount_webdav and opened in Finder
//   Linux     dav://127.0.0.1:<port>/<name>/ through gio, where there is one
// A store keeps its port from one time to the next where it can, so a window
// left open, or a pinned folder, works again after the server is started
// again. The server ends by itself when nothing has asked it anything for a
// while (two hours unless --idle says otherwise), or with hs browse --stop.
#include <nlohmann/json.hpp>

#include <memory>
#include <string>
#include <vector>

#include "ops/repo.h"

namespace hs {

struct BrowseTarget {
  fs::path root;        // the project folder, when the store is a project's
  fs::path store_file;  // the store itself, when it stands alone
  std::string name;     // the top folder's name: the project's
  std::string key() const;  // what tells this store from another: its path
};

// Finds the store behind a path. Throws, saying why, when there is none.
BrowseTarget browse_target(const fs::path& path);
std::unique_ptr<Repo> open_browse_repo(const BrowseTarget& target);

struct BrowseSession {
  int port = 0;
  long long pid = 0, started = 0;
  std::string store, name, ref, stop_path;
  nlohmann::json to_json() const;
};
// The servers running for this user, each checked to answer.
std::vector<BrowseSession> browse_sessions();

struct BrowseOptions {
  std::string ref;        // work (default) | head | head~N | a commit
  int port = 0;           // 0: the store's usual one
  int idle_minutes = 120; // the server ends after this long with no requests (0: never)
  bool open = true;       // show it in the file manager
};
// Makes sure a server runs for the store (starting one in the background if
// none does) and, asked, opens the file manager on it. Returns {"name",
// "port", "url", "location", "started", "opened", "note"}.
nlohmann::json browse_start(const BrowseTarget& target, const BrowseOptions& options);
// Serves in this process until stopped or idle (what the background program runs).
int browse_serve(const BrowseTarget& target, const BrowseOptions& options);
// Stops the server of one store, or all of them (target null). Returns how many were stopped.
int browse_stop(const BrowseTarget* target);

// Where the file manager finds a served store.
std::string browse_location(int port, const std::string& name);

// A consistent copy of the whole store in one file, without its locks: for
// carrying a project around or handing it to someone to look at.
nlohmann::json browse_export(Repo& repo, const fs::path& out);
// A pointer file <project>.hashstash in the project folder: something to double-click.
fs::path browse_link(Repo& repo);
// Windows: makes *.hashstash open with hs browse for this user (on = false removes it);
// with folders, also adds "Browse hashstash store" to the menu of folders.
// Elsewhere: says what to run instead.
nlohmann::json browse_register(bool on, bool folders);

// Tells the user something when there is no terminal to print to (started by a double-click).
void browse_message(const std::string& text, bool error);

}  // namespace hs
