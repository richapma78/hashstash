#include "hub/lan.h"
#include "hub/mdns.h"
#include <algorithm>
#include <iostream>
static int failed = 0;
#define CHECK(expr) do { if (!(expr)) { ++failed; std::cerr << "Failed: " #expr "\n"; } } while (0)

static void lan_subnet_policy() {
  std::vector<hs::LanInterface> interfaces{{0xc0a80120, 0xffffff00}, {0x0a070203, 0xffff0000}};
  CHECK(hs::lan_peer("127.0.0.1", {}));
  CHECK(hs::lan_peer("::1", {}));
  CHECK(hs::lan_peer("192.168.1.45", interfaces));
  CHECK(hs::lan_peer("::ffff:192.168.1.45", interfaces));
  CHECK(hs::lan_peer("10.7.255.254", interfaces));
  CHECK(!hs::lan_peer("192.168.2.45", interfaces));
  CHECK(!hs::lan_peer("10.8.2.3", interfaces));
  CHECK(!hs::lan_peer("8.8.8.8", interfaces));
  CHECK(!hs::lan_peer("192.168.1.0", interfaces));
  CHECK(!hs::lan_peer("192.168.1.255", interfaces));
  CHECK(!hs::lan_peer("255.255.255.255", interfaces));
  CHECK(!hs::lan_peer("224.0.0.1", interfaces));
  CHECK(!hs::lan_peer("0.0.0.0", interfaces));
  CHECK(!hs::lan_peer("2001:db8::1", interfaces));
  CHECK(!hs::lan_peer("192.168.1.45", {}));
  CHECK(!hs::lan_peer("8.8.8.8", {{0xc0a80120, 0}}));
  CHECK(!hs::lan_peer("example.org", interfaces));
  CHECK(!hs::lan_peer("192.168.1.45:7420", interfaces));
}

static void lan_hostname_validation() {
  CHECK(hs::valid_lan_hostname("MY-PC"));
  CHECK(hs::valid_lan_hostname("my-pc.home.arpa"));
  CHECK(!hs::valid_lan_hostname(""));
  CHECK(!hs::valid_lan_hostname("-pc"));
  CHECK(!hs::valid_lan_hostname("pc-"));
  CHECK(!hs::valid_lan_hostname("pc..local"));
  CHECK(!hs::valid_lan_hostname("pc\nforged"));
  CHECK(!hs::valid_lan_hostname("http://pc"));
  CHECK(!hs::valid_lan_hostname("pc:80"));
  CHECK(!hs::valid_lan_hostname("pc/evil"));
  CHECK(!hs::valid_lan_hostname(std::string(64, 'a')));
}


// ---- multicast DNS ----------------------------------------------------------
static std::string mdns_query(const std::string& name_dotted, uint16_t type, uint16_t id = 0, bool unicast_bit = false) {
  std::string q; auto put16 = [&](uint16_t v) { q += char(v >> 8); q += char(v & 0xFF); };
  put16(id); put16(0); put16(1); put16(0); put16(0); put16(0);
  size_t start = 0;
  while (start <= name_dotted.size()) {
    size_t dot = name_dotted.find('.', start); if (dot == std::string::npos) dot = name_dotted.size();
    q += char(dot - start); q += name_dotted.substr(start, dot - start); start = dot + 1;
  }
  q += '\0'; put16(type); put16(unicast_bit ? 0x8001 : 1);
  return q;
}

static void mdns_only_answers_the_local_network() {
  // 192.168.1.32/24 on Wi-Fi, 10.7.2.3/16 on Ethernet, plus loopback.
  std::vector<hs::LanInterface> interfaces{{0xc0a80120, 0xffffff00}, {0x0a070203, 0xffff0000}, {0x7f000001, 0xff000000}};
  CHECK(hs::mdns_answering_interface(interfaces, 0xc0a8012d) == 0xc0a80120);  // 192.168.1.45: the Wi-Fi side
  CHECK(hs::mdns_answering_interface(interfaces, 0x0a07fffe) == 0x0a070203);  // 10.7.255.254: the Ethernet side
  CHECK(hs::mdns_answering_interface(interfaces, 0xc0a80120) == 0xc0a80120);  // looped back from this machine
  CHECK(hs::mdns_answering_interface(interfaces, 0xc0a8022d) == 0);  // 192.168.2.45: beyond a router
  CHECK(hs::mdns_answering_interface(interfaces, 0x08080808) == 0);  // 8.8.8.8: the internet
  CHECK(hs::mdns_answering_interface(interfaces, 0x0a080203) == 0);  // 10.8.2.3: next subnet over
  CHECK(hs::mdns_answering_interface(interfaces, 0xc0a801ff) == 0);  // the subnet's broadcast address
  CHECK(hs::mdns_answering_interface(interfaces, 0xc0a80100) == 0);  // the subnet's network address
  CHECK(hs::mdns_answering_interface(interfaces, 0xe00000fb) == 0);  // a multicast "sender"
  CHECK(hs::mdns_answering_interface(interfaces, 0x7f000001) == 0);  // loopback is not a LAN
  CHECK(hs::mdns_answering_interface({}, 0xc0a8012d) == 0);          // no interfaces: nobody
}

static void mdns_protocol() {
  hs::MdnsHub hub{"Studio-PC", 7420, 7420, true, "0.2.1"};
  CHECK(hs::mdns_instance_name(hub) == "Hashstash hub on Studio-PC");
  CHECK(hs::mdns_host_name("Studio-PC") == "Studio-PC.local");
  CHECK(hs::mdns_host_name("my-pc.home.arpa") == "my-pc.local");
  CHECK(hs::mdns_instance_name({"pc", 8000}) == "Hashstash hub on pc (port 8000)");
  CHECK(hs::mdns_instance_name({std::string(63, 'a'), 65535}).size() <= 63);
  const uint32_t me = 0xc0a80120;
  bool unicast = true;

  // A browser asking for the service type gets the hub, with SRV, TXT and address added.
  auto reply = hs::mdns_reply(hub, mdns_query("_hashstash._tcp.local", 12), 5353, me, unicast);
  CHECK(!reply.empty() && !unicast);
  auto hubs = hs::mdns_parse_hubs(reply);
  CHECK(hubs.size() == 1);
  if (hubs.size() == 1) {
    CHECK(hubs[0]["instance"] == "Hashstash hub on Studio-PC");
    CHECK(hubs[0]["hostname"] == "Studio-PC" && hubs[0]["port"] == 7420 && hubs[0]["discovery_port"] == 7420);
    CHECK(hubs[0]["token_required"] == true && hubs[0]["version"] == "0.2.1");
  }
  CHECK(reply.find("auth=token") != std::string::npos);
  CHECK(reply.find(std::string("\xc0\xa8\x01\x20", 4)) != std::string::npos);  // A 192.168.1.32
  // Web browsers looking for any web page find it too, with the page's path.
  reply = hs::mdns_reply(hub, mdns_query("_http._tcp.local", 12), 5353, me, unicast);
  CHECK(!reply.empty() && reply.find("path=/ui") != std::string::npos);
  // The list of service types names it.
  reply = hs::mdns_reply(hub, mdns_query("_services._dns-sd._udp.local", 12), 5353, me, unicast);
  CHECK(reply.find("_hashstash") != std::string::npos);
  // Names are compared without case; the QU bit asks for a unicast reply.
  reply = hs::mdns_reply(hub, mdns_query("_HASHSTASH._TCP.LOCAL", 12, 0, true), 5353, me, unicast);
  CHECK(!reply.empty() && unicast);
  // The host name resolves.
  reply = hs::mdns_reply(hub, mdns_query("studio-pc.local", 1), 5353, me, unicast);
  CHECK(!reply.empty());

  // A legacy (one-shot) query from another port: unicast, its id and question echoed, TTL at most 10 s.
  reply = hs::mdns_reply(hub, mdns_query("_hashstash._tcp.local", 12, 0x1234), 50000, me, unicast);
  CHECK(unicast && reply.size() > 12 && uint8_t(reply[0]) == 0x12 && uint8_t(reply[1]) == 0x34 && reply[5] == 1);
  CHECK(hs::mdns_parse_hubs(reply).size() == 1);
  CHECK(hs::mdns_parse_hubs(hs::mdns_reply(hub, hs::mdns_browse_query(0), 50000, me, unicast)).size() == 1);

  // Nothing for other names, other services, responses, or junk.
  CHECK(hs::mdns_reply(hub, mdns_query("_ipp._tcp.local", 12), 5353, me, unicast).empty());
  CHECK(hs::mdns_reply(hub, mdns_query("other-pc.local", 1), 5353, me, unicast).empty());
  auto response = mdns_query("_hashstash._tcp.local", 12); response[2] = char(0x84);
  CHECK(hs::mdns_reply(hub, response, 5353, me, unicast).empty());
  CHECK(hs::mdns_reply(hub, "", 5353, me, unicast).empty());
  CHECK(hs::mdns_reply(hub, std::string(12, '\0') + "\x05short", 5353, me, unicast).empty());
  // A compression pointer to itself (or forwards) must not loop.
  std::string loop = std::string("\0\0\0\0\0\1\0\0\0\0\0\0", 12) + "\xc0\x0c" + std::string("\0\x0c\0\x01", 4);
  CHECK(hs::mdns_reply(hub, loop, 5353, me, unicast).empty());
  CHECK(hs::mdns_parse_hubs(loop).empty());
  CHECK(hs::mdns_parse_hubs("not a packet").empty());
  // A truncated reply gives nothing rather than a half-read hub.
  reply = hs::mdns_reply(hub, mdns_query("_hashstash._tcp.local", 12), 5353, me, unicast);
  CHECK(hs::mdns_parse_hubs(reply.substr(0, reply.size() - 9)).empty());
  // An announcement says a token is needed (the hub never has the token to give away).
  CHECK(hs::mdns_announcement(hub, me, false).find("auth=token") != std::string::npos);
  // A goodbye withdraws the hub's own records (TTL 0) and leaves the machine's address alone.
  auto bye = hs::mdns_announcement(hub, me, true);
  CHECK(bye.find(std::string("\xc0\xa8\x01\x20", 4)) == std::string::npos);
  CHECK(bye.find(std::string("\0\0\0\0", 4), 12) != std::string::npos);
  // A hostile hostname in a reply is refused.
  hs::MdnsHub bad{"bad name", 7420, 7420, false, "1"};
  CHECK(hs::mdns_parse_hubs(hs::mdns_reply(bad, mdns_query("_hashstash._tcp.local", 12), 5353, me, unicast)).empty());

  // The hub's id travels in the TXT record, the same from each of its addresses;
  // a hub with none, or with something that is not an id, gives "".
  CHECK(hubs.size() == 1 && hubs[0]["id"] == "");
  const std::string id = "0123456789abcdef0123456789abcdef";
  hs::MdnsHub known{"Studio-PC", 7420, 7420, false, "0.2.1", id};
  for (uint32_t address : {me, uint32_t{0x0a070203}}) {
    hubs = hs::mdns_parse_hubs(hs::mdns_reply(known, mdns_query("_hashstash._tcp.local", 12), 5353, address, unicast));
    CHECK(hubs.size() == 1 && hubs[0]["id"] == id);
  }
  CHECK(hs::mdns_announcement(known, me, false).find("id=" + id) != std::string::npos);
  for (const char* not_an_id : {"0123", "0123456789ABCDEF0123456789ABCDEF", "0123456789abcdef0123456789abcdeg"}) {
    hs::MdnsHub odd{"Studio-PC", 7420, 7420, false, "0.2.1", not_an_id};
    hubs = hs::mdns_parse_hubs(hs::mdns_reply(odd, mdns_query("_hashstash._tcp.local", 12), 5353, me, unicast));
    CHECK(hubs.size() == 1 && hubs[0]["id"] == "");
  }
  CHECK(hs::valid_hub_instance(id) && !hs::valid_hub_instance("") && !hs::valid_hub_instance(id + "0"));
}

// A hub on a machine with several network adapters answers from each address, and
// over UDP discovery and mDNS both: it is one hub, listed once.
static void a_hub_with_several_addresses_is_one_row() {
  using json = nlohmann::json;
  const std::string a = "id:" + std::string(32, 'a'), b = "id:" + std::string(32, 'b');
  auto seen = [](const std::string& key, const std::string& address, int port, const std::string& mdns_name = "") {
    json s = {{"key", key}, {"hostname", "studio"}, {"address", address}, {"port", port}, {"token_required", false}};
    if (!mdns_name.empty()) s["mdns_name"] = mdns_name;
    return s;
  };
  const hs::LanInterface lan{0xc0a8012c, 0xffffff00}, vm{0xac1d7001, 0xfffff000};  // 192.168.1.44/24, 172.29.112.1/20

  // The machine's own hub: the LAN adapter, a virtual switch and loopback, both ways.
  json sightings = json::array({seen(a, "127.0.0.1", 7420), seen(a, "172.29.112.1", 7420, "Hashstash hub on studio"),
                                seen(a, "192.168.1.44", 7420, "Hashstash hub on studio"), seen(a, "192.168.1.44", 7420)});
  auto hubs = hs::hubs_from_sightings(sightings, lan);
  CHECK(hubs.size() == 1);
  if (hubs.size() == 1) {
    CHECK(hubs[0]["url"] == "http://192.168.1.44:7420" && hubs[0]["address"] == "192.168.1.44" && hubs[0]["port"] == 7420);
    CHECK(hubs[0]["other_urls"] == json::array({"http://172.29.112.1:7420"}));  // loopback is not said beside real addresses
    CHECK(hubs[0]["hostname"] == "studio" && hubs[0]["hostname_url"] == "http://studio:7420");
    CHECK(hubs[0]["projects_url"] == "http://192.168.1.44:7420/api/projects");
    CHECK(hubs[0]["mcp_url_template"] == "http://192.168.1.44:7420/mcp/{project}");
    CHECK(hubs[0]["mdns_name"] == "Hashstash hub on studio" && hubs[0]["token_required"] == false);
  }
  // The network this machine prefers decides the address; with none it is the lowest. Order does not matter.
  hubs = hs::hubs_from_sightings(sightings, vm);
  CHECK(hubs.size() == 1 && hubs[0]["url"] == "http://172.29.112.1:7420" &&
        hubs[0]["other_urls"] == json::array({"http://192.168.1.44:7420"}));
  std::reverse(sightings.begin(), sightings.end());
  CHECK(hs::hubs_from_sightings(sightings, lan) == hs::hubs_from_sightings(json::array({sightings[3], sightings[0], sightings[2], sightings[1]}), lan));
  hubs = hs::hubs_from_sightings(sightings);
  CHECK(hubs.size() == 1 && hubs[0]["url"] == "http://172.29.112.1:7420");

  // Only loopback answered: that is the address.
  hubs = hs::hubs_from_sightings(json::array({seen(a, "127.0.0.1", 7420), seen(a, "127.0.0.1", 7420)}), lan);
  CHECK(hubs.size() == 1 && hubs[0]["url"] == "http://127.0.0.1:7420" && hubs[0]["other_urls"].empty());

  // Two hubs stay two: other ids, or one machine's two hub processes on two ports.
  hubs = hs::hubs_from_sightings(json::array({seen(a, "192.168.1.44", 7420), seen(b, "192.168.1.50", 7420),
                                              seen(b, "192.168.1.44", 7421), seen(a, "192.168.1.44", 7421)}), lan);
  CHECK(hubs.size() == 3);
  // Two hubs of one name on two networks are two hubs: their ids differ.
  hubs = hs::hubs_from_sightings(json::array({seen(a, "192.168.1.60", 7420, "Hashstash hub on studio"),
                                              seen(b, "172.29.112.9", 7420, "Hashstash hub on studio")}), lan);
  CHECK(hubs.size() == 2);

  // An earlier hub gives no id over mDNS: known there by its announced name, and by
  // an address it shares with the UDP answer, so it is still one row.
  hubs = hs::hubs_from_sightings(json::array({seen("mdns:hashstash hub on studio", "172.29.112.1", 7420, "Hashstash hub on studio"),
                                              seen("mdns:hashstash hub on studio", "192.168.1.44", 7420, "Hashstash hub on studio"),
                                              seen(a, "192.168.1.44", 7420)}), lan);
  CHECK(hubs.size() == 1 && hubs[0]["url"] == "http://192.168.1.44:7420" && hubs[0]["other_urls"].size() == 1);
  // No key at all: only a shared address makes two sightings one hub.
  hubs = hs::hubs_from_sightings(json::array({seen("", "192.168.1.44", 7420), seen("", "192.168.1.44", 7420), seen("", "192.168.1.45", 7420)}), lan);
  CHECK(hubs.size() == 2);

  // Untrusted input: rows without a usable address or port are left out, not thrown on.
  hubs = hs::hubs_from_sightings(json::array({seen(a, "not an address", 7420), seen(a, "192.168.1.44", 0),
                                              seen(a, "192.168.1.44", 70000), json::object()}), lan);
  CHECK(hubs.empty());
  CHECK(hs::hubs_from_sightings(json::array()).empty());
}

int main() {
  lan_subnet_policy(); lan_hostname_validation(); mdns_only_answers_the_local_network(); mdns_protocol();
  a_hub_with_several_addresses_is_one_row();
  std::cout << "LAN policy tests: " << failed << " failures\n";
  return failed ? 1 : 0;
}
