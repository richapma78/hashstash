#include "core/util.h"

#include <chrono>
#include <ctime>
#include <fstream>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define popen _popen
#define pclose _pclose
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#endif

#include "core/diagnostics.h"
namespace hs {

std::string shell_quote(const std::string& s) {
#ifdef _WIN32
  return "\"" + s + "\"";
#else
  std::string out = "'";
  for (char c : s) {
    if (c == '\'') out += "'\\''";
    else out += c;
  }
  return out + "'";
#endif
}

RunResult run_command(const fs::path& dir, const std::string& command) {
  OperationLog audit({},"process.run",{{"directory",to_generic(dir)}});
#ifdef _WIN32
  // cmd /c strips one pair of outer quotes; wrap the whole line so inner quotes survive.
  std::string cmd = "\"cd /d " + shell_quote(dir.string()) + " && " + command + " 2>&1\"";
#else
  std::string cmd = "cd " + shell_quote(dir.string()) + " && " + command + " 2>&1";
#endif
  RunResult r;
  FILE* p = popen(cmd.c_str(), "r");
  if (!p) { audit.error("could not start process"); return r; }
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, p)) > 0) r.output.append(buf, n);
  int status = pclose(p);
#ifdef _WIN32
  r.code = status;
#else
  r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
  audit.annotate({{"exit_code",r.code},{"output_bytes",r.output.size()}});
  if(r.code!=0)audit.error("process returned a nonzero exit code");
  return r;
}

#ifdef _WIN32
namespace {
std::wstring widen(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}
// One argument as CreateProcess's command line takes it.
std::string quote_arg(const std::string& a) {
  if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
  std::string q = "\"";
  size_t slashes = 0;
  for (char c : a) {
    if (c == '\\') {
      ++slashes;
    } else if (c == '"') {
      q.append(slashes + 1, '\\');
      slashes = 0;
    } else {
      slashes = 0;
    }
    q += c;
  }
  q.append(slashes, '\\');
  return q + "\"";
}
}  // namespace

RunResult run_program(const fs::path& dir, const std::vector<std::string>& argv, bool low_priority) {
  RunResult r;
  if (argv.empty()) return r;
  OperationLog audit({}, "process.run", {{"directory", to_generic(dir)}, {"program", argv[0]}});
  std::string line;
  for (auto& a : argv) line += (line.empty() ? "" : " ") + quote_arg(a);
  std::wstring cmd = widen(line), cwd = dir.wstring();
  SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &inherit, 0)) return r;
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
  // The child inherits these two handles and nothing else: not this process's
  // sockets, so a server it outlives does not keep its port.
  HANDLE pass[2] = {wr, nul};
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::string room(size, '\0');
  auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(room.data());
  bool listed = InitializeProcThreadAttributeList(attrs, 1, 0, &size) &&
                UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, sizeof pass, nullptr, nullptr);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof si;
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = nul;
  si.StartupInfo.hStdOutput = wr;
  si.StartupInfo.hStdError = wr;
  si.lpAttributeList = listed ? attrs : nullptr;
  PROCESS_INFORMATION pi{};
  DWORD flags = CREATE_NO_WINDOW | (listed ? EXTENDED_STARTUPINFO_PRESENT : 0) | (low_priority ? IDLE_PRIORITY_CLASS : 0);
  BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, dir.empty() ? nullptr : cwd.c_str(),
                           &si.StartupInfo, &pi);
  if (listed) DeleteProcThreadAttributeList(attrs);
  CloseHandle(wr);
  CloseHandle(nul);
  if (!ok) {
    CloseHandle(rd);
    audit.error("could not start process");
    return r;
  }
  char buf[4096];
  DWORD n = 0;
  while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) r.output.append(buf, n);
  CloseHandle(rd);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  r.code = (int)code;
  audit.annotate({{"exit_code", r.code}, {"output_bytes", r.output.size()}});
  if (r.code != 0) audit.error("process returned a nonzero exit code");
  return r;
}

bool spawn_detached(const std::vector<std::string>& argv, const fs::path& log) {
  if (argv.empty()) return false;
  std::string line;
  for (auto& a : argv) line += (line.empty() ? "" : " ") + quote_arg(a);
  std::wstring cmd = widen(line);
  SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
  HANDLE out = nul;
  if (!log.empty())
    out = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (out == INVALID_HANDLE_VALUE) out = nul;
  HANDLE pass[2] = {nul, out};
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::string room(size, '\0');
  auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(room.data());
  bool listed = InitializeProcThreadAttributeList(attrs, 1, 0, &size) &&
                UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, (out == nul ? 1 : 2) * sizeof(HANDLE), nullptr, nullptr);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof si;
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = nul;
  si.StartupInfo.hStdOutput = out;
  si.StartupInfo.hStdError = out;
  si.lpAttributeList = listed ? attrs : nullptr;
  PROCESS_INFORMATION pi{};
  // No console of its own and not in this one's group: closing this window does not end it.
  DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | (listed ? EXTENDED_STARTUPINFO_PRESENT : 0);
  BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo, &pi);
  if (listed) DeleteProcThreadAttributeList(attrs);
  if (out != nul) CloseHandle(out);
  CloseHandle(nul);
  if (!ok) return false;
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return true;
}

void lower_own_priority() {
  // Idle CPU class first: what this process starts (git) inherits it. Then
  // background mode, which lowers this process's disk and memory priority too.
  SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
  SetPriorityClass(GetCurrentProcess(), PROCESS_MODE_BACKGROUND_BEGIN);
}
#else
namespace {
// In a new process, between fork and exec: only what is safe there.
[[noreturn]] void exec_child(const std::vector<char*>& args, const char* dir, int in, int out, bool low_priority) {
  if (in >= 0) dup2(in, 0);
  if (out >= 0) dup2(out, 1), dup2(out, 2);
  // None of this process's other open files or sockets: a server this program
  // outlives must not keep its port open through it.
  long max_fd = sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
  for (int fd = 3; fd < (int)max_fd; ++fd) close(fd);
  if (dir && *dir && chdir(dir) != 0) _exit(126);
  if (low_priority) setpriority(PRIO_PROCESS, 0, 19);
  execvp(args[0], args.data());
  _exit(127);
}
}  // namespace

RunResult run_program(const fs::path& dir, const std::vector<std::string>& argv, bool low_priority) {
  RunResult r;
  if (argv.empty()) return r;
  OperationLog audit({}, "process.run", {{"directory", to_generic(dir)}, {"program", argv[0]}});
  std::vector<char*> args;
  for (auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);
  std::string cwd = dir.empty() ? std::string() : dir.string();
  int fds[2];
  if (pipe(fds) != 0) return r;
  int nul = open("/dev/null", O_RDONLY);
  pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]), close(fds[1]);
    if (nul >= 0) close(nul);
    audit.error("could not start process");
    return r;
  }
  if (pid == 0) exec_child(args, cwd.c_str(), nul, fds[1], low_priority);
  close(fds[1]);
  if (nul >= 0) close(nul);
  char buf[4096];
  ssize_t n;
  while ((n = read(fds[0], buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR))
    if (n > 0) r.output.append(buf, (size_t)n);
  close(fds[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  audit.annotate({{"exit_code", r.code}, {"output_bytes", r.output.size()}});
  if (r.code != 0) audit.error("process returned a nonzero exit code");
  return r;
}

bool spawn_detached(const std::vector<std::string>& argv, const fs::path& log) {
  if (argv.empty()) return false;
  std::vector<char*> args;
  for (auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);
  std::string log_path = log.empty() ? std::string("/dev/null") : log.string();
  // Twice removed, in a session of its own: it belongs to no terminal and is
  // not this program's child, so nothing waits for it and nothing ends it.
  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    setsid();
    pid_t again = fork();
    if (again != 0) _exit(again < 0 ? 1 : 0);
    int in = open("/dev/null", O_RDONLY);
    int out = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    exec_child(args, "", in, out, false);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

void lower_own_priority() {
  setpriority(PRIO_PROCESS, 0, 19);
}
#endif

static const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64_encode(std::string_view in) {
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    unsigned v = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8) | (unsigned char)in[i + 2];
    out += kB64[v >> 18];
    out += kB64[(v >> 12) & 63];
    out += kB64[(v >> 6) & 63];
    out += kB64[v & 63];
  }
  if (i < in.size()) {
    unsigned v = (unsigned char)in[i] << 16;
    if (i + 1 < in.size()) v |= (unsigned char)in[i + 1] << 8;
    out += kB64[v >> 18];
    out += kB64[(v >> 12) & 63];
    out += i + 1 < in.size() ? kB64[(v >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

std::string base64_decode(std::string_view in) {
  static int table[256];
  static bool init = [] {
    for (int& t : table) t = -1;
    for (int k = 0; k < 64; ++k) table[(unsigned char)kB64[k]] = k;
    return true;
  }();
  (void)init;
  std::string out;
  unsigned v = 0;
  int bits = 0;
  for (char c : in) {
    int d = table[(unsigned char)c];
    if (d < 0) continue;  // padding, whitespace
    v = (v << 6) | (unsigned)d;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += (char)((v >> bits) & 0xff);
    }
  }
  return out;
}

std::string read_file(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + to_generic(p));
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void write_file(const fs::path& p, std::string_view bytes) {
  if (p.has_parent_path()) fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  if (!out) throw std::runtime_error("cannot write " + to_generic(p));
  out.write(bytes.data(), (std::streamsize)bytes.size());
  if (!out) throw std::runtime_error("write failed: " + to_generic(p));
}

bool is_utf8(std::string_view s) {
  size_t i = 0, n = s.size();
  while (i < n) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) {
      if (c == 0) return false;  // NUL bytes: treat as binary
      ++i;
      continue;
    }
    int len = (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (!len || i + len > n) return false;
    unsigned cp = c & (0x7f >> len);
    for (int k = 1; k < len; ++k) {
      unsigned char d = (unsigned char)s[i + k];
      if ((d >> 6) != 2) return false;
      cp = (cp << 6) | (d & 0x3f);
    }
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
        cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
      return false;
    i += len;
  }
  return true;
}

long long now_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string format_time(long long t) {
  std::time_t tt = (std::time_t)t;
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &tt);
#else
  localtime_r(&tt, &tm);
#endif
  char buf[32];
  std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tm);
  return buf;
}

std::vector<std::string> split_lines(std::string_view s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    size_t eol = s.find('\n', i);
    size_t end = eol == std::string_view::npos ? s.size() : eol + 1;
    out.emplace_back(s.substr(i, end - i));
    i = end;
  }
  return out;
}

bool starts_with(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
bool ends_with(std::string_view s, std::string_view p) {
  return s.size() >= p.size() && s.substr(s.size() - p.size()) == p;
}

std::string trim(std::string_view s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string_view::npos) return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return std::string(s.substr(a, b - a + 1));
}

std::string to_generic(const fs::path& p) {
  auto u = p.generic_u8string();
  return std::string(u.begin(), u.end());
}

fs::path from_utf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

bool glob_match(std::string_view pat, std::string_view txt) {
  if (pat.empty()) return txt.empty();
  if (starts_with(pat, "**")) {
    std::string_view rest = pat.substr(2);
    if (starts_with(rest, "/") && glob_match(rest.substr(1), txt)) return true;  // zero folders
    for (size_t i = 0; i <= txt.size(); ++i)
      if (glob_match(rest, txt.substr(i))) return true;
    return false;
  }
  if (pat[0] == '*') {
    for (size_t i = 0; i <= txt.size(); ++i) {
      if (glob_match(pat.substr(1), txt.substr(i))) return true;
      if (i < txt.size() && txt[i] == '/') break;
    }
    return false;
  }
  if (txt.empty()) return false;
  if (pat[0] == '?' ? txt[0] == '/' : pat[0] != txt[0]) return false;
  return glob_match(pat.substr(1), txt.substr(1));
}

}  // namespace hs
