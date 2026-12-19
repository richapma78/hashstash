#pragma once
// What this build is: its version, when it was built, and what it runs on.
// hs version, hshub version, the MCP tool hs_version and the hub's
// /api/version all answer from here, so a client can be compared with what a
// hub hands out (hub/dist.h).
#include <nlohmann/json.hpp>

#include <string>

namespace hs {

struct BuildInfo {
  std::string version;   // "0.2.0": the release, set in CMakeLists.txt
  std::string build;     // "20261219.0412": when it was configured (UTC), to tell two builds of a release apart
  std::string os;        // windows | macos | linux
  std::string arch;      // x64 | arm64
  std::string platform;  // "<os>-<arch>": what a download for this machine is named by
  int store_format = 0;  // the store format it reads and writes
};

const BuildInfo& build_info();
// {"program", "version", "build", "os", "arch", "platform", "store_format"}
nlohmann::json version_json(const std::string& program);
// "hs 0.2.0 (build 20261219.0412, macos-arm64, store format 7)"
std::string version_line(const std::string& program);

// Compares dotted numbers ("0.10.1" is after "0.9"): -1, 0 or 1.
int compare_versions(const std::string& a, const std::string& b);
// Whether (version, build) b is newer than a: the release first, then the build.
bool is_newer(const std::string& a_version, const std::string& a_build, const std::string& b_version,
              const std::string& b_build);
// Whether a download made for `have` runs on a machine that is `want`
// ("macos-universal" runs on both macOS kinds).
bool platform_serves(const std::string& have, const std::string& want);

// This program's own path ("" if it cannot be told).
std::string own_executable();

}  // namespace hs
