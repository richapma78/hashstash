#pragma once
// Multicast DNS (RFC 6762) and DNS service discovery (RFC 6763) for the hub.
//
// The hub's own discovery (hub/lan.h) answers only Hashstash clients that already
// know its UDP port. This announces the hub the standard way as well, so anything
// that browses the local network finds it with no hs installed and no port known:
// macOS (dns-sd -B _hashstash._tcp), Linux (avahi-browse -r _hashstash._tcp) and
// Windows (any mDNS/Bonjour browser). It is announced as _hashstash._tcp and, so
// that anything listing web pages lists it too, as _http._tcp with path=/ui.
//
// The responder shares UDP 5353 with the system's own (mDNSResponder, Avahi, the
// Windows DNS client): it answers only for the hub's own names, only to directly
// connected IPv4 subnets, and never asks the network anything on its own.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "hub/lan.h"

namespace hs {

constexpr int kMdnsPort = 5353;

// What one hub announces.
struct MdnsHub {
  std::string hostname;         // the advertised hostname (--name); its first label becomes <label>.local
  int http_port = 7420;         // UI, sync API and MCP
  int discovery_port = 7420;    // the Hashstash UDP discovery port; 0 when that is off
  bool token_required = false;  // said in the TXT record; the token itself never is
  std::string version;
  // This hub process's id, the one its UDP discovery answers with (LanAdvertisement):
  // by it a client knows the hub again at each of its addresses. "" says none.
  std::string id;
};

// "Hashstash hub on <label>", with " (port N)" when the HTTP port is not 7420.
// Always a single DNS label (at most 63 bytes).
std::string mdns_instance_name(const MdnsHub& hub);
// "<first label of hostname>.local"
std::string mdns_host_name(const std::string& hostname);

// The protocol, without sockets (tested on its own).
// The reply to one received packet, or "" when it asks nothing this hub answers.
// from_port is the sender's UDP port: a sender not on 5353 is a "legacy" querier and
// gets a unicast reply carrying its question and query id. address (host byte order)
// is this machine's address on the interface that faces the sender. unicast says
// whether to send the reply back to the sender rather than to the group.
std::string mdns_reply(const MdnsHub& hub, const std::string& packet, int from_port, uint32_t address, bool& unicast);
// Every record unasked, to the group: on start (twice) and, as a goodbye (ttl 0), on stop.
std::string mdns_announcement(const MdnsHub& hub, uint32_t address, bool goodbye);
// A one-shot query for _hashstash._tcp.local, sent from an ephemeral port.
std::string mdns_browse_query(uint16_t id);
// The hubs a reply describes: [{instance, hostname, port, discovery_port, token_required, version, id}]
// (id: "" when the hub gives none, or not a valid one).
// Malformed or unrelated packets give an empty array.
nlohmann::json mdns_parse_hubs(const std::string& packet);

// Who is answered at all: only a sender inside a directly connected IPv4 subnet of
// one of these interfaces. Returns this machine's address on that interface, or 0
// (no reply of any kind). Nothing from beyond a router is answered, so the hub
// cannot be found from outside the local network even if 5353 were reachable.
uint32_t mdns_answering_interface(const std::vector<LanInterface>& interfaces, uint32_t sender);

// Answers queries on UDP 5353 while it exists. Throws when the port cannot be shared.
class MdnsAdvertisement {
 public:
  MdnsAdvertisement(const MdnsHub& hub, const std::string& bind_host);
  ~MdnsAdvertisement();  // stop()
  // Stops answering and says goodbye on every interface it announced on, so
  // browsers drop the hub at once. Once only; safe from another thread.
  void stop();
  MdnsAdvertisement(const MdnsAdvertisement&) = delete;
  MdnsAdvertisement& operator=(const MdnsAdvertisement&) = delete;
 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Until the process ends, a stop by Ctrl+C or SIGTERM (macOS, Linux) or a console
// close (Windows) says goodbye first; the process then ends as it would have.
// A process killed outright cannot: its records then run out within two minutes.
void mdns_goodbye_on_exit_signal(std::shared_ptr<MdnsAdvertisement> mdns);

// Asks the directly connected IPv4 subnets for Hashstash hubs over mDNS and returns
// what answered as sightings for hubs_from_sightings (hub/lan.h): one for each
// address a hub answered from (a hub answers on every network it shares with this
// machine), each with the hub's key: its id, or for a hub that gives none the name
// it is announced under. No HTTP request is made.
nlohmann::json mdns_browse_hubs(int wait_ms);

}  // namespace hs
