#pragma once
#include <chrono>
#include <nlohmann/json.hpp>
#include "core/util.h"

namespace hs {
void log_event(const fs::path& directory, const std::string& event,
               const nlohmann::json& fields = nlohmann::json::object()) noexcept;
nlohmann::json recent_logs(const fs::path& directory, int limit = 50);
std::string current_trace_id();

class OperationLog {
 public:
  OperationLog(fs::path directory, std::string event,
               nlohmann::json fields = nlohmann::json::object(), std::string trace = "") noexcept;
  ~OperationLog() noexcept;
  OperationLog(const OperationLog&) = delete;
  OperationLog& operator=(const OperationLog&) = delete;
  void error(const std::string& message) noexcept;
  void annotate(const nlohmann::json& fields) noexcept;
  const fs::path& directory() const { return directory_; }
  const std::string& trace() const { return trace_; }
  const std::string& span() const { return span_; }
 private:
  fs::path directory_;
  std::string event_, trace_, span_;
  nlohmann::json fields_;
  std::chrono::steady_clock::time_point start_;
  OperationLog* previous_ = nullptr;
  int exceptions_ = 0;
  bool enabled_ = false, failed_ = false;
};
}
