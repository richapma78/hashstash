#include "hub/mdns.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <csignal>
#include <pthread.h>
#include <sys/select.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>
#include "hub/lan.h"

namespace hs {
namespace {
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Name = std::vector<std::string>;

constexpr uint16_t kTypeA = 1, kTypePtr = 12, kTypeTxt = 16, kTypeSrv = 33, kTypeAny = 255;
constexpr uint16_t kClassIn = 1, kClassAny = 255, kTopBit = 0x8000;  // cache-flush / unicast-response
// Two minutes for every record, not RFC 6762's 75 for services: a hub stopped
// without a goodbye (killed, crashed, unplugged) leaves browsers within two minutes.
constexpr uint32_t kHostTtl = 120, kServiceTtl = 120, kLegacyTtl = 10;
constexpr uint32_t kGroup = 0xE00000FB;  // 224.0.0.251
constexpr size_t kMaxPacket = 9000;

const Name kServices{"_services", "_dns-sd", "_udp", "local"};
const Name kHashstashType{"_hashstash", "_tcp", "local"};
const Name kHttpType{"_http", "_tcp", "local"};

// ---- names and packets ------------------------------------------------------
bool same_label(const std::string& a, const std::string& b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
    return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
  });
}
bool same_name(const Name& a, const Name& b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), same_label);
}
Name join(const std::string& first, const Name& rest) {
  Name out{first}; out.insert(out.end(), rest.begin(), rest.end()); return out;
}
void put16(std::string& out, uint16_t v) { out += static_cast<char>(v >> 8); out += static_cast<char>(v & 0xFF); }
void put32(std::string& out, uint32_t v) { put16(out, static_cast<uint16_t>(v >> 16)); put16(out, static_cast<uint16_t>(v)); }
std::string encode(const Name& name) {
  std::string out;
  for (const auto& label : name) {
    if (label.empty() || label.size() > 63) throw std::runtime_error("invalid DNS label");
    out += static_cast<char>(label.size()); out += label;
  }
  return out + '\0';
}

// Reads untrusted packets: every read is bounds-checked, and a compression pointer
// may only point backwards, so a name always ends.
struct Reader {
  const std::string& p;
  size_t pos = 0;
  bool ok = true;
  uint16_t u16() {
    if (pos + 2 > p.size()) { ok = false; return 0; }
    uint16_t v = static_cast<uint16_t>(static_cast<uint8_t>(p[pos]) << 8 | static_cast<uint8_t>(p[pos + 1]));
    pos += 2; return v;
  }
  uint32_t u32() { uint32_t high = u16(); return high << 16 | u16(); }
  Name name() { return name_at(pos); }
  Name name_at(size_t& at_pos) {
    Name labels; size_t at = at_pos, length = 0; bool jumped = false;
    for (int jumps = 0;;) {
      if (at >= p.size()) { ok = false; return {}; }
      uint8_t size = static_cast<uint8_t>(p[at]);
      if ((size & 0xC0) == 0xC0) {
        if (at + 1 >= p.size() || ++jumps > 32) { ok = false; return {}; }
        size_t target = static_cast<size_t>(size & 0x3F) << 8 | static_cast<uint8_t>(p[at + 1]);
        if (target >= at) { ok = false; return {}; }
        if (!jumped) at_pos = at + 2;
        jumped = true; at = target; continue;
      }
      if (size & 0xC0) { ok = false; return {}; }
      if (!size) { if (!jumped) at_pos = at + 1; return labels; }
      length += size + 1;
      if (at + 1 + size > p.size() || length > 255) { ok = false; return {}; }
      labels.emplace_back(p, at + 1, size); at += 1 + size;
    }
  }
};

// ---- the hub's records ------------------------------------------------------
struct Record {
  Name name;
  uint16_t type;
  bool unique;   // only this hub answers it: sent with the cache-flush bit
  uint32_t ttl;
  Name target;   // PTR and SRV: the name the record points at
  std::string rdata;
};

std::string first_label(const std::string& hostname) { return hostname.substr(0, hostname.find('.')); }

std::vector<std::string> txt_items(const MdnsHub& hub) {
  std::vector<std::string> items{"txtvers=1", "path=/ui", "api=/api/version", "version=" + hub.version,
                                 std::string("auth=") + (hub.token_required ? "token" : "none")};
  if (hub.discovery_port) items.push_back("discovery=" + std::to_string(hub.discovery_port));
  if (hub.hostname.size() <= 250) items.push_back("name=" + hub.hostname);
  if (valid_hub_instance(hub.id)) items.push_back("id=" + hub.id);
  items.erase(std::remove_if(items.begin(), items.end(), [](const std::string& i) { return i.size() > 255; }), items.end());
  return items;
}

std::vector<Record> hub_records(const MdnsHub& hub, uint32_t address) {
  std::string txt;
  for (const auto& item : txt_items(hub)) { txt += static_cast<char>(item.size()); txt += item; }
  Name host{first_label(hub.hostname), "local"};
  std::string instance = mdns_instance_name(hub);
  std::vector<Record> records;
  for (const Name& type : {kHashstashType, kHttpType}) {
    Name service = join(instance, type);
    std::string srv; put16(srv, 0); put16(srv, 0); put16(srv, static_cast<uint16_t>(hub.http_port)); srv += encode(host);
    records.push_back({kServices, kTypePtr, false, kServiceTtl, type, encode(type)});
    records.push_back({type, kTypePtr, false, kServiceTtl, service, encode(service)});
    records.push_back({service, kTypeSrv, true, kHostTtl, host, srv});
    records.push_back({service, kTypeTxt, true, kServiceTtl, {}, txt});
  }
  // The host name is the machine's, which its own responder may announce as well:
  // shared, so no cache-flush bit that could push out the machine's other addresses.
  std::string a; put32(a, address);
  records.push_back({host, kTypeA, false, kHostTtl, {}, a});
  return records;
}

void write_record(std::string& out, const Record& r, bool legacy, bool goodbye) {
  uint32_t ttl = goodbye ? 0 : legacy ? std::min(r.ttl, kLegacyTtl) : r.ttl;
  out += encode(r.name); put16(out, r.type);
  put16(out, static_cast<uint16_t>(kClassIn | (r.unique && !legacy ? kTopBit : 0)));
  put32(out, ttl); put16(out, static_cast<uint16_t>(r.rdata.size())); out += r.rdata;
}

std::string message(uint16_t id, const std::string& questions, uint16_t question_count,
                    const std::vector<Record>& records, const std::vector<size_t>& answers,
                    const std::vector<size_t>& extra, bool legacy, bool goodbye) {
  std::string out;
  put16(out, id); put16(out, 0x8400);  // a response, authoritative
  put16(out, question_count); put16(out, static_cast<uint16_t>(answers.size()));
  put16(out, 0); put16(out, static_cast<uint16_t>(extra.size()));
  out += questions;
  for (auto n : answers) write_record(out, records[n], legacy, goodbye);
  for (auto n : extra) write_record(out, records[n], legacy, goodbye);
  return out;
}

// RFC 6763 section 12: with a PTR to a service, its SRV, TXT and address; with an SRV, the address.
std::vector<size_t> additional(const std::vector<Record>& records, const std::vector<size_t>& answers) {
  std::vector<size_t> extra;
  auto add = [&](size_t n) {
    if (std::find(answers.begin(), answers.end(), n) == answers.end() &&
        std::find(extra.begin(), extra.end(), n) == extra.end()) extra.push_back(n);
  };
  auto add_host = [&](const Name& host) {
    for (size_t n = 0; n < records.size(); ++n)
      if (records[n].type == kTypeA && same_name(records[n].name, host)) add(n);
  };
  for (auto a : answers) {
    const auto& r = records[a];
    if (r.type == kTypePtr)
      for (size_t n = 0; n < records.size(); ++n)
        if ((records[n].type == kTypeSrv || records[n].type == kTypeTxt) && same_name(records[n].name, r.target)) {
          add(n);
          if (records[n].type == kTypeSrv) add_host(records[n].target);
        }
    if (r.type == kTypeSrv) add_host(r.target);
  }
  return extra;
}

// ---- sockets ----------------------------------------------------------------
#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kNoSocket = INVALID_SOCKET;
void close_socket(Socket s) { closesocket(s); }
void start_sockets() {
  static const bool ready = [] { WSADATA data; return WSAStartup(MAKEWORD(2, 2), &data) == 0; }();
  if (!ready) throw std::runtime_error("could not initialize sockets");
}
using AddressSize = int;
#else
using Socket = int;
constexpr Socket kNoSocket = -1;
void close_socket(Socket s) { close(s); }
void start_sockets() {}
using AddressSize = socklen_t;
#endif

struct UdpSocket {
  Socket value = kNoSocket;
  UdpSocket() {
    start_sockets(); value = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (value == kNoSocket) throw std::runtime_error("could not create an mDNS socket");
  }
  ~UdpSocket() { if (value != kNoSocket) close_socket(value); }
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;
  template <class T> bool option(int level, int name, const T& v) {
    return setsockopt(value, level, name, reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
  }
  void multicast_from(uint32_t interface_address) {
    in_addr a{}; a.s_addr = htonl(interface_address); option(IPPROTO_IP, IP_MULTICAST_IF, a);
  }
  void send(const std::string& data, uint32_t address, int port) {
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_addr.s_addr = htonl(address);
    to.sin_port = htons(static_cast<uint16_t>(port));
    sendto(value, data.data(), static_cast<int>(data.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
  }
  bool readable(int ms) {
    fd_set fds; FD_ZERO(&fds); FD_SET(value, &fds);
    timeval timeout{ms / 1000, (ms % 1000) * 1000};
    return select(static_cast<int>(value + 1), &fds, nullptr, nullptr, &timeout) > 0;
  }
  // One datagram, or false. Oversized datagrams are dropped.
  bool receive(std::string& data, uint32_t& from, int& from_port) {
    data.resize(kMaxPacket + 1); sockaddr_in sender{}; AddressSize size = sizeof(sender);
    int count = recvfrom(value, data.data(), static_cast<int>(data.size()), 0, reinterpret_cast<sockaddr*>(&sender), &size);
    if (count <= 0 || count > static_cast<int>(kMaxPacket)) return false;
    data.resize(static_cast<size_t>(count));
    from = ntohl(sender.sin_addr.s_addr); from_port = ntohs(sender.sin_port);
    return true;
  }
};

std::string ip_text(uint32_t address) {
  in_addr a{}; a.s_addr = htonl(address); char out[INET_ADDRSTRLEN]{};
  inet_ntop(AF_INET, &a, out, sizeof(out)); return out;
}
bool loopback(uint32_t address) { return (address >> 24) == 127; }

// The interfaces mDNS runs on: up, IPv4, not loopback, a real subnet; with a
// specific --host, only the interfaces that address belongs to.
std::vector<LanInterface> mdns_interfaces(const std::set<uint32_t>& allowed) {
  std::vector<LanInterface> out;
  for (const auto& i : lan_interfaces())
    if (!loopback(i.address) && i.mask && i.mask != UINT32_MAX && (allowed.empty() || allowed.count(i.address)))
      out.push_back(i);
  return out;
}
// The responder's thread never takes Ctrl+C or SIGTERM: they belong to the thread
// that says goodbye (mdns_goodbye_on_exit_signal), or end the process as before.
template <class F> std::thread thread_without_stop_signals(F body) {
#ifdef _WIN32
  return std::thread(std::move(body));
#else
  sigset_t stop, before; sigemptyset(&stop); sigaddset(&stop, SIGINT); sigaddset(&stop, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &stop, &before);
  std::thread started(std::move(body));
  pthread_sigmask(SIG_SETMASK, &before, nullptr);
  return started;
#endif
}
std::set<uint32_t> bind_addresses(const std::string& bind_host) {
  std::set<uint32_t> allowed;
  if (bind_host.empty() || bind_host == "0.0.0.0") return allowed;
  addrinfo hints{}; hints.ai_family = AF_INET; addrinfo* found = nullptr;
  if (getaddrinfo(bind_host.c_str(), nullptr, &hints, &found) != 0) throw std::runtime_error("cannot resolve the mDNS bind address");
  for (auto* a = found; a; a = a->ai_next)
    allowed.insert(ntohl(reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr.s_addr));
  freeaddrinfo(found);
  return allowed;
}
}  // namespace

// ---- the protocol -------------------------------------------------------------
uint32_t mdns_answering_interface(const std::vector<LanInterface>& interfaces, uint32_t sender) {
  if (!lan_peer(ip_text(sender), interfaces)) return 0;  // also refuses network, broadcast and multicast senders
  for (const auto& i : interfaces)
    if (!loopback(i.address) && i.mask && i.mask != UINT32_MAX && (sender & i.mask) == (i.address & i.mask))
      return i.address;
  return 0;
}

std::string mdns_host_name(const std::string& hostname) { return first_label(hostname) + ".local"; }

std::string mdns_instance_name(const MdnsHub& hub) {
  const std::string prefix = "Hashstash hub on ";
  std::string suffix = hub.http_port == 7420 ? "" : " (port " + std::to_string(hub.http_port) + ")";
  std::string label = first_label(hub.hostname);
  return prefix + label.substr(0, 63 - prefix.size() - suffix.size()) + suffix;
}

std::string mdns_reply(const MdnsHub& hub, const std::string& packet, int from_port, uint32_t address, bool& unicast) {
  unicast = false;
  if (packet.size() < 12 || packet.size() > kMaxPacket) return {};
  Reader r{packet};
  uint16_t id = r.u16(), flags = r.u16(), question_count = r.u16();
  r.u16(); r.u16(); r.u16();
  if ((flags & 0x8000) || (flags & 0x7800)) return {};  // a response, or not a standard query
  bool legacy = from_port != kMdnsPort, all_unicast = question_count > 0;
  auto records = hub_records(hub, address);
  std::vector<size_t> answers;
  std::string questions; uint16_t echoed = 0;
  for (int q = 0; q < question_count && q < 64; ++q) {
    Name name = r.name(); uint16_t type = r.u16(), cls = r.u16();
    if (!r.ok) return {};
    if (!(cls & kTopBit)) all_unicast = false;
    cls &= ~kTopBit;
    if (cls != kClassIn && cls != kClassAny) continue;
    bool matched = false;
    for (size_t n = 0; n < records.size(); ++n)
      if ((type == kTypeAny || type == records[n].type) && same_name(records[n].name, name)) {
        matched = true;
        if (std::find(answers.begin(), answers.end(), n) == answers.end()) answers.push_back(n);
      }
    if (matched && legacy) { questions += encode(name); put16(questions, type); put16(questions, kClassIn); ++echoed; }
  }
  if (answers.empty()) return {};
  unicast = legacy || all_unicast;
  return message(legacy ? id : 0, questions, echoed, records, answers, additional(records, answers), legacy, false);
}

std::string mdns_announcement(const MdnsHub& hub, uint32_t address, bool goodbye) {
  auto records = hub_records(hub, address);
  std::vector<size_t> all;
  for (size_t n = 0; n < records.size(); ++n)
    if (!(goodbye && records[n].type == kTypeA)) all.push_back(n);  // the host name is not ours to withdraw
  return message(0, "", 0, records, all, {}, false, goodbye);
}

std::string mdns_browse_query(uint16_t id) {
  std::string out;
  put16(out, id); put16(out, 0); put16(out, 1); put16(out, 0); put16(out, 0); put16(out, 0);
  out += encode(kHashstashType); put16(out, kTypePtr); put16(out, kClassIn);
  return out;
}

json mdns_parse_hubs(const std::string& packet) {
  json hubs = json::array();
  if (packet.size() < 12 || packet.size() > kMaxPacket) return hubs;
  Reader r{packet};
  r.u16(); uint16_t flags = r.u16(), qd = r.u16(), an = r.u16(), ns = r.u16(), ar = r.u16();
  if (!(flags & 0x8000)) return hubs;
  for (int q = 0; q < qd && r.ok; ++q) { r.name(); r.u16(); r.u16(); }
  struct Service { int port = 0; Name target; std::map<std::string, std::string> txt; bool listed = false; };
  std::vector<std::pair<Name, Service>> services;
  auto service = [&](const Name& name) -> Service& {
    for (auto& s : services) if (same_name(s.first, name)) return s.second;
    services.emplace_back(name, Service{}); return services.back().second;
  };
  for (int n = 0; n < an + ns + ar && n < 256 && r.ok; ++n) {
    Name name = r.name(); uint16_t type = r.u16(); r.u16(); uint32_t ttl = r.u32(); uint16_t size = r.u16();
    if (!r.ok || r.pos + size > packet.size()) return json::array();
    size_t end = r.pos + size, at = r.pos;
    bool hashstash = name.size() == 4 && same_name(Name(name.begin() + 1, name.end()), kHashstashType);
    if (type == kTypePtr && same_name(name, kHashstashType) && ttl) {
      Name target = r.name_at(at);
      if (r.ok && target.size() == 4 && same_name(Name(target.begin() + 1, target.end()), kHashstashType))
        service(target).listed = true;
    } else if (type == kTypeSrv && hashstash && size >= 7) {
      Reader rd{packet, at}; rd.u16(); rd.u16(); int port = rd.u16(); Name target = rd.name();
      if (rd.ok) { auto& s = service(name); s.port = port; s.target = target; }
    } else if (type == kTypeTxt && hashstash) {
      auto& s = service(name);
      while (at < end) {
        size_t length = static_cast<uint8_t>(packet[at++]);
        if (at + length > end) break;
        std::string item = packet.substr(at, length); at += length;
        auto eq = item.find('=');
        if (eq != std::string::npos && eq) {
          std::string key = item.substr(0, eq);
          std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
          s.txt.emplace(key, item.substr(eq + 1));
        }
      }
    }
    r.pos = end;
  }
  if (!r.ok) return hubs;
  for (const auto& [name, s] : services) {
    if (!s.listed || s.port < 1 || s.port > 65535) continue;
    std::string hostname = s.txt.count("name") ? s.txt.at("name") : (s.target.empty() ? "" : s.target[0]);
    if (!valid_lan_hostname(hostname)) continue;
    int discovery = 0;
    if (s.txt.count("discovery")) try { discovery = std::stoi(s.txt.at("discovery")); } catch (...) {}
    hubs.push_back({{"instance", name[0]}, {"hostname", hostname}, {"port", s.port},
                    {"discovery_port", discovery >= 1 && discovery <= 65535 ? discovery : 0},
                    {"token_required", s.txt.count("auth") && s.txt.at("auth") == "token"},
                    {"version", s.txt.count("version") ? s.txt.at("version") : ""},
                    {"id", s.txt.count("id") && valid_hub_instance(s.txt.at("id")) ? s.txt.at("id") : ""}});
  }
  return hubs;
}

// ---- the responder ------------------------------------------------------------
struct MdnsAdvertisement::Impl {
  MdnsHub hub;
  std::set<uint32_t> allowed;
  UdpSocket socket;
  std::set<uint32_t> joined;
  std::atomic<bool> running{true}, stopped{false};
  std::thread thread;

  Impl(const MdnsHub& h, const std::string& bind_host) : hub(h), allowed(bind_addresses(bind_host)) {
    if (!valid_lan_hostname(hub.hostname)) throw std::runtime_error("invalid advertised hostname (--name)");
    // Shared with the machine's own responder: every mDNS socket on 5353 gets the group's datagrams.
    int on = 1;
    socket.option(SOL_SOCKET, SO_REUSEADDR, on);
#ifdef SO_REUSEPORT
    socket.option(SOL_SOCKET, SO_REUSEPORT, on);
#endif
    sockaddr_in any{}; any.sin_family = AF_INET; any.sin_addr.s_addr = htonl(INADDR_ANY); any.sin_port = htons(kMdnsPort);
    if (bind(socket.value, reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0)
      throw std::runtime_error("UDP 5353 cannot be shared on this machine");
    unsigned char ttl = 255, loop = 1;  // RFC 6762 section 11; looped back so this machine's browsers see it too
    if (!socket.option(IPPROTO_IP, IP_MULTICAST_TTL, ttl)) socket.option(IPPROTO_IP, IP_MULTICAST_TTL, int{255});
    if (!socket.option(IPPROTO_IP, IP_MULTICAST_LOOP, loop)) socket.option(IPPROTO_IP, IP_MULTICAST_LOOP, int{1});
    if (join_new().empty() && joined.empty()) throw std::runtime_error("no IPv4 interface could join the mDNS group");
    thread = thread_without_stop_signals([this] { run(); });
  }
  ~Impl() { stop(); }
  void stop() {
    if (stopped.exchange(true)) return;
    running = false;
    if (thread.joinable()) thread.join();
    for (const auto& i : mdns_interfaces(allowed))
      if (joined.count(i.address)) { socket.multicast_from(i.address); socket.send(mdns_announcement(hub, i.address, true), kGroup, kMdnsPort); }
  }
  // Joins the group on interfaces not joined yet (addresses come and go); returns them.
  std::vector<uint32_t> join_new() {
    std::vector<uint32_t> added;
    for (const auto& i : mdns_interfaces(allowed)) {
      if (joined.count(i.address)) continue;
      ip_mreq group{}; group.imr_multiaddr.s_addr = htonl(kGroup); group.imr_interface.s_addr = htonl(i.address);
      if (!socket.option(IPPROTO_IP, IP_ADD_MEMBERSHIP, group)) continue;
      joined.insert(i.address); added.push_back(i.address);
    }
    return added;
  }
  void multicast(uint32_t interface_address, const std::string& data) {
    socket.multicast_from(interface_address); socket.send(data, kGroup, kMdnsPort);
  }
  void run() {
    // Announced twice, a second apart (RFC 6762 section 8.3), on each interface as it appears.
    std::map<uint32_t, int> announce;
    for (auto a : joined) announce[a] = 2;
    auto next_announce = Clock::now(), next_scan = Clock::now() + std::chrono::seconds(10);
    // Each identical multicast reply at most once a second per interface; unicast replies capped per second.
    std::map<std::pair<uint32_t, std::string>, Clock::time_point> sent;
    auto window = Clock::now(); int unicast_sent = 0;
    std::string packet;
    while (running) {
      auto now = Clock::now();
      if (now >= next_scan) {
        for (auto a : join_new()) announce[a] = 2;
        next_scan = now + std::chrono::seconds(10);
      }
      if (now >= next_announce && !announce.empty()) {
        for (auto it = announce.begin(); it != announce.end();) {
          multicast(it->first, mdns_announcement(hub, it->first, false));
          it = --it->second ? std::next(it) : announce.erase(it);
        }
        next_announce = now + std::chrono::seconds(1);
      }
      if (!socket.readable(100)) continue;
      uint32_t from = 0; int from_port = 0;
      if (!socket.receive(packet, from, from_port)) continue;
      try {
        uint32_t local = mdns_answering_interface(mdns_interfaces(allowed), from);
        if (!local || !joined.count(local)) continue;
        bool unicast = false;
        std::string reply = mdns_reply(hub, packet, from_port, local, unicast);
        if (reply.empty()) continue;
        now = Clock::now();
        if (unicast) {
          if (now - window > std::chrono::seconds(1)) { window = now; unicast_sent = 0; }
          if (++unicast_sent > 50) continue;
          socket.send(reply, from, from_port);
        } else {
          auto key = std::make_pair(local, reply);
          auto last = sent.find(key);
          if (last != sent.end() && now - last->second < std::chrono::seconds(1)) continue;
          if (sent.size() > 256) sent.clear();
          sent[key] = now;
          multicast(local, reply);
        }
      } catch (const std::exception&) { /* the network is untrusted input */ }
    }
  }
};

MdnsAdvertisement::MdnsAdvertisement(const MdnsHub& hub, const std::string& bind_host)
    : impl_(std::make_unique<Impl>(hub, bind_host)) {}
MdnsAdvertisement::~MdnsAdvertisement() = default;
void MdnsAdvertisement::stop() { impl_->stop(); }

#ifdef _WIN32
namespace {
std::mutex g_goodbye_lock;
std::shared_ptr<MdnsAdvertisement> g_goodbye;
BOOL WINAPI goodbye_on_console_event(DWORD) {
  std::shared_ptr<MdnsAdvertisement> mdns;
  { std::lock_guard<std::mutex> hold(g_goodbye_lock); mdns = g_goodbye; }
  if (mdns) mdns->stop();
  return FALSE;  // and then what Windows does anyway
}
}  // namespace
void mdns_goodbye_on_exit_signal(std::shared_ptr<MdnsAdvertisement> mdns) {
  { std::lock_guard<std::mutex> hold(g_goodbye_lock); g_goodbye = std::move(mdns); }
  SetConsoleCtrlHandler(goodbye_on_console_event, TRUE);
}
#else
void mdns_goodbye_on_exit_signal(std::shared_ptr<MdnsAdvertisement> mdns) {
  // Threads started after this inherit the block, so the signal reaches only the
  // thread below; it says goodbye, unblocks, and lets the signal end the process.
  sigset_t set; sigemptyset(&set); sigaddset(&set, SIGINT); sigaddset(&set, SIGTERM);
  if (pthread_sigmask(SIG_BLOCK, &set, nullptr) != 0) return;
  std::thread([mdns = std::move(mdns), set] {
    int signal_number = 0;
    if (sigwait(&set, &signal_number) != 0) return;
    mdns->stop();
    std::signal(signal_number, SIG_DFL);
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    raise(signal_number);
  }).detach();
}
#endif

// ---- browsing -----------------------------------------------------------------
json mdns_browse_hubs(int wait_ms) {
  if (wait_ms < 100 || wait_ms > 10000) throw std::runtime_error("discovery wait must be 100..10000 milliseconds");
  UdpSocket socket;
  sockaddr_in local{}; local.sin_family = AF_INET; local.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(socket.value, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) throw std::runtime_error("could not bind an mDNS client");
  unsigned char ttl = 255, loop = 1;
  if (!socket.option(IPPROTO_IP, IP_MULTICAST_TTL, ttl)) socket.option(IPPROTO_IP, IP_MULTICAST_TTL, int{255});
  if (!socket.option(IPPROTO_IP, IP_MULTICAST_LOOP, loop)) socket.option(IPPROTO_IP, IP_MULTICAST_LOOP, int{1});
  auto interfaces = mdns_interfaces({});
  auto ask = [&] {
    // From an ephemeral port: responders answer straight back here (RFC 6762 section 6.7).
    auto query = mdns_browse_query(0);
    for (const auto& i : interfaces) { socket.multicast_from(i.address); socket.send(query, kGroup, kMdnsPort); }
  };
  json sightings = json::array(); std::set<std::string> seen;
  auto started = Clock::now(), second_ask = started + std::chrono::milliseconds(wait_ms / 3);
  bool asked_twice = false;
  ask();
  std::string packet;
  while (Clock::now() - started < std::chrono::milliseconds(wait_ms)) {
    if (!asked_twice && Clock::now() >= second_ask) { ask(); asked_twice = true; }
    if (!socket.readable(50)) continue;
    uint32_t from = 0; int from_port = 0;
    if (!socket.receive(packet, from, from_port) || from_port != kMdnsPort) continue;
    auto address = ip_text(from);
    if (!lan_peer(address, interfaces) && !loopback(from)) continue;
    for (const auto& found : mdns_parse_hubs(packet)) {
      int port = found["port"];
      // A hub with several addresses answers from each: the same hub, known by its id.
      // One that gives no id (an earlier hub) is known by the name it announces.
      std::string id = found["id"], instance = found["instance"];
      std::string key = "id:" + id;
      if (id.empty()) {
        key = "mdns:" + instance;
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
      }
      if (!seen.insert(key + " " + address + ":" + std::to_string(port)).second) continue;
      sightings.push_back({{"key", key}, {"hostname", found["hostname"]}, {"address", address}, {"port", port},
                           {"token_required", found["token_required"]}, {"mdns_name", instance}});
    }
  }
  return sightings;
}

}  // namespace hs
