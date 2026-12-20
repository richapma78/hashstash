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
// The id one running hub answers discovery with: 32 lowercase hex characters (new_uuid()).
bool valid_hub_instance(const std::string& instance);
class LanAdvertisement {
 public:
  // instance: this hub process's id (made here when ""). A hub that also announces
  // itself over mDNS gives the same id there (MdnsHub::id), so that a client can
  // tell both answers, from any of the hub's addresses, describe one hub.
  LanAdvertisement(const std::string& hostname, int http_port, int discovery_port,
                   const std::string& bind_host, bool token_required, const std::string& instance = "");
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
// One row per hub (hubs_from_sightings), however many of its addresses answered.
nlohmann::json discover_hubs(int wait_ms = 1500, int port = kDiscoveryPort, bool mdns = false);

// Discovery hears a hub once per address it answers from: a hub on a machine with
// several network adapters (Ethernet and Wi-Fi, a virtual switch, a VPN) answers on
// each, and over both the UDP port and mDNS. This makes one row per hub of such
// sightings, [{key, hostname, address, port, token_required, mdns_name?}], without sockets
// (tested on its own). Sightings are of one hub when they have the same key and
// port (key: what the hub calls itself, "" when it says nothing), or the same
// address and port. The row's address is the hub's address on the preferred
// network when it has one there (preferred: one of this machine's interfaces;
// address 0 for none), else its lowest; loopback only when nothing else answered.
// The hub's other addresses are in other_urls. Rows are in the order of their urls.
nlohmann::json hubs_from_sightings(const nlohmann::json& sightings, LanInterface preferred = {0, 0});

// Windows: exact executable, LocalSubnet, Private/Domain, no edge traversal.
// Creates/repairs only Hashstash's rules. An elevated first run is required.
// Other platforms: leaves firewall management to the administrator.
// mdns_port (5353, or 0 for none) is the multicast DNS port the hub answers on.
void ensure_lan_firewall(int http_port, int discovery_port, int mdns_port = 0);
void elevate_lan_firewall(int http_port, int discovery_port, int mdns_port = 0);

}  // namespace hs
