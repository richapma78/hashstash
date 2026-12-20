#include "hub/lan.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <stdexcept>
#include <thread>
#include "core/util.h"
#include "core/hash.h"
#include "hub/mdns.h"

namespace hs {
namespace {
using json = nlohmann::json;
#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket bad_socket = INVALID_SOCKET;
void close_socket(Socket s) { closesocket(s); }
void initialize_sockets() {
  static const bool ready = [] { WSADATA data; return WSAStartup(MAKEWORD(2, 2), &data) == 0; }();
  if (!ready) throw std::runtime_error("could not initialize LAN sockets");
}
#else
using Socket = int;
constexpr Socket bad_socket = -1;
void close_socket(Socket s) { close(s); }
void initialize_sockets() {}
#endif
struct UdpSocket {
  Socket value = bad_socket;
  UdpSocket() { initialize_sockets(); value = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (value == bad_socket) throw std::runtime_error("could not create discovery socket"); }
  ~UdpSocket() { if (value != bad_socket) close_socket(value); }
};
sockaddr_in endpoint(uint32_t address, int port) {
  sockaddr_in out{}; out.sin_family = AF_INET; out.sin_addr.s_addr = htonl(address);
  out.sin_port = htons(static_cast<uint16_t>(port)); return out;
}
void check_port(int port) {
  if (port < 1 || port > 65535) throw std::runtime_error("port must be between 1 and 65535");
}
bool readable(Socket s, int ms) {
  fd_set fds; FD_ZERO(&fds); FD_SET(s, &fds);
  timeval timeout{ms / 1000, (ms % 1000) * 1000};
  return select(static_cast<int>(s + 1), &fds, nullptr, nullptr, &timeout) > 0;
}
std::string ip_string(uint32_t address) {
  in_addr addr{}; addr.s_addr = htonl(address); char out[INET_ADDRSTRLEN]{};
  inet_ntop(AF_INET, &addr, out, sizeof(out)); return out;
}
bool parse_ip(const std::string& text, uint32_t& out) {
  in_addr addr{};
  if (inet_pton(AF_INET, text.c_str(), &addr) != 1) return false;
  out = ntohl(addr.s_addr); return true;
}
bool loopback(uint32_t address) { return (address >> 24) == 127; }
// The interface this machine reaches the rest of the world by, or {0, 0}. Nothing
// is sent: connecting a UDP socket only makes the system choose the route.
LanInterface default_route_interface(const std::vector<LanInterface>& interfaces) {
  try {
    UdpSocket probe;
    auto elsewhere = endpoint(0xC0000201, 9);  // 192.0.2.1, an address kept for documentation
    if (connect(probe.value, reinterpret_cast<sockaddr*>(&elsewhere), sizeof(elsewhere)) != 0) return {0, 0};
    sockaddr_in local{};
#ifdef _WIN32
    int size = sizeof(local);
#else
    socklen_t size = sizeof(local);
#endif
    if (getsockname(probe.value, reinterpret_cast<sockaddr*>(&local), &size) != 0) return {0, 0};
    uint32_t address = ntohl(local.sin_addr.s_addr);
    for (const auto& i : interfaces)
      if (i.address == address && !loopback(address)) return i;
  } catch (const std::exception&) { /* no preference */ }
  return {0, 0};
}
}

std::vector<LanInterface> lan_interfaces() {
  initialize_sockets();
  std::vector<LanInterface> result;
#ifdef _WIN32
  ULONG size = 16384; std::vector<unsigned char> buffer(size);
  ULONG status = ERROR_BUFFER_OVERFLOW;
  for (int attempt = 0; attempt < 3 && status == ERROR_BUFFER_OVERFLOW; ++attempt) {
    buffer.resize(size);
    status = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
        GAA_FLAG_SKIP_DNS_SERVER, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
  }
  if (status != NO_ERROR) return result; // Fail closed if interface enumeration fails.
  for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || (a->IfType != IF_TYPE_ETHERNET_CSMACD &&
        a->IfType != IF_TYPE_IEEE80211 && a->IfType != IF_TYPE_SOFTWARE_LOOPBACK)) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      if (u->Address.lpSockaddr->sa_family != AF_INET || u->OnLinkPrefixLength == 0 ||
          u->OnLinkPrefixLength > 32) continue;
      auto* addr = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
      result.push_back({ntohl(addr->sin_addr.s_addr), UINT32_MAX << (32 - u->OnLinkPrefixLength)});
    }
  }
#else
  ifaddrs* addresses = nullptr;
  if (getifaddrs(&addresses) != 0) return result;
  for (auto* a = addresses; a; a = a->ifa_next) {
    if (!a->ifa_addr || !a->ifa_netmask || a->ifa_addr->sa_family != AF_INET ||
        !(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_POINTOPOINT)) continue;
    auto ip = ntohl(reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr.s_addr);
    auto mask = ntohl(reinterpret_cast<sockaddr_in*>(a->ifa_netmask)->sin_addr.s_addr);
    if (mask) result.push_back({ip, mask});
  }
  freeifaddrs(addresses);
#endif
  return result;
}

bool lan_peer(const std::string& address, const std::vector<LanInterface>& interfaces) {
  if (address == "::1") return true;
  std::string v4 = address;
  if (v4.rfind("::ffff:", 0) == 0) v4 = v4.substr(7);
  uint32_t ip;
  if (!parse_ip(v4, ip) || ip == 0 || ip == UINT32_MAX || (ip >> 28) >= 14) return false;
  if (loopback(ip)) return true;
  for (const auto& i : interfaces) {
    if (!i.mask || loopback(i.address)) continue;
    if ((ip & i.mask) == (i.address & i.mask) &&
        (i.mask == UINT32_MAX || (ip != (i.address & i.mask) && ip != (i.address | ~i.mask)))) return true;
  }
  return false;
}
bool lan_peer(const std::string& address) {
  // Keep policy current when adapters change; loopback still works if enumeration fails.
  // Enumeration is deliberately not cached across network changes.
  return lan_peer(address, lan_interfaces());
}
bool valid_lan_hostname(const std::string& hostname) {
  if (hostname.empty() || hostname.size() > 253) return false;
  size_t label = 0;
  for (size_t n = 0; n < hostname.size(); ++n) {
    unsigned char c = hostname[n];
    if (c == '.') {
      if (!label || hostname[n - 1] == '-') return false;
      label = 0;
    } else {
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-') || (!label && c == '-') || ++label > 63) return false;
    }
  }
  return label > 0 && hostname.back() != '-';
}
std::string machine_hostname() {
  initialize_sockets(); char name[256]{};
  if (gethostname(name, sizeof(name) - 1) != 0 || !valid_lan_hostname(name))
    throw std::runtime_error("could not determine hostname; specify --name");
  return name;
}

struct LanAdvertisement::Impl {
  UdpSocket socket;
  std::atomic<bool> running{true};
  std::thread thread;
  Impl(const std::string& hostname, int http_port, int discovery_port,
       const std::string& bind_host, bool token_required, std::string instance) {
    check_port(http_port); check_port(discovery_port);
    if (!valid_lan_hostname(hostname)) throw std::runtime_error("invalid advertised hostname (--name)");
    if (instance.empty()) instance = new_uuid();
    if (!valid_hub_instance(instance)) throw std::runtime_error("invalid hub instance id");
    // Deliberately exclusive: one advertiser per discovery port on a machine.
#ifdef _WIN32
    BOOL exclusive = TRUE;
    setsockopt(socket.value, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<char*>(&exclusive), sizeof(exclusive));
#endif
    auto addr = endpoint(INADDR_ANY, discovery_port);
    if (bind(socket.value, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
      throw std::runtime_error("discovery UDP port " + std::to_string(discovery_port) +
                               " is unavailable; use --discovery-port or --no-discovery");
    // Bind overrides constrain which interfaces are advertised, even though broadcasts
    // need a wildcard UDP listener. HTTP is already bound before this object is created.
    std::set<uint32_t> allowed;
    if (bind_host != "0.0.0.0") {
      addrinfo hints{}; hints.ai_family = AF_INET; addrinfo* addresses = nullptr;
      if (getaddrinfo(bind_host.c_str(), nullptr, &hints, &addresses) != 0)
        throw std::runtime_error("cannot resolve discovery bind address");
      for (auto* a = addresses; a; a = a->ai_next)
        allowed.insert(ntohl(reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr.s_addr));
      freeaddrinfo(addresses);
    }
    thread = std::thread([this, hostname, http_port, token_required, allowed, instance] {
      std::map<uint32_t, std::chrono::steady_clock::time_point> recent;
      while (running) {
        if (!readable(socket.value, 100)) continue;
        char buffer[1024]; sockaddr_in sender{};
#ifdef _WIN32
        int size = sizeof(sender);
#else
        socklen_t size = sizeof(sender);
#endif
        int count = recvfrom(socket.value, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&sender), &size);
        if (count <= 0 || count >= static_cast<int>(sizeof(buffer))) continue;
        try {
          uint32_t peer = ntohl(sender.sin_addr.s_addr);
          auto interfaces = lan_interfaces();
          if (!allowed.empty()) interfaces.erase(std::remove_if(interfaces.begin(), interfaces.end(),
            [&](const auto& i) { return !allowed.count(i.address); }), interfaces.end());
          if (loopback(peer) && !allowed.empty() && !allowed.count(INADDR_LOOPBACK)) continue;
          if (!lan_peer(ip_string(peer), interfaces)) continue;
          auto now = std::chrono::steady_clock::now();
          auto found = recent.find(peer);
          if (found != recent.end() && now - found->second < std::chrono::milliseconds(200)) continue;
          auto request = json::parse(buffer, buffer + count);
          if (request.value("service", "") != "hashstash-discover" || request.value("version", 0) != 1) continue;
          auto nonce = request.value("nonce", "");
          if (nonce.size() != 32 || nonce.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
          if (recent.size() > 256) recent.clear();
          recent[peer] = now;
          auto response = json{{"service", "hashstash-hub"}, {"version", 1}, {"nonce", nonce},
            {"hostname", hostname}, {"instance", instance}, {"port", http_port}, {"token_required", token_required}}.dump();
          sendto(socket.value, response.data(), static_cast<int>(response.size()), 0,
                 reinterpret_cast<sockaddr*>(&sender), sizeof(sender));
        } catch (const std::exception&) { /* Ignore malformed or unrelated LAN datagrams. */ }
      }
    });
  }
  ~Impl() { running = false; if (thread.joinable()) thread.join(); }
};
LanAdvertisement::LanAdvertisement(const std::string& hostname, int http_port, int discovery_port,
                                   const std::string& bind_host, bool token_required, const std::string& instance)
    : impl_(std::make_unique<Impl>(hostname, http_port, discovery_port, bind_host, token_required, instance)) {}
LanAdvertisement::~LanAdvertisement() = default;

bool valid_hub_instance(const std::string& instance) {
  return instance.size() == 32 && instance.find_first_not_of("0123456789abcdef") == std::string::npos;
}

nlohmann::json hubs_from_sightings(const nlohmann::json& sightings, LanInterface preferred) {
  struct Seen { uint32_t address; int port; const json* row; };
  std::vector<Seen> seen;
  for (const auto& s : sightings) {
    uint32_t address = 0; int port = s.value("port", 0);
    if (parse_ip(s.value("address", ""), address) && port >= 1 && port <= 65535) seen.push_back({address, port, &s});
  }
  // Sightings that share a name for the hub, or an address, are of one hub.
  std::vector<size_t> group(seen.size());
  std::iota(group.begin(), group.end(), size_t{0});
  auto root = [&](size_t n) { while (group[n] != n) n = group[n] = group[group[n]]; return n; };
  std::map<std::string, size_t> first;
  for (size_t n = 0; n < seen.size(); ++n) {
    std::string port = ":" + std::to_string(seen[n].port), key = seen[n].row->value("key", "");
    for (const auto& tag : {key.empty() ? std::string() : "key " + key + port, "at " + ip_string(seen[n].address) + port}) {
      if (tag.empty()) continue;
      auto known = first.emplace(tag, n);
      if (!known.second) group[root(n)] = root(known.first->second);
    }
  }
  std::map<size_t, std::vector<size_t>> members;
  for (size_t n = 0; n < seen.size(); ++n) members[root(n)].push_back(n);
  json hubs = json::array();
  for (const auto& [unused, of_hub] : members) {
    (void)unused;
    std::set<uint32_t> addresses;
    for (auto n : of_hub) addresses.insert(seen[n].address);
    // This machine's own hub also answers on loopback: said only when nothing else is.
    if (std::any_of(addresses.begin(), addresses.end(), [](uint32_t a) { return !loopback(a); }))
      for (auto it = addresses.begin(); it != addresses.end();) it = loopback(*it) ? addresses.erase(it) : std::next(it);
    uint32_t chosen = *addresses.begin();
    if (preferred.address && preferred.mask)
      for (auto a : addresses)
        if ((a & preferred.mask) == (preferred.address & preferred.mask)) { chosen = a; break; }
    const json* row = nullptr; std::string mdns_name;
    for (auto n : of_hub) {
      if (seen[n].address == chosen && !row) row = seen[n].row;
      if (mdns_name.empty() || seen[n].address == chosen) {
        auto name = seen[n].row->value("mdns_name", "");
        if (!name.empty()) mdns_name = name;
      }
    }
    int port = seen[of_hub.front()].port;
    auto url_of = [&](uint32_t a) { return "http://" + ip_string(a) + ":" + std::to_string(port); };
    std::string name = row->value("hostname", ""), url = url_of(chosen);
    json hub = {{"hostname", name}, {"address", ip_string(chosen)}, {"port", port},
      {"url", url}, {"hostname_url", "http://" + name + ":" + std::to_string(port)},
      {"projects_url", url + "/api/projects"}, {"mcp_url_template", url + "/mcp/{project}"},
      {"token_required", row->value("token_required", false)}, {"other_urls", json::array()}};
    for (auto a : addresses) if (a != chosen) hub["other_urls"].push_back(url_of(a));
    if (!mdns_name.empty()) hub["mdns_name"] = mdns_name;
    hubs.push_back(std::move(hub));
  }
  std::sort(hubs.begin(), hubs.end(), [](const auto& a, const auto& b) { return a["url"] < b["url"]; });
  return hubs;
}

nlohmann::json discover_hubs(int wait_ms, int port, bool mdns) {
  check_port(port);
  if (wait_ms < 100 || wait_ms > 10000) throw std::runtime_error("discovery wait must be 100..10000 milliseconds");
  // Over mDNS at the same time; a network or machine without it just adds nothing.
  std::future<json> announced;
  if (mdns) announced = std::async(std::launch::async, [wait_ms] {
    try { return mdns_browse_hubs(wait_ms); } catch (const std::exception&) { return json::array(); }
  });
  UdpSocket socket;
  int enabled = 1, ttl = 1;
  if (setsockopt(socket.value, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char*>(&enabled), sizeof(enabled)) != 0)
    throw std::runtime_error("could not enable local discovery broadcasts");
  setsockopt(socket.value, IPPROTO_IP, IP_TTL, reinterpret_cast<char*>(&ttl), sizeof(ttl));
  auto local = endpoint(INADDR_ANY, 0);
  if (bind(socket.value, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0)
    throw std::runtime_error("could not bind local discovery client");
  auto interfaces = lan_interfaces();
  std::set<uint32_t> targets{INADDR_LOOPBACK};
  for (const auto& i : interfaces)
    if (!loopback(i.address) && i.mask && i.mask != UINT32_MAX) targets.insert(i.address | ~i.mask);
  std::string nonce = new_uuid(); nonce.erase(std::remove(nonce.begin(), nonce.end(), '-'), nonce.end());
  auto query = json{{"service", "hashstash-discover"}, {"version", 1}, {"nonce", nonce}}.dump();
  // Every address a hub answers from is noted; hubs_from_sightings makes one row per hub.
  json sightings = json::array(); std::set<std::string> seen;
  auto started = std::chrono::steady_clock::now(), next_send = started;
  while (std::chrono::steady_clock::now() - started < std::chrono::milliseconds(wait_ms)) {
    auto now = std::chrono::steady_clock::now();
    if (now >= next_send) {
      for (auto ip : targets) {
        auto dest = endpoint(ip, port);
        sendto(socket.value, query.data(), static_cast<int>(query.size()), 0, reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
      }
      next_send = now + std::chrono::milliseconds(500);
    }
    if (!readable(socket.value, 50)) continue;
    char buffer[1024]; sockaddr_in sender{};
#ifdef _WIN32
    int size = sizeof(sender);
#else
    socklen_t size = sizeof(sender);
#endif
    int count = recvfrom(socket.value, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&sender), &size);
    if (count <= 0 || count >= static_cast<int>(sizeof(buffer)) || ntohs(sender.sin_port) != port) continue;
    auto address = ip_string(ntohl(sender.sin_addr.s_addr));
    if (!lan_peer(address, interfaces)) continue;
    try {
      auto reply = json::parse(buffer, buffer + count);
      if (reply.value("service", "") != "hashstash-hub" || reply.value("version", 0) != 1 || reply.value("nonce", "") != nonce) continue;
      auto name = reply.value("hostname", ""); int http_port = reply.value("port", 0);
      if (!valid_lan_hostname(name) || http_port < 1 || http_port > 65535) continue;
      auto instance = reply.value("instance", "");
      if (!valid_hub_instance(instance)) continue;
      if (!seen.insert(instance + " " + address + ":" + std::to_string(http_port)).second) continue;
      sightings.push_back({{"key", "id:" + instance}, {"hostname", name}, {"address", address}, {"port", http_port},
        {"token_required", reply.value("token_required", false)}});
    } catch (const std::exception&) { /* Discovery is untrusted input. */ }
  }
  if (announced.valid())
    for (auto& sighting : announced.get()) sightings.push_back(std::move(sighting));
  return hubs_from_sightings(sightings, default_route_interface(interfaces));
}
}  // namespace hs
