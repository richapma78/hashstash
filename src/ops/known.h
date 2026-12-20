#pragma once
// Tests known to fail, and why.
//
// A project that comes to hashstash with its tests already written usually has
// some that cannot pass where it is being worked on: they need another
// operating system, or files that are kept out of the store, or a service
// that is not there. Without a way to say so, such a project can never pass
// hs verify, and so can never be pushed.
//
// The project says so in one stored text file, hs-known-failures.txt, with one
// rule per line: a test (its name, or a glob), where it is known to fail
// (everywhere, or on some of macos, windows, linux), the reason, who recorded
// it and when. It is a file like any other: locked to change, committed,
// pushed, pulled, merged and shown in a commit's diff, so every clone and the
// hub read the same rules and a reviewer sees each one arrive.
//
// hs verify (ops/verify.h) still runs these tests. One that fails where its
// rule applies is reported as a known failure and does not fail the
// verification; one that passes there is reported, so the rule gets taken
// off. Every other failing test fails the verification as before.
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "core/model.h"
#include "ops/repo.h"

namespace hs {

inline constexpr const char* kKnownFailuresFile = "hs-known-failures.txt";

struct KnownFailure {
  std::string test;    // a test's qualified name, or a glob: * (not across /), ** (anything), ?
  std::string on;      // "" = everywhere; else a comma list of macos, windows, linux
  std::string reason;
  std::string by;      // who recorded it
  std::string since;   // the day, YYYY-MM-DD
  bool matches(const std::string& test_name) const;
  bool applies(const std::string& platform) const;
  nlohmann::json to_json() const;
};

// "macos", "windows" or "linux": where this program runs.
std::string host_platform();

// The file's text as rules, and back. A line that is not a rule is an error
// that names the line: a list nobody can read must not pass anything.
std::vector<KnownFailure> parse_known_failures(const std::string& text);
std::string format_known_failures(const std::vector<KnownFailure>& rules);
// The rules of a stored state (none if it has no such file).
std::vector<KnownFailure> known_failures(const Store& s, const Namespace& ns);
// The rule that makes this test a known failure on this platform, if any.
const KnownFailure* known_failure_of(const std::vector<KnownFailure>& rules, const std::string& test,
                                     const std::string& platform);

// {platform, file, rules: [{test, on, reason, by, since, applies_here, tests}]}; tests = how many test
// definitions of the working state the rule matches.
nlohmann::json known_list(Repo& repo);
// Records tests (names or globs; each must match a test definition) as known
// failures, with the reason. on: "" or a comma list of platforms.
nlohmann::json known_add(Repo& repo, const std::vector<std::string>& tests, const std::string& reason,
                         const std::string& on = "");
// The same for every test that failed in the verification of the state as it
// is now (run hs verify first). A file all of whose tests failed gets one
// rule, "<file>:*". only: just the failing tests these names or globs match,
// so tests that fail for different reasons are recorded with each their own.
nlohmann::json known_add_failing(Repo& repo, const std::string& reason, const std::string& on = "",
                                 const std::vector<std::string>& only = {});
// Takes rules off, by their test text as listed.
nlohmann::json known_remove(Repo& repo, const std::vector<std::string>& tests);
// Takes off, for this platform, every rule whose tests all passed in the
// verification of the state as it is now. A rule for everywhere stays for the
// other platforms.
nlohmann::json known_remove_passing(Repo& repo);

}  // namespace hs
