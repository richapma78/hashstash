#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace hs {

// IPv4 addresses in host byte order. Discovery never traverses a router.
struct LanInterface { uint32_t address, mask; };
std::vector<LanInterface> lan_interfaces();
bool lan_peer(const std::string& address, const std::vector<LanInterface>& interfaces);
bool lan_peer(const std::string& address);
std::string machine_hostname();
bool valid_lan_hostname(const std::string& hostname);

constexpr int kDiscoveryPort = 7420;
class LanAdvertisement {
 public:
  LanAdvertisement(const std::string& hostname, int http_port, int discovery_port,
                   const std::string& bind_host, bool token_required);
  ~LanAdvertisement();
  LanAdvertisement(const LanAdvertisement&) = delete;
  LanAdvertisement& operator=(const LanAdvertisement&) = delete;
 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Returns only advertisements received from directly connected IPv4 subnets.
// No HTTP requests, authentication or automatic connection to discovered hosts.
// With mdns, hubs announced over multicast DNS (hub/mdns.h) are added as well, so a
// hub is found whatever its discovery port.
nlohmann::json discover_hubs(int wait_ms = 1500, int port = kDiscoveryPort, bool mdns = false);

// Windows: exact executable, LocalSubnet, Private/Domain, no edge traversal.
// Creates/repairs only Hashstash's rules. An elevated first run is required.
// Other platforms: leaves firewall management to the administrator.
// mdns_port (5353, or 0 for none) is the multicast DNS port the hub answers on.
void ensure_lan_firewall(int http_port, int discovery_port, int mdns_port = 0);
void elevate_lan_firewall(int http_port, int discovery_port, int mdns_port = 0);

}  // namespace hs
