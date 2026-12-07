#pragma once
#include <nlohmann/json.hpp>
#include "ops/repo.h"

namespace hs {
nlohmann::json editor_files(Repo& repo, const std::string& prefix = "");
nlohmann::json editor_document(Repo& repo, const std::string& file, const std::string& ref = "work");
nlohmann::json checkout_queues(Repo& repo, const std::string& target = "");
nlohmann::json editor_checkout(Repo& repo, const std::string& file, const std::string& target,
                               const std::string& action);
nlohmann::json editor_save(Repo& repo, const std::string& file, const std::string& target,
                           const std::string& base, const std::string& code, const std::string& reason);
nlohmann::json put_blob_text(Repo& repo, const std::string& file, const std::string& base,
                            const std::string& code, const std::string& reason);
nlohmann::json import_file_payload(Repo& repo, const std::string& file, const std::string& base,
                                  const std::string& content, const std::string& encoding,
                                  const std::string& reason);
nlohmann::json import_files_payload(Repo& repo, const nlohmann::json& files, const std::string& reason);
}
