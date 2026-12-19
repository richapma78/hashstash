#include "core/version.h"

#include <vector>

#include "core/store.h"
#include "core/util.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <climits>
#include <cstdlib>
#endif

#ifndef HS_BUILD_STAMP
#define HS_BUILD_STAMP "0"
#endif

namespace hs {

const BuildInfo& build_info() {
  static const BuildInfo info = [] {
    BuildInfo b;
    b.version = HS_VERSION;
    b.build = HS_BUILD_STAMP;
#if defined(_WIN32)
    b.os = "windows";
#elif defined(__APPLE__)
    b.os = "macos";
#else
    b.os = "linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    b.arch = "arm64";
#else
    b.arch = "x64";
#endif
    b.platform = b.os + "-" + b.arch;
    b.store_format = kStoreVersion;
    return b;
  }();
  return info;
}

nlohmann::json version_json(const std::string& program) {
  const BuildInfo& b = build_info();
  return {{"program", program}, {"version", b.version}, {"build", b.build}, {"os", b.os},
          {"arch", b.arch}, {"platform", b.platform}, {"store_format", b.store_format}};
}

std::string version_line(const std::string& program) {
  const BuildInfo& b = build_info();
  return program + " " + b.version + " (build " + b.build + ", " + b.platform + ", store format " +
         std::to_string(b.store_format) + ")";
}

int compare_versions(const std::string& a, const std::string& b) {
  auto parts = [](const std::string& s) {
    std::vector<long long> out;
    long long n = 0;
    bool any = false;
    for (char c : s) {
      if (c >= '0' && c <= '9') {
        n = n * 10 + (c - '0');
        any = true;
      } else {
        if (any) out.push_back(n);
        n = 0, any = false;
      }
    }
    if (any) out.push_back(n);
    return out;
  };
  auto x = parts(a), y = parts(b);
  for (size_t i = 0; i < std::max(x.size(), y.size()); ++i) {
    long long p = i < x.size() ? x[i] : 0, q = i < y.size() ? y[i] : 0;
    if (p != q) return p < q ? -1 : 1;
  }
  return 0;
}

bool is_newer(const std::string& a_version, const std::string& a_build, const std::string& b_version,
              const std::string& b_build) {
  int c = compare_versions(a_version, b_version);
  if (c != 0) return c < 0;
  return compare_versions(a_build, b_build) < 0;
}

bool platform_serves(const std::string& have, const std::string& want) {
  if (have == want) return true;
  return have == "macos-universal" && starts_with(want, "macos-");
}

std::string own_executable() {
#ifdef _WIN32
  std::wstring path(32768, L'\0');
  DWORD n = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
  if (!n || n >= path.size()) return "";
  path.resize(n);
  return to_generic(fs::path(path));
#elif defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string raw(size, '\0');
  if (_NSGetExecutablePath(raw.data(), &size) != 0) return "";
  raw.resize(std::char_traits<char>::length(raw.c_str()));
  // As started it may be relative or go through links: make it the file itself.
  char real[PATH_MAX];
  if (realpath(raw.c_str(), real)) return real;
  return raw;
#else
  std::error_code ec;
  auto p = fs::read_symlink("/proc/self/exe", ec);
  return ec ? "" : to_generic(p);
#endif
}

}  // namespace hs
