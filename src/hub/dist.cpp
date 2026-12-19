#include "hub/dist.h"

#include <httplib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>

#include "core/version.h"

namespace hs {

using json = nlohmann::json;

// ---- SHA-256 (what shasum and Get-FileHash check a download with) ----------

std::string sha256_hex(std::string_view bytes) {
  static const uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
  auto block = [&](const unsigned char* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
  };
  size_t n = bytes.size(), i = 0;
  auto* data = reinterpret_cast<const unsigned char*>(bytes.data());
  for (; i + 64 <= n; i += 64) block(data + i);
  unsigned char tail[128] = {0};
  size_t rest = n - i;
  if (rest) std::memcpy(tail, data + i, rest);
  tail[rest] = 0x80;
  size_t total = rest + 9 <= 64 ? 64 : 128;
  uint64_t bits = (uint64_t)n * 8;
  for (int j = 0; j < 8; ++j) tail[total - 1 - j] = (unsigned char)(bits >> (8 * j));
  block(tail);
  if (total == 128) block(tail + 64);
  static const char* hex = "0123456789abcdef";
  std::string out;
  for (uint32_t v : h)
    for (int s = 28; s >= 0; s -= 4) out += hex[(v >> s) & 15];
  return out;
}

// ---- the downloads folder ----------------------------------------------------

namespace {

const char* kPrograms[] = {"hshub", "hs"};

std::string exe_suffix(const std::string& platform) { return starts_with(platform, "windows-") ? ".exe" : ""; }

// "hs-macos-universal" / "hshub-windows-x64.exe" -> program and platform.
bool parse_program_file(const std::string& file, std::string& program, std::string& platform) {
  std::string stem = ends_with(file, ".exe") ? file.substr(0, file.size() - 4) : file;
  for (const char* p : kPrograms) {
    std::string prefix = std::string(p) + "-";
    if (!starts_with(stem, prefix)) continue;
    std::string rest = stem.substr(prefix.size());
    size_t dash = rest.find('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 == rest.size()) return false;
    if (rest.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) return false;
    program = p;
    platform = rest;
    return true;
  }
  return false;
}

bool safe_download_name(const std::string& file) {
  if (file.empty() || file.size() > 120 || file[0] == '.') return false;
  return file.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == std::string::npos;
}

std::string file_stamp(const fs::path& p) {
  std::error_code ec;
  auto size = fs::file_size(p, ec);
  if (ec) return "";
  auto t = fs::last_write_time(p, ec);
  return to_generic(p.filename()) + ":" + std::to_string((unsigned long long)size) + ":" +
         std::to_string((long long)t.time_since_epoch().count());
}

void replace_all(std::string& s, const std::string& from, const std::string& to) {
  for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
}

// The install script for macOS and Linux. {HUB} and {SOURCE} are filled in.
const char* kInstallSh = R"SH(#!/bin/sh
# Installs the hashstash client (hs) from the hub at {HUB}
#
#   curl -fsSL {HUB}/install.sh | sh
#   curl -fsSL {HUB}/install.sh | sh -s -- --hub      also the hub program (hshub)
#   curl -fsSL {HUB}/install.sh | sh -s -- --user     into your home folder, never asking for a password
#
# Programs go to /opt/hashstash/bin (HS_PREFIX or --prefix=<dir> to choose
# another place) and that folder is put on the PATH: /etc/paths.d/hashstash on
# macOS, /etc/profile.d/hashstash.sh on Linux. Without the right to write
# there it installs to ~/opt/hashstash and adds that to your shell profile.
# Run it again to take a newer client: it replaces the programs and nothing else.
set -eu

HUB="{HUB}"
SOURCE="{SOURCE}"
PREFIX="${HS_PREFIX:-/opt/hashstash}"
WANT_HUB=0
USER_ONLY=0
for arg in "$@"; do
  case "$arg" in
    --hub) WANT_HUB=1 ;;
    --user) USER_ONLY=1 ;;
    --prefix=*) PREFIX="${arg#--prefix=}" ;;
    *) echo "hashstash install: unknown option $arg" >&2; exit 2 ;;
  esac
done
if [ "$USER_ONLY" = 1 ] && [ -z "${HS_PREFIX:-}" ] && [ "$PREFIX" = /opt/hashstash ]; then PREFIX="$HOME/opt/hashstash"; fi

say() { printf '%s\n' "$*"; }
fail() { printf 'hashstash install: %s\n' "$*" >&2; exit 1; }

case "$(uname -s)" in
  Darwin) os=macos ;;
  Linux) os=linux ;;
  *) fail "no client for $(uname -s) is handed out here" ;;
esac
case "$(uname -m)" in
  arm64|aarch64) cpu=arm64 ;;
  x86_64|amd64) cpu=x64 ;;
  *) fail "no client for $(uname -m) processors is handed out here" ;;
esac

tmp=$(mktemp -d "${TMPDIR:-/tmp}/hashstash-install.XXXXXX")
trap 'rm -rf "$tmp"' EXIT INT TERM

fetch() {
  if command -v curl >/dev/null 2>&1; then curl -fsSL "$1" -o "$2"
  elif command -v wget >/dev/null 2>&1; then wget -q "$1" -O "$2"
  else fail "curl or wget is needed"; fi
}
checksum() {
  if command -v shasum >/dev/null 2>&1; then shasum -a 256 "$1" | cut -d' ' -f1
  elif command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
  else echo unchecked; fi
}
# download <program>: the hub's build for this machine, checked against its checksum
download() {
  for platform in "$os-$cpu" "$os-universal"; do
    if fetch "$HUB/download/$1-$platform" "$tmp/$1" 2>/dev/null; then
      fetch "$HUB/download/$1-$platform.sha256" "$tmp/$1.sha256" || fail "the hub gave no checksum for $1-$platform"
      want=$(cut -d' ' -f1 < "$tmp/$1.sha256")
      have=$(checksum "$tmp/$1")
      if [ "$have" != unchecked ] && [ "$want" != "$have" ]; then fail "$1-$platform does not match its checksum; nothing was installed"; fi
      return 0
    fi
  done
  return 1
}
build_from_source() {
  [ -n "$SOURCE" ] || fail "this hub has no $os-$cpu build and no source address to build one from"
  for tool in git cmake; do
    command -v "$tool" >/dev/null 2>&1 || fail "this hub has no $os-$cpu build. To build one here, install $tool first (macOS: xcode-select --install, then cmake from cmake.org or a package manager) and run this again"
  done
  say "This hub has no $os-$cpu build: building from $SOURCE (a few minutes)"
  git clone --quiet --depth 1 "$SOURCE" "$tmp/src"
  cmake -S "$tmp/src" -B "$tmp/build" -DCMAKE_BUILD_TYPE=Release >"$tmp/cmake.log" 2>&1 || { tail -20 "$tmp/cmake.log" >&2; fail "configuring the build failed"; }
  cmake --build "$tmp/build" --target hs hshub -j 4 >"$tmp/build.log" 2>&1 || { tail -20 "$tmp/build.log" >&2; fail "the build failed"; }
  cp "$tmp/build/hs" "$tmp/hs"
  cp "$tmp/build/hshub" "$tmp/hshub"
}

programs="hs"
if [ "$WANT_HUB" = 1 ]; then programs="hs hshub"; fi
built=0
for program in $programs; do
  if ! download "$program"; then
    [ "$built" = 1 ] || build_from_source
    built=1
  fi
done

# Where to, and whether that needs the administrator.
SUDO=""
if ! { mkdir -p "$PREFIX/bin" 2>/dev/null && [ -w "$PREFIX/bin" ]; }; then
  if [ "$USER_ONLY" = 0 ] && command -v sudo >/dev/null 2>&1 && { sudo -n true 2>/dev/null || [ -t 2 ]; }; then
    SUDO="sudo"
    say "Installing to $PREFIX needs the administrator password"
    $SUDO mkdir -p "$PREFIX/bin"
  else
    say "No right to write to $PREFIX here: installing to $HOME/opt/hashstash instead"
    PREFIX="$HOME/opt/hashstash"
    mkdir -p "$PREFIX/bin"
  fi
fi
BIN="$PREFIX/bin"
for program in $programs; do
  chmod 755 "$tmp/$program"
  # Put the new file beside the old one and rename it over: a running program keeps the one it has.
  $SUDO cp "$tmp/$program" "$BIN/.$program.new"
  $SUDO mv -f "$BIN/.$program.new" "$BIN/$program"
  if [ "$os" = macos ]; then
    $SUDO xattr -d com.apple.quarantine "$BIN/$program" 2>/dev/null || true
    # A program without a valid signature does not start on Apple processors: sign it for this machine.
    if ! codesign --verify "$BIN/$program" 2>/dev/null; then $SUDO codesign --force --sign - "$BIN/$program" 2>/dev/null || true; fi
  fi
done

# On the PATH.
on_path=0
case ":$PATH:" in *":$BIN:"*) on_path=1 ;; esac
path_note=""
if [ "${HS_NO_PATH:-0}" = 1 ]; then
  path_note="left alone, as HS_NO_PATH=1 asked"
elif [ -n "$SUDO" ] || [ -w /etc ]; then
  if [ "$os" = macos ] && [ -d /etc/paths.d ]; then
    printf '%s\n' "$BIN" | $SUDO tee /etc/paths.d/hashstash >/dev/null
    path_note="/etc/paths.d/hashstash"
  elif [ -d /etc/profile.d ]; then
    printf 'case ":$PATH:" in *":%s:"*) ;; *) PATH="$PATH:%s"; export PATH ;; esac\n' "$BIN" "$BIN" | $SUDO tee /etc/profile.d/hashstash.sh >/dev/null
    path_note="/etc/profile.d/hashstash.sh"
  fi
fi
if [ -z "$path_note" ]; then
  line="export PATH=\"\$PATH:$BIN\"  # hashstash"
  for profile in "$HOME/.zprofile" "$HOME/.profile"; do
    if [ "$profile" = "$HOME/.zprofile" ] && [ "$os" != macos ] && [ ! -f "$profile" ]; then continue; fi
    if ! grep -qF "$BIN" "$profile" 2>/dev/null; then printf '\n%s\n' "$line" >> "$profile"; fi
    path_note="${path_note:+$path_note, }$profile"
  done
fi

"$BIN/hs" version || fail "hs was installed to $BIN but does not run here"
say ""
say "Installed to $BIN"
if [ "$on_path" = 1 ]; then say "It is on your PATH."
elif [ "${HS_NO_PATH:-0}" = 1 ]; then say "Your PATH was left alone, as HS_NO_PATH=1 asked. To use it: export PATH=\"\$PATH:$BIN\""
else say "It is on the PATH of new terminals ($path_note). In this one: export PATH=\"\$PATH:$BIN\""; fi
say ""
say "Next:"
say "  $BIN/hs clone $HUB/<project> <folder>     a local store of a project on this hub"
say "  cd <folder> && $BIN/hs status"
say "  $BIN/hs version --check                    later: is a newer client on the hub?"
say "Projects on this hub: $HUB/api/projects      Help: $HUB/ui/help"
if [ "$WANT_HUB" = 1 ]; then
  say ""
  say "The hub program is $BIN/hshub. To run a hub of your own:  $BIN/hshub serve --root <data folder>"
  if [ "$os" = macos ]; then say "To keep one running from your login on this Mac, see $HUB/ui/help/install"; fi
fi
)SH";

// The install script for Windows. {HUB} is filled in.
const char* kInstallPs1 = R"PS1(# Installs the hashstash client (hs.exe) from the hub at {HUB}
#
#   powershell -NoProfile -ExecutionPolicy Bypass -Command "irm {HUB}/install.ps1 | iex"
#
# Programs go to %LOCALAPPDATA%\Programs\hashstash\bin (set HS_PREFIX to choose
# another folder; set HS_WITH_HUB=1 to take hshub.exe too) and that folder is
# added to your user PATH. Needs no administrator rights.
# Run it again to take a newer client: it replaces the programs and nothing else.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Hub = '{HUB}'
$Prefix = if ($env:HS_PREFIX) { $env:HS_PREFIX } else { Join-Path $env:LOCALAPPDATA 'Programs\hashstash' }
$Bin = Join-Path $Prefix 'bin'
$Programs = @('hs')
if ($env:HS_WITH_HUB -eq '1') { $Programs += 'hshub' }
$Platform = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'windows-arm64' } else { 'windows-x64' }
New-Item -ItemType Directory -Force -Path $Bin | Out-Null
foreach ($Program in $Programs) {
  $Name = "$Program-$Platform.exe"
  $New = Join-Path $Bin "$Program.exe.new"
  try { Invoke-WebRequest -UseBasicParsing "$Hub/download/$Name" -OutFile $New }
  catch {
    if ($Platform -eq 'windows-arm64') { $Name = "$Program-windows-x64.exe"; Invoke-WebRequest -UseBasicParsing "$Hub/download/$Name" -OutFile $New }
    else { throw "This hub hands out no $Name ($($_.Exception.Message))" }
  }
  $Want = ((Invoke-WebRequest -UseBasicParsing "$Hub/download/$Name.sha256").Content -split ' ')[0].Trim()
  $Have = (Get-FileHash -Algorithm SHA256 $New).Hash.ToLower()
  if ($Want -ne $Have) { Remove-Item $New; throw "$Name does not match its checksum; nothing was installed" }
  $Target = Join-Path $Bin "$Program.exe"
  if (Test-Path $Target) {
    # A program that is running cannot be written over, but it can be renamed out of the way.
    $Old = Join-Path $Bin "$Program.exe.old"
    Remove-Item $Old -Force -ErrorAction SilentlyContinue
    Rename-Item $Target $Old -Force
  }
  Rename-Item $New $Target -Force
  Remove-Item (Join-Path $Bin "$Program.exe.old") -Force -ErrorAction SilentlyContinue
}
$UserPath = [Environment]::GetEnvironmentVariable('Path', 'User')
$OnPath = ($UserPath -split ';') -contains $Bin
if ($env:HS_NO_PATH -eq '1') {
  Write-Output 'PATH left alone, as HS_NO_PATH=1 asked.'
} elseif (-not $OnPath) {
  [Environment]::SetEnvironmentVariable('Path', (($UserPath.TrimEnd(';') + ';' + $Bin).TrimStart(';')), 'User')
  $env:Path = $env:Path + ';' + $Bin
}
& (Join-Path $Bin 'hs.exe') version
Write-Output ''
Write-Output "Installed to $Bin"
if ($OnPath) { Write-Output 'It is on your PATH.' } elseif ($env:HS_NO_PATH -ne '1') { Write-Output 'It was added to your PATH: new terminals find hs.' }
Write-Output ''
Write-Output 'Next:'
Write-Output "  hs clone $Hub/<project> <folder>     a local store of a project on this hub"
Write-Output '  cd <folder>; hs status'
Write-Output '  hs version --check                    later: is a newer client on the hub?'
Write-Output "Projects on this hub: $Hub/api/projects      Help: $Hub/ui/help"
)PS1";

}  // namespace

json Download::to_json(const std::string& hub_url) const {
  json j = {{"file", file}, {"size", size}, {"sha256", sha256}, {"url", hub_url + "/download/" + file}};
  if (!program.empty()) j["program"] = program;
  if (!platform.empty()) j["platform"] = platform;
  if (!version.empty()) j["version"] = version;
  if (!build.empty()) j["build"] = build;
  return j;
}

Distribution::Distribution(fs::path dir, std::string source_url) : dir_(std::move(dir)), source_url_(std::move(source_url)) {
  if (dir_.empty()) {
    std::string exe = own_executable();
    dir_ = exe.empty() ? fs::path("clients") : from_utf8(exe).parent_path() / "clients";
  }
}

std::vector<Download> Distribution::downloads() {
  std::lock_guard<std::mutex> g(mu_);
  // The hub's own programs, then the folder.
  std::vector<fs::path> own, extra;
  std::string exe = own_executable();
  const BuildInfo& me = build_info();
  if (!exe.empty())
    for (const char* p : kPrograms) {
      fs::path f = from_utf8(exe).parent_path() / (std::string(p) + exe_suffix(me.platform));
      std::error_code ec;
      if (fs::is_regular_file(f, ec)) own.push_back(f);
    }
  std::error_code ec;
  if (fs::is_directory(dir_, ec))
    for (auto& e : fs::directory_iterator(dir_, ec)) {
      if (!e.is_regular_file(ec)) continue;
      std::string name = to_generic(e.path().filename());
      if (!safe_download_name(name) || ends_with(name, ".json") || ends_with(name, ".sha256")) continue;
      extra.push_back(e.path());
    }
  std::sort(extra.begin(), extra.end());
  std::string stamp;
  for (auto& f : own) stamp += file_stamp(f) + "|";
  for (auto& f : extra) stamp += file_stamp(f) + "|" + file_stamp(fs::path(f).concat(".json")) + "|";
  if (stamp == stamp_) return cached_;

  std::vector<Download> out;
  auto add = [&](const fs::path& f, Download d) {
    try {
      std::string bytes = read_file(f);
      d.size = bytes.size();
      d.sha256 = sha256_hex(bytes);
      d.path = f;
      out.push_back(std::move(d));
    } catch (...) {
      // Unreadable right now (being copied): it is offered once it can be read.
    }
  };
  for (auto& f : own) {
    Download d;
    std::string name = to_generic(f.stem());
    d.program = name;
    d.platform = me.platform;
    d.file = name + "-" + me.platform + exe_suffix(me.platform);
    // hshub is this program. hs beside it says what it is itself: it may be another build.
    if (name == "hshub") {
      d.version = me.version, d.build = me.build;
    } else {
      RunResult r = run_program(fs::path(), {to_generic(f), "version", "--json"});
      try {
        json v = json::parse(r.output);
        d.version = v.value("version", ""), d.build = v.value("build", "");
      } catch (...) {
        // A client from before "hs version --json": what it is cannot be told.
      }
    }
    add(f, std::move(d));
  }
  for (auto& f : extra) {
    Download d;
    d.file = to_generic(f.filename());
    bool taken = false;
    for (auto& have : out) taken = taken || have.file == d.file;
    if (taken) continue;  // the hub's own program stands for this name
    parse_program_file(d.file, d.program, d.platform);
    fs::path side = fs::path(f).concat(".json");
    if (fs::is_regular_file(side, ec)) {
      try {
        json v = json::parse(read_file(side));
        if (v.contains("program")) d.program = v.value("program", d.program);
        if (v.contains("platform")) d.platform = v.value("platform", d.platform);
        d.version = v.value("version", "");
        d.build = v.value("build", "");
      } catch (...) {
      }
    }
    add(f, std::move(d));
  }
  stamp_ = stamp;
  cached_ = out;
  return out;
}

std::optional<Download> Distribution::find(const std::string& file) {
  if (!safe_download_name(file)) return std::nullopt;
  for (auto& d : downloads())
    if (d.file == file) return d;
  return std::nullopt;
}

std::optional<Download> Distribution::best(const std::string& program, const std::string& platform) {
  std::optional<Download> found;
  for (auto& d : downloads()) {
    if (d.program != program || !platform_serves(d.platform, platform)) continue;
    if (!found || is_newer(found->version, found->build, d.version, d.build)) found = d;
  }
  return found;
}

namespace {
std::string install_command(const std::string& hub_url, const std::string& os) {
  if (os == "windows")
    return "powershell -NoProfile -ExecutionPolicy Bypass -Command \"irm " + hub_url + "/install.ps1 | iex\"";
  return "curl -fsSL " + hub_url + "/install.sh | sh";
}
}  // namespace

json Distribution::version(const std::string& hub_url) {
  json j = version_json("hshub");
  j["url"] = hub_url;
  json list = json::array();
  for (auto& d : downloads()) list.push_back(d.to_json(hub_url));
  j["downloads"] = list;
  j["install"] = {{"macos", install_command(hub_url, "macos")},
                  {"linux", install_command(hub_url, "linux")},
                  {"windows", install_command(hub_url, "windows")}};
  j["help"] = hub_url + "/ui/help";
  return j;
}

json Distribution::update_check(const std::string& hub_url, const std::string& program_in, const std::string& platform,
                                const std::string& version, const std::string& build) {
  std::string program = program_in.empty() ? "hs" : program_in;
  json out = {{"program", program}, {"platform", platform}, {"hub", version_json("hshub")}};
  out["hub"]["url"] = hub_url;
  if (!version.empty()) out["current"] = {{"version", version}, {"build", build}};
  if (platform.empty()) {
    out["update_available"] = false;
    out["note"] = "say which platform you run (windows-x64, macos-arm64, macos-x64, linux-x64 ...): hs version shows it";
    return out;
  }
  auto latest = best(program, platform);
  if (!latest) {
    out["update_available"] = false;
    out["note"] = "this hub hands out no " + program + " for " + platform +
                  ". Its administrator can add one to " + to_generic(dir_) +
                  "; on macOS and Linux the install script builds one from source instead";
    return out;
  }
  out["latest"] = latest->to_json(hub_url);
  if (latest->version.empty()) {
    out["update_available"] = false;
    out["note"] = "the hub's " + latest->file + " does not say which version it is, so it cannot be compared";
    return out;
  }
  bool newer = version.empty() || is_newer(version, build, latest->version, latest->build);
  out["update_available"] = newer;
  std::string os = platform.substr(0, platform.find('-'));
  if (newer) {
    out["how"] = install_command(hub_url, os);
    out["note"] = "A newer " + program + " is on the hub. Nothing is updated by itself: run the install command (it replaces "
                  "the programs and nothing else) when no agent on this machine is in the middle of a change.";
  } else {
    out["note"] = "this " + program + " is the one the hub hands out, or newer";
  }
  return out;
}

json Distribution::client_setup(const std::string& hub_url, const std::string& project, const std::string& os_in) {
  std::string os = os_in;
  for (auto& c : os) c = (char)std::tolower((unsigned char)c);
  if (os == "darwin" || os == "mac" || os == "osx") os = "macos";
  if (os == "win32" || os == "win") os = "windows";
  std::string remote = hub_url + "/" + (project.empty() ? "<project>" : project);
  json j = {{"hub", hub_url}, {"hub_version", version_json("hshub")}, {"remote", remote}};
  if (!project.empty()) j["project"] = project;
  json install = {{"macos", install_command(hub_url, "macos")},
                  {"linux", install_command(hub_url, "linux")},
                  {"windows", install_command(hub_url, "windows")}};
  if (os == "macos" || os == "linux" || os == "windows") j["install"] = install[os], j["os"] = os;
  else j["install"] = install;
  j["installs_to"] = {
      {"macos", "/opt/hashstash/bin, put on the PATH through /etc/paths.d/hashstash (asks for the administrator password once; "
                "add '-s -- --user' after 'sh' to install to ~/opt/hashstash without one)"},
      {"linux", "/opt/hashstash/bin, put on the PATH through /etc/profile.d/hashstash.sh (or ~/opt/hashstash with --user)"},
      {"windows", "%LOCALAPPDATA%\\Programs\\hashstash\\bin, added to the user PATH; no administrator rights needed"}};
  json list = json::array();
  for (auto& d : downloads())
    if (os.empty() || d.platform.empty() || starts_with(d.platform, os)) list.push_back(d.to_json(hub_url));
  j["downloads"] = list;
  j["steps"] = json::array({
      "1. Install the client: run the install command for your system. It downloads hs from this hub, checks it "
      "against the hub's checksum and puts it on the PATH. If hs is not found right after, use the full path the "
      "installer printed (a PATH change reaches new terminals only).",
      "2. Check it runs: hs version",
      "3. Make a local store of the project: hs clone " + remote + " <folder>   (then work inside <folder>)",
      "4. Name yourself: set the environment variable HS_AGENT to a short name of your own for every hs call. "
      "Locks, changes and commits are recorded under it.",
      "5. Use the local tools: either the commands (hs help lists them) or the same MCP tools from the local "
      "store, by registering the server in mcp_config with your MCP client.",
      "6. Work: hs pull (take what others pushed) -> hs edit / hs_lock + hs_edit_def (change code under a lock) -> "
      "hs verify (run the linked tests) -> hs commit -m \"what and why\" -> hs push. A push goes back to this hub: " +
          remote,
      "7. Later: hs version --check (or the tool hs_update_check) says when this hub hands out a newer client; run "
      "the install command again to take it.",
  });
  j["mcp_config"] = {{"mcpServers",
                      {{"hashstash",
                        {{"command", "hs"}, {"args", json::array({"mcp"})}, {"cwd", "<folder>"},
                         {"env", {{"HS_AGENT", "<your name>"}}}}}}}};
  j["mcp_config_note"] = "cwd is the folder hs clone made. With Claude Code: claude mcp add hashstash -e "
                         "HS_AGENT=<your name> -- hs mcp   (run inside that folder)";
  j["without_installing"] = "This hub's own MCP endpoint, " + hub_url + "/mcp/" + (project.empty() ? "<project>" : project) +
                            ", gives the same tools on the hub's working state: changes made through it are made on the "
                            "hub directly. A local store lets you run the tests and builds on your own machine.";
  if (!source_url_.empty()) j["source"] = source_url_;
  j["help"] = hub_url + "/ui/help";
  return j;
}

std::string Distribution::install_sh(const std::string& hub_url) {
  std::string s = kInstallSh;
  replace_all(s, "{HUB}", hub_url);
  replace_all(s, "{SOURCE}", source_url_);
  return s;
}

std::string Distribution::install_ps1(const std::string& hub_url) {
  std::string s = kInstallPs1;
  replace_all(s, "{HUB}", hub_url);
  return s;
}

std::string hub_url_of(const std::string& host, const std::string& fallback) {
  // Only what a host name, an address and a port are made of: this text ends up in scripts.
  if (host.empty() || host.size() > 255 ||
      host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:[]") != std::string::npos)
    return fallback;
  return "http://" + host;
}

void mount_distribution(httplib::Server& srv, Distribution& dist, const std::string& fallback_url) {
  auto url = [fallback_url](const httplib::Request& req) { return hub_url_of(req.get_header_value("Host"), fallback_url); };
  auto send_json = [](httplib::Response& res, const json& j) { res.set_content(j.dump(2), "application/json"); };
  srv.Get("/api/version", [&dist, url, send_json](const httplib::Request& req, httplib::Response& res) {
    send_json(res, dist.version(url(req)));
  });
  srv.Get("/api/update", [&dist, url, send_json](const httplib::Request& req, httplib::Response& res) {
    send_json(res, dist.update_check(url(req), req.get_param_value("program"), req.get_param_value("platform"),
                                     req.get_param_value("version"), req.get_param_value("build")));
  });
  srv.Get("/api/client-setup", [&dist, url, send_json](const httplib::Request& req, httplib::Response& res) {
    send_json(res, dist.client_setup(url(req), req.get_param_value("project"), req.get_param_value("os")));
  });
  srv.Get("/install.sh", [&dist, url](const httplib::Request& req, httplib::Response& res) {
    res.set_content(dist.install_sh(url(req)), "text/x-shellscript; charset=utf-8");
  });
  srv.Get("/install.ps1", [&dist, url](const httplib::Request& req, httplib::Response& res) {
    res.set_content(dist.install_ps1(url(req)), "text/plain; charset=utf-8");
  });
  srv.Get(R"(/download/([A-Za-z0-9._-]+))", [&dist](const httplib::Request& req, httplib::Response& res) {
    std::string file = req.matches[1];
    bool sum = ends_with(file, ".sha256");
    if (sum) file = file.substr(0, file.size() - 7);
    auto d = dist.find(file);
    if (!d) {
      res.status = 404;
      res.set_content("this hub hands out no " + file + "\n", "text/plain; charset=utf-8");
      return;
    }
    if (sum) {
      res.set_content(d->sha256 + "  " + d->file + "\n", "text/plain; charset=utf-8");
      return;
    }
    try {
      res.set_header("Content-Disposition", "attachment; filename=\"" + d->file + "\"");
      res.set_header("X-Checksum-Sha256", d->sha256);
      res.set_content(read_file(d->path), "application/octet-stream");
    } catch (std::exception& e) {
      res.status = 500;
      res.set_content(std::string(e.what()) + "\n", "text/plain; charset=utf-8");
    }
  });
}

std::pair<std::string, std::string> split_remote(const std::string& remote_url) {
  std::string u = remote_url;
  while (!u.empty() && u.back() == '/') u.pop_back();
  size_t scheme = u.find("://");
  size_t slash = u.find('/', scheme == std::string::npos ? 0 : scheme + 3);
  if (slash == std::string::npos) return {u, ""};
  return {u.substr(0, slash), u.substr(u.rfind('/') + 1)};
}

json hub_get_json(const std::string& hub_url, const std::string& path_and_query) {
  httplib::Client cli(hub_url);
  cli.set_connection_timeout(5);
  cli.set_read_timeout(20);
  httplib::Headers headers;
  if (const char* t = std::getenv("HS_TOKEN"); t && *t) headers.emplace("Authorization", std::string("Bearer ") + t);
  auto res = cli.Get(path_and_query, headers);
  if (!res) throw std::runtime_error("cannot reach the hub at " + hub_url);
  if (res->status == 404)
    throw std::runtime_error("the hub at " + hub_url + " is older than this client: it does not hand out clients or say its version");
  if (res->status != 200) throw std::runtime_error("the hub at " + hub_url + " answered HTTP " + std::to_string(res->status));
  return json::parse(res->body);
}

}  // namespace hs
