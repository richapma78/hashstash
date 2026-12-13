#pragma once
#include <nlohmann/json.hpp>
#include "ops/repo.h"

namespace hs {
nlohmann::json editor_files(Repo& repo, const std::string& prefix = "");
nlohmann::json editor_document(Repo& repo, const std::string& file, const std::string& ref = "work");
nlohmann::json checkout_queues(Repo& repo, const std::string& target = "");
// action acquire: locks the region and returns the lock's key, how long it
// lasts, and the region's text as it is now (what a save must be based on).
// queue: joins the queue for a region someone else holds; the answer carries
// the place in it and how long to wait. release: lets the lock go.
nlohmann::json editor_checkout(Repo& repo, const std::string& file, const std::string& target,
                               const std::string& action);
// Writes under a lock (ops/locks.h): key is the key of the agent's lock on the
// region and original the region's text the change was based on; base, when
// given, is its hash too. Refused (WriteRefused) if either no longer holds.
nlohmann::json editor_save(Repo& repo, const std::string& file, const std::string& target,
                           const std::string& key, const std::string& original, const std::string& code,
                           const std::string& reason, const std::string& base = "");
// A new file needs no key and an empty original (the answer carries the key of
// the lock its creator gets); changing one needs the key of the agent's lock
// on "file:<path>" and the file's text as it was read.
nlohmann::json put_blob_text(Repo& repo, const std::string& file, const std::string& key,
                            const std::string& original, const std::string& code, const std::string& reason);
nlohmann::json import_file_payload(Repo& repo, const std::string& file, const std::string& base,
                                  const std::string& content, const std::string& encoding,
                                  const std::string& reason);
nlohmann::json import_files_payload(Repo& repo, const nlohmann::json& files, const std::string& reason);
}
