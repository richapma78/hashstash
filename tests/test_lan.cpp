#include "hub/lan.h"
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

int main() {
  lan_subnet_policy(); lan_hostname_validation();
  std::cout << "LAN policy tests: " << failed << " failures\n";
  return failed ? 1 : 0;
}
