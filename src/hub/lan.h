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
nlohmann::json discover_hubs(int wait_ms = 1500, int port = kDiscoveryPort);

// Windows: exact executable, LocalSubnet, Private/Domain, no edge traversal.
// Creates/repairs only Hashstash's rules. An elevated first run is required.
// Other platforms: leaves firewall management to the administrator.
void ensure_lan_firewall(int http_port, int discovery_port);
void elevate_lan_firewall(int http_port, int discovery_port);

}  // namespace hs
