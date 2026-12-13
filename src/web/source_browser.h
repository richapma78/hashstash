#pragma once
#include <string>
namespace hs {
class Repo;
// Read-only browsing of stored project files, never the host filesystem.
std::string source_browser_page(Repo& repo, const std::string& project, const std::string& path);
}
