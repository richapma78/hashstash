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
// This is for a test that should pass on this machine and does not. A test
// that is for another operating system, or needs something only some machines
// have, is flagged with its environments instead (below).
//
// hs verify (ops/verify.h) still runs these tests. One that fails where its
// rule applies is reported as a known failure and does not fail the
// verification; one that passes there is reported, so the rule gets taken
// off. Every other failing test fails the verification as before.
#include <nlohmann/json.hpp>
#include <set>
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

// ---- Environments: where a test should pass --------------------------------
//
// A test can be flagged with the environments it should pass in: operating
// systems (macos, windows, linux) and anything else a machine can have, by a
// name the project chooses ("private-data", "gpu"). A machine's environment
// is its operating system, which hashstash knows, plus the names declared in
// its own .hs/config.toml ([tests] environments).
//
// A flagged test must pass on a machine that runs one of the operating
// systems it names (any, if it names none) and has every other name it
// carries. Anywhere else hs verify does not run it and says so, test by test,
// with the reason: the report of a push from a Mac lists the Windows tests it
// could not perform. A test with no flag must pass everywhere, and no flag
// excuses a test on a machine it is for.
//
// The flags are one stored text file, hs-test-environments.txt, with a rule
// per line as for known failures: the most specific rule that matches a test
// (its own name before a glob, a longer glob before a shorter) is its flag.
inline constexpr const char* kTestEnvironmentsFile = "hs-test-environments.txt";

struct TestEnvironment {
  std::string test;    // a test's qualified name, or a glob
  std::string env;     // comma list: macos, windows, linux, and other names
  std::string reason;  // optional
  std::string by;
  std::string since;
  bool matches(const std::string& test_name) const;
  // Whether the test must pass on a machine with these environments.
  bool passes_in(const std::set<std::string>& machine) const;
  // Why not: "for windows; this machine is macos".
  std::string why_not(const std::set<std::string>& machine) const;
  nlohmann::json to_json() const;
};

// This machine's environments: its operating system and what its settings
// declare ([tests] environments; HS_TEST_ENV adds to them). Naming another
// operating system there is an error: that is not a setting.
std::set<std::string> machine_environments(const Config& config);
std::vector<TestEnvironment> parse_test_environments(const std::string& text);
std::string format_test_environments(const std::vector<TestEnvironment>& rules);
std::vector<TestEnvironment> test_environments(const Store& s, const Namespace& ns);
// The flag of a test: the most specific rule that matches it, if any.
const TestEnvironment* environment_of(const std::vector<TestEnvironment>& rules, const std::string& test);

// {machine: [...], file, rules: [{test, env, reason, by, since, here, tests}]}; here = whether such
// tests must pass on this machine.
nlohmann::json env_list(Repo& repo);
// Flags tests (names or globs) with the environments they should pass in.
// failing: instead, the tests that failed in the verification of the state as
// it is now, all of them or those the names match.
nlohmann::json env_set(Repo& repo, const std::vector<std::string>& tests, const std::string& env,
                       const std::string& reason = "", bool failing = false);
// Takes flags off, by their test text as listed: those tests must pass everywhere again.
nlohmann::json env_clear(Repo& repo, const std::vector<std::string>& tests);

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
