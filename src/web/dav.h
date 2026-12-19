#pragma once
// A project's stored files as a folder: a small read-only WebDAV server, so
// Explorer (Windows), Finder (macOS) and the file managers of Linux open a
// store and move through it like any folder, with no driver to install
// (hs browse; docs/EXPLORER.md).
//
// What it serves: the files of one branch's working state (or of a commit),
// rendered as normal source files, under one top folder named after the
// project:
//
//   http://127.0.0.1:<port>/<name>/src/ops/layout.cpp
//   \\127.0.0.1@<port>\<name>\src\ops\layout.cpp      (Windows)
//
// It only reads. Nothing is rendered to disk, browsing takes no lock, and
// every request that would change something is refused: changes go through
// hashstash (the tools, the editor extension), where locks apply. It listens
// on this machine's loopback address only and answers only requests made to
// that address.
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "ops/repo.h"

namespace hs {

struct DavResponse {
  int status = 200;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  std::string header(const std::string& name) const;
};

// The store as a tree of folders and files, read through a snapshot that is
// taken again when it is older than a second or two, so the folder follows
// the store while agents change it.
class DavView {
 public:
  // open: a read-only handle on the store. name: the top folder's name.
  // ref: work | head | head~N | a commit ("" = work).
  DavView(std::function<std::unique_ptr<Repo>()> open, std::string name, std::string ref = "");

  // One request: method, the path as it came (percent-encoded), and the
  // headers that matter (Depth, Range, Host). No sockets: used by the server
  // below and by the tests.
  DavResponse handle(const std::string& method, const std::string& raw_path,
                     const std::map<std::string, std::string>& headers);
  const std::string& name() const { return name_; }
  // Drops the snapshot (the next request takes a new one): an idle server holds no memory for it.
  void release();

 private:
  struct Node {
    bool folder = true;
    std::string entry_hash, kind;  // file
    std::map<std::string, std::unique_ptr<Node>> children;
  };
  struct Snapshot {
    std::unique_ptr<Repo> repo;
    Namespace ns, head;
    std::string ns_hash;
    long long head_time = 0, taken = 0;
    Node root;
  };
  Snapshot& snapshot();
  const Node* find(Snapshot& s, const std::vector<std::string>& parts);
  std::uintmax_t size_of(Snapshot& s, const Node& n);
  long long modified(Snapshot& s, const std::string& path, const Node& n);
  std::string props(Snapshot& s, const std::string& href, const std::string& display, const std::string& path, const Node& n);

  std::function<std::unique_ptr<Repo>()> open_;
  std::string name_, ref_;
  std::mutex mu_;
  std::unique_ptr<Snapshot> snap_;
  std::chrono::steady_clock::time_point snap_at_{};
  std::map<std::string, std::uintmax_t> sizes_;  // by entry hash: a rendered file's size
  long long started_;
};

// HTTP/1.1 on 127.0.0.1 for one view.
class DavServer {
 public:
  explicit DavServer(DavView& view);
  ~DavServer();
  // Listens on the first free port of [first, first + tries); 0 if none is free.
  int listen_on(int first, int tries = 1);
  // Serves until stop() is called, or, when idle_seconds > 0, nothing has asked for that long.
  void serve(int idle_seconds = 0);
  void stop();
  int port() const { return port_; }
  // A request for this path, made from this machine, stops the server (hs browse --stop).
  void set_stop_path(const std::string& path) { stop_path_ = path; }

 private:
  void connection(std::intptr_t fd);
  DavView& view_;
  std::intptr_t listener_ = -1;
  int port_ = 0;
  std::string stop_path_;
  std::atomic<bool> running_{false};
  std::atomic<int> open_{0};
  std::atomic<long long> last_request_{0};
};

std::string percent_decode(const std::string& s);
std::string percent_encode_path(const std::string& s);

}  // namespace hs
