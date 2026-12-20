#include "ops/program.h"

#include <chrono>
#include <cstdio>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define popen _popen
#define pclose _pclose
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "core/diagnostics.h"
#include "ops/import_render.h"

namespace hs {

namespace {

// How much of a command's output a result keeps: its last part.
const size_t kKeepOutput = 16000;

// The lock on the build tree (.hs/build/run.lock), held until destroyed.
// alone = true is a build's hold: nobody else has the tree. alone = false is a
// running program's: other programs may run too, a build may not.
class BuildLock {
 public:
  BuildLock(const fs::path& dir, bool alone) {
    fs::create_directories(dir);
    fs::path path = dir / "run.lock";
#ifdef _WIN32
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot open the build lock");
    OVERLAPPED at{};
    if (!LockFileEx(handle_, alone ? LOCKFILE_EXCLUSIVE_LOCK : 0, 0, 1, 0, &at)) {
      CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
      throw std::runtime_error("cannot lock the build tree");
    }
#else
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd_ < 0) throw std::runtime_error("cannot open the build lock");
    while (::flock(fd_, alone ? LOCK_EX : LOCK_SH) != 0) {
      if (errno == EINTR) continue;
      ::close(fd_);
      fd_ = -1;
      throw std::runtime_error("cannot lock the build tree");
    }
#endif
  }
  ~BuildLock() {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) {
      OVERLAPPED at{};
      UnlockFileEx(handle_, 0, 1, 0, &at);
      CloseHandle(handle_);
    }
#else
    if (fd_ >= 0) {
      ::flock(fd_, LOCK_UN);
      ::close(fd_);
    }
#endif
  }
  BuildLock(const BuildLock&) = delete;
  BuildLock& operator=(const BuildLock&) = delete;

 private:
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

// Runs a shell command in dir and waits for it. Each line of its output
// (stdout and stderr together) goes to sink as it arrives; the result keeps
// the last kKeepOutput bytes.
RunResult run_streaming(const fs::path& dir, const std::string& command, const OutputSink& sink) {
#ifdef _WIN32
  // cmd /c strips one pair of outer quotes; wrap the whole line so inner quotes survive.
  std::string cmd = "\"cd /d " + shell_quote(dir.string()) + " && " + command + " 2>&1\"";
#else
  std::string cmd = "cd " + shell_quote(dir.string()) + " && " + command + " 2>&1";
#endif
  RunResult r;
  FILE* p = popen(cmd.c_str(), "r");
  if (!p) return r;
  char buf[4096];
  while (fgets(buf, sizeof buf, p)) {
    std::string_view piece(buf);
    if (sink) sink(piece);
    r.output.append(piece);
    if (r.output.size() > 2 * kKeepOutput) r.output.erase(0, r.output.size() - kKeepOutput);
  }
  if (r.output.size() > kKeepOutput) r.output = "..." + r.output.substr(r.output.size() - kKeepOutput);
  int status = pclose(p);
#ifdef _WIN32
  r.code = status;
#else
  r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
  return r;
}

// Runs the command in the tree and reports it: status, exit code, time, output.
nlohmann::json run_reported(const fs::path& tree, const std::string& command, const OutputSink& sink) {
  auto start = std::chrono::steady_clock::now();
  RunResult r = run_streaming(tree, command, sink);
  double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  return {{"status", r.code == 0 ? "passed" : "failed"},
          {"exit_code", r.code},
          {"seconds", seconds},
          {"output", r.output},
          {"tree", to_generic(tree)}};
}

}  // namespace

fs::path build_tree(const Repo& repo) { return repo.hs_dir() / "build" / "tree"; }

nlohmann::json build_project(Repo& repo, const Hash& ns, const OutputSink& sink) {
  const std::string command = repo.config().build_command;
  if (command.empty()) throw std::runtime_error("no build command: set command in [build] of .hs/config.toml");
  OperationLog audit(repo.hs_dir() / "logs", "build", {{"agent", repo.agent()}});
  BuildLock lock(repo.hs_dir() / "build", true);
  fs::path tree = build_tree(repo);
  RenderResult rendered = render_to(repo, tree, ns);
  nlohmann::json report = run_reported(tree, command, sink);
  report["written"] = rendered.written;
  report["deleted"] = rendered.deleted;
  audit.annotate({{"exit_code", report["exit_code"]}});
  if (report["status"] != "passed") audit.error("build failed");
  return report;
}

nlohmann::json run_named(Repo& repo, const std::string& name, const std::vector<std::string>& args,
                         const OutputSink& sink) {
  const auto& programs = repo.config().run_commands;
  auto found = programs.find(name);
  if (found == programs.end()) {
    std::string there;
    for (auto& [n, c] : programs) there += (there.empty() ? "" : ", ") + n;
    throw std::runtime_error("no program '" + name + "' in [run] of .hs/config.toml" +
                             (there.empty() ? " (it has none)" : " (it has: " + there + ")"));
  }
  fs::path tree = build_tree(repo);
  if (!fs::exists(tree)) throw std::runtime_error("nothing is built yet: run hs build first");
  std::string command = found->second;
  for (auto& a : args) command += " " + shell_quote(a);
  OperationLog audit(repo.hs_dir() / "logs", "run", {{"agent", repo.agent()}, {"program", name}});
  BuildLock lock(repo.hs_dir() / "build", false);
  nlohmann::json report = run_reported(tree, command, sink);
  report["command"] = command;
  audit.annotate({{"exit_code", report["exit_code"]}});
  if (report["status"] != "passed") audit.error("program returned a nonzero exit code");
  return report;
}

nlohmann::json run_programs(const Repo& repo) {
  nlohmann::json out = nlohmann::json::object();
  for (auto& [name, command] : repo.config().run_commands) out[name] = command;
  return out;
}

}  // namespace hs
