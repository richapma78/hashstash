#include "hub/lan.h"
#include <stdexcept>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <netfw.h>
#include <shellapi.h>
#include <sstream>
#include "core/hash.h"
#include "core/util.h"

namespace hs {
namespace {
template<class T> struct ComPtr {
  T* value = nullptr;
  ~ComPtr() { if (value) value->Release(); }
  T* operator->() const { return value; }
};
struct Bstr {
  BSTR value;
  explicit Bstr(const std::wstring& text) : value(SysAllocString(text.c_str())) {
    if (!value) throw std::bad_alloc();
  }
  ~Bstr() { SysFreeString(value); }
  operator BSTR() const { return value; }
};
void checked(HRESULT hr) {
  if (FAILED(hr)) {
    std::ostringstream text; text << "Windows firewall setup failed (0x" << std::hex << static_cast<unsigned long>(hr)
      << "). Run hshub firewall once as Administrator, or use --no-firewall with administrator-managed rules.";
    throw std::runtime_error(text.str());
  }
}
struct ComInit {
  HRESULT status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  ComInit() { if (status != RPC_E_CHANGED_MODE) checked(status); }
  ~ComInit() { if (SUCCEEDED(status)) CoUninitialize(); }
};
std::wstring exe_path() {
  std::wstring path(32768, L'\0');
  DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (!size || size >= path.size()) throw std::runtime_error("cannot determine firewall application path");
  path.resize(size); return path;
}
bool string_matches(INetFwRule* rule, HRESULT (STDMETHODCALLTYPE INetFwRule::*getter)(BSTR*), const std::wstring& expected) {
  BSTR value = nullptr; HRESULT result = (rule->*getter)(&value);
  bool match = SUCCEEDED(result) && value && _wcsicmp(value, expected.c_str()) == 0;
  SysFreeString(value); return match;
}
bool matches(INetFwRule* rule, const std::wstring& app, int port, long protocol) {
  long actual_protocol = 0, profiles = 0;
  NET_FW_RULE_DIRECTION direction{}; NET_FW_ACTION action{};
  VARIANT_BOOL enabled = VARIANT_FALSE, edge = VARIANT_TRUE;
  return SUCCEEDED(rule->get_Protocol(&actual_protocol)) && actual_protocol == protocol &&
    SUCCEEDED(rule->get_Profiles(&profiles)) && profiles == (NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_DOMAIN) &&
    SUCCEEDED(rule->get_Direction(&direction)) && direction == NET_FW_RULE_DIR_IN &&
    SUCCEEDED(rule->get_Action(&action)) && action == NET_FW_ACTION_ALLOW &&
    SUCCEEDED(rule->get_Enabled(&enabled)) && enabled == VARIANT_TRUE &&
    SUCCEEDED(rule->get_EdgeTraversal(&edge)) && edge == VARIANT_FALSE &&
    string_matches(rule, &INetFwRule::get_ApplicationName, app) &&
    string_matches(rule, &INetFwRule::get_LocalPorts, std::to_wstring(port)) &&
    string_matches(rule, &INetFwRule::get_RemoteAddresses, L"LocalSubnet") &&
    string_matches(rule, &INetFwRule::get_InterfaceTypes, L"Lan,Wireless");
}
void ensure_rule(INetFwRules* rules, const std::wstring& app, int port, long protocol) {
  if (port < 1 || port > 65535) throw std::runtime_error("invalid firewall port");
  // A distinct rule per executable/protocol/port; never edit unrelated rules.
  auto key = hash_bytes("firewall", std::string_view(reinterpret_cast<const char*>(app.data()), app.size() * sizeof(wchar_t)));
  std::wstring name = L"Hashstash LAN " + std::wstring(key.begin(), key.begin() + 12) +
      (protocol == NET_FW_IP_PROTOCOL_TCP ? L" TCP " : L" UDP ") + std::to_wstring(port);
  ComPtr<INetFwRule> existing;
  HRESULT found = rules->Item(Bstr(name), &existing.value);
  if (SUCCEEDED(found) && matches(existing.value, app, port, protocol)) return;
  ComPtr<INetFwRule> rule;
  checked(CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER,
                           __uuidof(INetFwRule), reinterpret_cast<void**>(&rule.value)));
  checked(rule->put_Name(Bstr(name)));
  checked(rule->put_Description(Bstr(L"Hashstash: directly connected LAN clients only; no public profile or edge traversal.")));
  checked(rule->put_Grouping(Bstr(L"Hashstash LAN")));
  checked(rule->put_ApplicationName(Bstr(app)));
  checked(rule->put_Protocol(protocol));
  checked(rule->put_LocalPorts(Bstr(std::to_wstring(port))));
  checked(rule->put_RemoteAddresses(Bstr(L"LocalSubnet")));
  checked(rule->put_InterfaceTypes(Bstr(L"Lan,Wireless")));
  checked(rule->put_Direction(NET_FW_RULE_DIR_IN));
  checked(rule->put_Profiles(NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_DOMAIN));
  checked(rule->put_EdgeTraversal(VARIANT_FALSE));
  checked(rule->put_Action(NET_FW_ACTION_ALLOW));
  checked(rule->put_Enabled(VARIANT_TRUE));
  // Add replaces a rule with the same name. Already-correct rules need no elevation.
  checked(rules->Add(rule.value));
}
}
void ensure_lan_firewall(int http_port, int discovery_port, int mdns_port) {
  ComInit init;
  ComPtr<INetFwPolicy2> policy;
  checked(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                           __uuidof(INetFwPolicy2), reinterpret_cast<void**>(&policy.value)));
  ComPtr<INetFwRules> rules; checked(policy->get_Rules(&rules.value));
  auto path = exe_path();
  ensure_rule(rules.value, path, http_port, NET_FW_IP_PROTOCOL_TCP);
  if (discovery_port) ensure_rule(rules.value, path, discovery_port, NET_FW_IP_PROTOCOL_UDP);
  if (mdns_port) ensure_rule(rules.value, path, mdns_port, NET_FW_IP_PROTOCOL_UDP);
}
void elevate_lan_firewall(int http_port, int discovery_port, int mdns_port) {
  auto path = exe_path();
  auto args = L"firewall --port " + std::to_wstring(http_port) +
    (discovery_port ? L" --discovery-port " + std::to_wstring(discovery_port) : L" --no-discovery") +
    (mdns_port ? L"" : L" --no-mdns");
  SHELLEXECUTEINFOW info{}; info.cbSize = sizeof(info); info.fMask = SEE_MASK_NOCLOSEPROCESS;
  info.lpVerb = L"runas"; info.lpFile = path.c_str(); info.lpParameters = args.c_str(); info.nShow = SW_HIDE;
  if (!ShellExecuteExW(&info)) throw std::runtime_error("Windows firewall permission was not granted; LAN hub was not started");
  DWORD wait = WaitForSingleObject(info.hProcess, 60000), code = 1;
  if (wait == WAIT_OBJECT_0) GetExitCodeProcess(info.hProcess, &code);
  CloseHandle(info.hProcess);
  if (wait != WAIT_OBJECT_0 || code) throw std::runtime_error("elevated firewall setup did not complete; LAN hub was not started");
  ensure_lan_firewall(http_port, discovery_port, mdns_port);
}
}  // namespace hs
#else
namespace hs {
void ensure_lan_firewall(int, int, int) {}
void elevate_lan_firewall(int, int, int) {}
}
#endif
