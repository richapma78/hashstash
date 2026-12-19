#pragma once
// What a hub hands out to the machines that work with it: the client
// programs, the scripts that install them, and what version they are.
//
// The pattern for an upgrade is: upgrade the hub, then each client asks the
// hub whether what it hands out is newer than what the client runs
// (hs version --check, the MCP tool hs_update_check, GET /api/update) and
// installs it when it is. Nothing here updates a client by itself.
//
// Downloads are files in one folder ("clients" beside the hub program unless
// --clients says otherwise), named <program>-<platform>[.exe]:
//   hs-windows-x64.exe  hs-macos-universal  hshub-macos-universal  hs-linux-x64
// with, beside each, <file>.json = {"program","platform","version","build"}
// (the build writes both: cmake --build <dir> --target clients). Other files
// there (an installer package, the editor extension) are handed out as they
// are. The hub's own hs and hshub, in the folder it runs from, are always
// handed out for its own platform without being copied anywhere.
//
//   GET /api/version                         this hub, and every download it has
//   GET /api/update?program=&platform=&version=&build=
//                                            whether a newer one than that is here
//   GET /api/client-setup?project=&os=       how a new machine joins: install, clone, work, push
//   GET /install.sh   /install.ps1           the install scripts, with this hub's address in them
//   GET /download/<file>   <file>.sha256     a download, and its checksum
#include <nlohmann/json.hpp>

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/util.h"

namespace httplib {
class Server;
}

namespace hs {

struct Download {
  std::string file;      // its name under /download/
  std::string program;   // hs | hshub | "" for a file that is not one of the programs
  std::string platform;  // windows-x64 | macos-universal | ... ("" when it has none)
  std::string version, build;  // "" when not known
  std::string sha256;
  std::uintmax_t size = 0;
  fs::path path;
  nlohmann::json to_json(const std::string& hub_url) const;
};

std::string sha256_hex(std::string_view bytes);

class Distribution {
 public:
  // dir: the downloads folder ("" = "clients" beside this program).
  // source_url: where the source can be cloned from, for a machine the hub has no build for.
  Distribution(fs::path dir, std::string source_url);

  const fs::path& dir() const { return dir_; }
  // Every download, the hub's own programs first. Reads the folder again when it changed.
  std::vector<Download> downloads();
  std::optional<Download> find(const std::string& file);
  // The newest build of a program that runs on a platform.
  std::optional<Download> best(const std::string& program, const std::string& platform);

  nlohmann::json version(const std::string& hub_url);
  nlohmann::json update_check(const std::string& hub_url, const std::string& program, const std::string& platform,
                              const std::string& version, const std::string& build);
  nlohmann::json client_setup(const std::string& hub_url, const std::string& project, const std::string& os);
  std::string install_sh(const std::string& hub_url);
  std::string install_ps1(const std::string& hub_url);

 private:
  fs::path dir_;
  std::string source_url_;
  std::mutex mu_;
  std::string stamp_;  // what the folder looked like when it was last read
  std::vector<Download> cached_;
};

// The address a request reached this hub at ("http://host:port"), from its
// Host header when that is a plain host name or address; else fallback.
std::string hub_url_of(const std::string& host_header, const std::string& fallback);

// fallback_url: this hub's address when a request does not say (no Host header).
void mount_distribution(httplib::Server& srv, Distribution& dist, const std::string& fallback_url);

// GET <hub>/<path> as JSON, for a client asking its hub (sends HS_TOKEN when set). Throws on errors.
nlohmann::json hub_get_json(const std::string& hub_url, const std::string& path_and_query);
// "http://host:7420/project" -> {"http://host:7420", "project"}
std::pair<std::string, std::string> split_remote(const std::string& remote_url);

}  // namespace hs
