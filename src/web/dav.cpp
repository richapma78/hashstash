#include "web/dav.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <csignal>
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <thread>

#include "core/util.h"
#include "ops/history.h"

namespace hs {

// ---- text helpers ------------------------------------------------------------

std::string percent_decode(const std::string& s) {
  std::string out;
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) {
      out += (char)(hex(s[i + 1]) * 16 + hex(s[i + 2]));
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

std::string percent_encode_path(const std::string& s) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') out += (char)c;
    else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

namespace {

std::string xml_esc(const std::string& s) {
  std::string o;
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"': o += "&quot;"; break;
      default: o += c;
    }
  }
  return o;
}

std::tm utc(long long t) {
  std::time_t tt = (std::time_t)t;
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &tt);
#else
  gmtime_r(&tt, &tm);
#endif
  return tm;
}

// "Sat, 19 Dec 2026 10:00:00 GMT", whatever the machine's language is.
std::string http_date(long long t) {
  static const char* days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  std::tm tm = utc(t);
  char buf[64];
  std::snprintf(buf, sizeof buf, "%s, %02d %s %04d %02d:%02d:%02d GMT", days[tm.tm_wday], tm.tm_mday, months[tm.tm_mon],
                tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
  return buf;
}

std::string iso_date(long long t) {
  std::tm tm = utc(t);
  char buf[64];
  std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                tm.tm_min, tm.tm_sec);
  return buf;
}

std::string content_type(const std::string& name) {
  std::string ext = name.substr(name.find_last_of('.') == std::string::npos ? name.size() : name.find_last_of('.') + 1);
  for (auto& c : ext) c = (char)std::tolower((unsigned char)c);
  static const std::map<std::string, std::string> known = {
      {"html", "text/html"}, {"htm", "text/html"}, {"css", "text/css"}, {"json", "application/json"},
      {"png", "image/png"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"gif", "image/gif"},
      {"svg", "image/svg+xml"}, {"pdf", "application/pdf"}, {"zip", "application/zip"}, {"xml", "text/xml"}};
  auto it = known.find(ext);
  if (it != known.end()) return it->second;
  static const char* text[] = {"txt", "md", "py", "gd", "c", "h", "cc", "cpp", "hpp", "cxx", "js", "ts", "toml", "yml", "yaml",
                               "ini", "cfg", "sh", "ps1", "cmake", "tscn", "tres", "godot", "csv", "rst", "java", "cs", "rs", "go"};
  for (const char* t : text)
    if (ext == t) return "text/plain";
  return "application/octet-stream";
}

std::string lower(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

const char* reason_of(int status) {
  switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 207: return "Multi-Status";
    case 301: return "Moved Permanently";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 416: return "Range Not Satisfiable";
    case 500: return "Internal Server Error";
    default: return "OK";
  }
}

DavResponse plain(int status, const std::string& text) {
  DavResponse r;
  r.status = status;
  r.headers = {{"Content-Type", "text/plain; charset=utf-8"}};
  r.body = text;
  return r;
}

const char* kAllow = "OPTIONS, GET, HEAD, PROPFIND";

}  // namespace

std::string DavResponse::header(const std::string& name) const {
  for (auto& [k, v] : headers)
    if (lower(k) == lower(name)) return v;
  return "";
}

// ---- the view ----------------------------------------------------------------

DavView::DavView(std::function<std::unique_ptr<Repo>()> open, std::string name, std::string ref)
    : open_(std::move(open)), name_(std::move(name)), ref_(std::move(ref)), started_(now_seconds()) {
  // A name that is safe as a folder name everywhere.
  std::string safe;
  for (unsigned char c : name_) safe += (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c >= 0x80) ? (char)c : '-';
  while (!safe.empty() && (safe.back() == '.' || safe.back() == '-')) safe.pop_back();
  name_ = safe.empty() ? "project" : safe;
}

void DavView::release() {
  std::lock_guard<std::mutex> g(mu_);
  snap_.reset();
}

DavView::Snapshot& DavView::snapshot() {
  auto now = std::chrono::steady_clock::now();
  if (snap_ && now - snap_at_ < std::chrono::milliseconds(1500)) return *snap_;
  auto repo = open_();
  if (!repo) throw std::runtime_error("the store cannot be opened");
  std::string hash = ref_.empty() || ref_ == "work" ? repo->work_ns_hash() : resolve_ns(*repo, ref_);
  if (snap_ && snap_->ns_hash == hash) {  // nothing changed: keep the tree, read through the new handle
    snap_->repo = std::move(repo);
    snap_at_ = now;
    return *snap_;
  }
  auto s = std::make_unique<Snapshot>();
  s->repo = std::move(repo);
  s->ns_hash = hash;
  s->ns = ref_.empty() || ref_ == "work" ? s->repo->work_ns() : load_namespace(s->repo->store(), hash);
  s->taken = now_seconds();
  if (auto head = s->repo->head_commit()) {
    Commit c = load_commit(s->repo->store(), *head);
    s->head_time = c.time;
    s->head = load_namespace(s->repo->store(), c.ns);
  }
  for (auto& [path, entry] : s->ns.files) {
    Node* at = &s->root;
    size_t start = 0;
    bool ok = !path.empty();
    while (ok) {
      size_t slash = path.find('/', start);
      std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
      if (part.empty() || part == "." || part == "..") {
        ok = false;
        break;
      }
      auto& child = at->children[part];
      if (!child) child = std::make_unique<Node>();
      at = child.get();
      if (slash == std::string::npos) break;
      start = slash + 1;
    }
    if (!ok || at == &s->root) continue;
    at->folder = false;
    at->entry_hash = entry.hash;
    at->kind = entry.kind;
  }
  snap_ = std::move(s);
  snap_at_ = now;
  return *snap_;
}

const DavView::Node* DavView::find(Snapshot& s, const std::vector<std::string>& parts) {
  const Node* at = &s.root;
  for (auto& p : parts) {
    if (!at->folder) return nullptr;
    auto it = at->children.find(p);
    if (it == at->children.end()) return nullptr;
    at = it->second.get();
  }
  return at;
}

std::uintmax_t DavView::size_of(Snapshot& s, const Node& n) {
  auto it = sizes_.find(n.entry_hash);
  if (it != sizes_.end()) return it->second;
  std::uintmax_t size = render_entry(s.repo->store(), FileEntry{n.kind, n.entry_hash}).size();
  if (sizes_.size() > 200000) sizes_.clear();
  sizes_[n.entry_hash] = size;
  return size;
}

// A file as it is in the last commit carries that commit's time; one changed
// since, or a folder, the time this view was last taken.
long long DavView::modified(Snapshot& s, const std::string& path, const Node& n) {
  if (n.folder) return s.head_time ? s.head_time : started_;
  auto it = s.head.files.find(path);
  if (it != s.head.files.end() && it->second.hash == n.entry_hash && s.head_time) return s.head_time;
  return s.taken;
}

std::string DavView::props(Snapshot& s, const std::string& href, const std::string& display, const std::string& path, const Node& n) {
  long long when = modified(s, path, n);
  std::string o = "<D:response><D:href>" + xml_esc(href) + "</D:href><D:propstat><D:prop><D:displayname>" + xml_esc(display) +
                  "</D:displayname><D:getlastmodified>" + http_date(when) + "</D:getlastmodified><D:creationdate>" + iso_date(when) +
                  "</D:creationdate>";
  if (n.folder) {
    o += "<D:resourcetype><D:collection/></D:resourcetype><Z:Win32FileAttributes>00000011</Z:Win32FileAttributes>";
  } else {
    o += "<D:resourcetype/><D:getcontentlength>" + std::to_string(size_of(s, n)) + "</D:getcontentlength><D:getcontenttype>" +
         content_type(display) + "</D:getcontenttype><D:getetag>\"" + n.entry_hash + "\"</D:getetag>"
         "<Z:Win32FileAttributes>00000021</Z:Win32FileAttributes>";
  }
  return o + "<D:supportedlock/></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
}

DavResponse DavView::handle(const std::string& method, const std::string& raw_path,
                            const std::map<std::string, std::string>& headers_in) {
  std::map<std::string, std::string> headers;
  for (auto& [k, v] : headers_in) headers[lower(k)] = v;
  // Only requests made to this machine's own address: a page elsewhere cannot reach in by a name that resolves here.
  if (auto h = headers.find("host"); h != headers.end()) {
    std::string host = lower(h->second);
    size_t colon = host.rfind(':'), bracket = host.rfind(']');
    if (colon != std::string::npos && (bracket == std::string::npos || colon > bracket)) host = host.substr(0, colon);
    if (host != "127.0.0.1" && host != "localhost" && host != "[::1]") return plain(403, "this folder is served to this machine only\n");
  }
  std::string path = raw_path.substr(0, raw_path.find('?'));
  path = percent_decode(path.substr(0, path.find('#')));
  if (path.empty() || path[0] != '/' || path.find('\\') != std::string::npos || path.find('\0') != std::string::npos)
    return plain(400, "bad path\n");
  bool trailing = path.size() > 1 && path.back() == '/';
  std::vector<std::string> parts;
  {
    size_t i = 1;
    while (i < path.size()) {
      size_t slash = path.find('/', i);
      std::string part = path.substr(i, slash == std::string::npos ? std::string::npos : slash - i);
      if (part == "." || part == "..") return plain(400, "bad path\n");
      if (!part.empty()) parts.push_back(part);
      if (slash == std::string::npos) break;
      i = slash + 1;
    }
  }
  if (method == "OPTIONS") {
    DavResponse r;
    r.headers = {{"Allow", kAllow}, {"DAV", "1"}, {"MS-Author-Via", "DAV"}, {"Accept-Ranges", "bytes"}};
    return r;
  }
  if (method != "GET" && method != "HEAD" && method != "PROPFIND") {
    DavResponse r = plain(method == "PUT" || method == "DELETE" || method == "MKCOL" || method == "MOVE" || method == "COPY" ||
                                  method == "PROPPATCH" || method == "LOCK" || method == "UNLOCK" || method == "POST"
                              ? 403
                              : 405,
                          "This folder is a read-only view of a hashstash store. Change the code through hashstash (the hs "
                          "commands, the MCP tools or the editor extension), where locks apply.\n");
    r.headers.push_back({"Allow", kAllow});
    return r;
  }

  std::lock_guard<std::mutex> g(mu_);
  Snapshot& s = snapshot();
  // "/" holds one folder, the project; everything else is under it.
  bool at_root = parts.empty();
  const Node* node = nullptr;
  std::string store_path;
  if (!at_root) {
    if (parts[0] != name_) return plain(404, "not found\n");
    std::vector<std::string> inner(parts.begin() + 1, parts.end());
    node = find(s, inner);
    if (!node) return plain(404, "not found\n");
    for (auto& p : inner) store_path += (store_path.empty() ? "" : "/") + p;
  }
  std::string self_href = "/";
  for (auto& p : parts) self_href += percent_encode_path(p) + "/";

  if (method == "PROPFIND") {
    std::string depth = headers.count("depth") ? headers["depth"] : "1";
    std::string xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<D:multistatus xmlns:D=\"DAV:\" xmlns:Z=\"urn:schemas-microsoft-com:\">";
    Node top;  // the folder above the project
    if (at_root) {
      xml += props(s, "/", "", "", top);
      if (depth != "0") xml += props(s, "/" + percent_encode_path(name_) + "/", name_, "", s.root);
    } else if (node->folder) {
      xml += props(s, self_href, parts.back(), store_path, *node);
      if (depth != "0")
        for (auto& [child_name, child] : node->children)
          xml += props(s, self_href + percent_encode_path(child_name) + (child->folder ? "/" : ""), child_name,
                       store_path.empty() ? child_name : store_path + "/" + child_name, *child);
    } else {
      self_href.pop_back();
      xml += props(s, self_href, parts.back(), store_path, *node);
    }
    DavResponse r;
    r.status = 207;
    r.headers = {{"Content-Type", "text/xml; charset=utf-8"}, {"DAV", "1"}};
    r.body = xml + "</D:multistatus>\n";
    return r;
  }

  // GET and HEAD.
  if (at_root || node->folder) {
    if (!trailing && !at_root) {
      DavResponse r = plain(301, "");
      r.headers.push_back({"Location", self_href});
      return r;
    }
    // A plain listing, for someone who opens the address in a browser.
    std::string html = "<!doctype html><meta charset=\"utf-8\"><title>" + xml_esc(at_root ? name_ : parts.back()) +
                       "</title><body style=\"font:15px system-ui;margin:28px\"><h1>" + xml_esc(self_href) + "</h1><ul>";
    if (!at_root) html += "<li><a href=\"../\">..</a></li>";
    if (at_root) html += "<li><a href=\"" + percent_encode_path(name_) + "/\">" + xml_esc(name_) + "/</a></li>";
    else
      for (auto& [child_name, child] : node->children)
        html += "<li><a href=\"" + percent_encode_path(child_name) + (child->folder ? "/" : "") + "\">" + xml_esc(child_name) +
                (child->folder ? "/" : "") + "</a></li>";
    html += "</ul><p style=\"color:#666\">A read-only view of a hashstash store. Open this address as a network folder (WebDAV) "
            "to browse it in the file manager.</p>";
    DavResponse r;
    r.headers = {{"Content-Type", "text/html; charset=utf-8"}};
    if (method == "GET") r.body = html;
    else r.headers.push_back({"Content-Length", std::to_string(html.size())});
    return r;
  }
  if (trailing) return plain(404, "not found\n");
  std::string bytes = render_entry(s.repo->store(), FileEntry{node->kind, node->entry_hash});
  sizes_[node->entry_hash] = bytes.size();
  DavResponse r;
  r.headers = {{"Content-Type", content_type(parts.back())},
               {"Last-Modified", http_date(modified(s, store_path, *node))},
               {"ETag", "\"" + node->entry_hash + "\""},
               {"Accept-Ranges", "bytes"},
               {"X-Content-Type-Options", "nosniff"}};
  std::uintmax_t first = 0, last = bytes.empty() ? 0 : bytes.size() - 1;
  bool ranged = false;
  if (auto it = headers.find("range"); it != headers.end() && starts_with(it->second, "bytes=") &&
                                       it->second.find(',') == std::string::npos && !bytes.empty()) {
    std::string spec = it->second.substr(6);
    size_t dash = spec.find('-');
    try {
      if (dash == 0) {  // the last n bytes
        std::uintmax_t n = std::stoull(spec.substr(1));
        first = n >= bytes.size() ? 0 : bytes.size() - n;
        ranged = n > 0;
      } else if (dash != std::string::npos) {
        first = std::stoull(spec.substr(0, dash));
        if (dash + 1 < spec.size()) last = std::min<std::uintmax_t>(last, std::stoull(spec.substr(dash + 1)));
        ranged = true;
      }
    } catch (...) {
      ranged = false;
    }
    if (ranged && (first > last || first >= bytes.size())) {
      DavResponse bad = plain(416, "");
      bad.headers.push_back({"Content-Range", "bytes */" + std::to_string(bytes.size())});
      return bad;
    }
  }
  if (ranged) {
    r.status = 206;
    r.headers.push_back({"Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(bytes.size())});
    bytes = bytes.substr((size_t)first, (size_t)(last - first + 1));
  }
  if (method == "GET") r.body = std::move(bytes);
  else r.headers.push_back({"Content-Length", std::to_string(bytes.size())});
  return r;
}

// ---- the server --------------------------------------------------------------

namespace {

#ifdef _WIN32
using Sock = SOCKET;
const Sock kBad = INVALID_SOCKET;
void close_sock(Sock s) { closesocket(s); }
void sockets_ready() {
  static const bool ok = [] {
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
  }();
  (void)ok;
}
#else
using Sock = int;
const Sock kBad = -1;
void close_sock(Sock s) { ::close(s); }
void sockets_ready() {
#ifndef MSG_NOSIGNAL
  // No per-call flag here (macOS): a closed connection must not end the program.
  static const bool once = [] {
    std::signal(SIGPIPE, SIG_IGN);
    return true;
  }();
  (void)once;
#endif
}
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

bool send_all(Sock s, const char* data, size_t n) {
  while (n) {
    auto sent = ::send(s, data, (int)std::min<size_t>(n, 1 << 20), MSG_NOSIGNAL);
    if (sent <= 0) return false;
    data += sent;
    n -= (size_t)sent;
  }
  return true;
}

// Waits until the socket can be read. False: nothing came in time.
bool readable(Sock s, int seconds) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  timeval tv{seconds, 0};
  return ::select((int)s + 1, &set, nullptr, nullptr, &tv) > 0;
}

}  // namespace

DavServer::DavServer(DavView& view) : view_(view) { sockets_ready(); }

DavServer::~DavServer() {
  stop();
  for (int i = 0; i < 100 && open_ > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

int DavServer::listen_on(int first, int tries) {
  for (int port = first; port < first + std::max(1, tries); ++port) {
    Sock s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kBad) return 0;
#ifdef _WIN32
    BOOL exclusive = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&exclusive, sizeof exclusive);
#else
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (::bind(s, (sockaddr*)&addr, sizeof addr) == 0 && ::listen(s, 64) == 0) {
      if (port == 0) {
        socklen_t len = sizeof addr;
        getsockname(s, (sockaddr*)&addr, &len);
      }
      listener_ = (std::intptr_t)s;
      port_ = ntohs(addr.sin_port);
      return port_;
    }
    close_sock(s);
  }
  return 0;
}

void DavServer::stop() {
  running_ = false;
  if (listener_ != -1) {
    close_sock((Sock)listener_);
    listener_ = -1;
  }
}

void DavServer::serve(int idle_seconds) {
  if (listener_ == -1) return;
  running_ = true;
  last_request_ = now_seconds();
  bool released = false;
  while (running_) {
    Sock l = (Sock)listener_;
    if (!readable(l, 1)) {
      long long quiet = now_seconds() - last_request_;
      if (idle_seconds > 0 && quiet > idle_seconds && open_ == 0) break;
      if (quiet > 60 && !released) {  // nobody is looking: hold nothing of the store
        view_.release();
        released = true;
      }
      continue;
    }
    sockaddr_in peer{};
    socklen_t len = sizeof peer;
    Sock c = ::accept(l, (sockaddr*)&peer, &len);
    if (c == kBad) continue;
    released = false;
    if (open_ >= 64) {  // more than any file manager opens
      close_sock(c);
      continue;
    }
    int one = 1;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
    ++open_;
    std::thread([this, c] {
      try {
        connection((std::intptr_t)c);
      } catch (...) {
      }
      close_sock(c);
      --open_;
    }).detach();
  }
  stop();
}

void DavServer::connection(std::intptr_t fd) {
  Sock c = (Sock)fd;
  std::string buffer;
  while (running_) {
    // The request's head.
    size_t end;
    while ((end = buffer.find("\r\n\r\n")) == std::string::npos) {
      if (buffer.size() > 64 * 1024 || !readable(c, 30)) return;
      char chunk[8192];
      auto n = ::recv(c, chunk, sizeof chunk, 0);
      if (n <= 0) return;
      buffer.append(chunk, (size_t)n);
    }
    std::string head = buffer.substr(0, end);
    buffer.erase(0, end + 4);
    size_t eol = head.find("\r\n");
    std::string line = head.substr(0, eol);
    size_t sp1 = line.find(' '), sp2 = line.rfind(' ');
    if (sp1 == std::string::npos || sp2 == sp1) return;
    std::string method = line.substr(0, sp1), target = line.substr(sp1 + 1, sp2 - sp1 - 1), version = line.substr(sp2 + 1);
    std::map<std::string, std::string> headers;
    while (eol != std::string::npos) {
      size_t next = head.find("\r\n", eol + 2);
      std::string h = head.substr(eol + 2, next == std::string::npos ? std::string::npos : next - eol - 2);
      size_t colon = h.find(':');
      if (colon != std::string::npos) headers[lower(trim(h.substr(0, colon)))] = trim(h.substr(colon + 1));
      eol = next;
    }
    // A full address ("PROPFIND http://127.0.0.1:7440/x") is asked for by some clients.
    if (starts_with(target, "http://")) {
      size_t slash = target.find('/', 7);
      target = slash == std::string::npos ? "/" : target.substr(slash);
    }
    bool keep = version == "HTTP/1.1" && lower(headers["connection"]) != "close";
    DavResponse r;
    // What the request carries is read and dropped: nothing here takes content.
    size_t length = 0;
    bool bad = false;
    if (headers.count("transfer-encoding")) {
      r = plain(411, "send a Content-Length\n");
      bad = true;
    } else if (headers.count("content-length")) {
      try {
        length = (size_t)std::stoull(headers["content-length"]);
      } catch (...) {
        bad = true;
      }
      if (length > 4 * 1024 * 1024) {
        r = plain(413, "this folder is read-only\n");
        bad = true;
      }
    }
    if (bad) {
      keep = false;
      if (r.status == 200) r = plain(400, "bad request\n");
    } else {
      while (buffer.size() < length) {
        if (!readable(c, 30)) return;
        char chunk[8192];
        auto n = ::recv(c, chunk, sizeof chunk, 0);
        if (n <= 0) return;
        buffer.append(chunk, (size_t)n);
      }
      buffer.erase(0, length);
      last_request_ = now_seconds();
      if (!stop_path_.empty() && target == stop_path_) {
        r = plain(200, "stopping\n");
        keep = false;
        running_ = false;
      } else {
        try {
          r = view_.handle(method, target, headers);
        } catch (std::exception& e) {
          r = plain(500, std::string(e.what()) + "\n");
        }
      }
    }
    std::string out = "HTTP/1.1 " + std::to_string(r.status) + " " + reason_of(r.status) + "\r\n";
    bool has_length = false;
    for (auto& [k, v] : r.headers) {
      out += k + ": " + v + "\r\n";
      has_length = has_length || lower(k) == "content-length";
    }
    if (!has_length) out += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    out += "Date: " + http_date(now_seconds()) + "\r\nServer: hashstash\r\nConnection: " + std::string(keep ? "keep-alive" : "close") + "\r\n\r\n";
    if (!send_all(c, out.data(), out.size())) return;
    if (method != "HEAD" && !r.body.empty() && !send_all(c, r.body.data(), r.body.size())) return;
    if (!keep) return;
  }
}

}  // namespace hs
