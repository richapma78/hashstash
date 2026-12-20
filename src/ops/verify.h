#pragma once
// Verification: the gate between committing and pushing. Checks the policy
// (tests linked, size limits) for changed definitions, renders the working
// namespace, runs the linked tests, and records the result against the
// namespace hash. A push only accepts verified namespaces.
//
// What is verified is what a commit by this agent takes (ops/scope.h): HEAD
// plus its own changes, or the named ones. Other agents' unfinished changes
// in the working state are not part of it.
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "ops/repo.h"

namespace hs {

// all = check every definition, not just those changed since HEAD.
// only = the changes a commit will name. whole_state = the working state as
// it is, whoever wrote it. state = a stored namespace to check instead of the
// working state, which is left alone (the hub checking a push it received).
nlohmann::json verify(Repo& repo, bool all = false, const std::vector<std::string>& only = {},
                      bool whole_state = false, const Hash& state = {}, const std::vector<std::string>* tests_only = nullptr);
// Runs exactly these test definitions on the state a commit by this agent
// takes (HEAD and its own changes) and records their results. Not a
// verification: nothing is said about the state as a whole. The report's
// tests_run has one {test, status, output} each.
nlohmann::json run_tests(Repo& repo, const std::vector<std::string>& tests);
// Where the state a commit by this agent takes now differs from the verified
// state "from" in nothing but its known failures and the environments its
// tests are flagged for (ops/known.h), the test
// results of that verification are judged by the new rules and kept as the
// verification of the new state: its report, with carried_from. Null where
// that does not hold (from was not verified, something else differs, or a
// test that run left out for its environment is for this machine now).
nlohmann::json carry_verification(Repo& repo, const Hash& from);
// "passed", "failed", or "" if never verified.
std::string verification_status(Repo& repo, const Hash& ns);

}  // namespace hs
