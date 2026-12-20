#pragma once
// Runs still owed: tests a push left out because of where it was made.
//
// A change has to pass the tests that are for the machine that verifies it
// (ops/known.h). The tests for other environments that the change called for
// are not performed there, and so nobody has run them against it. They are
// owed a run, in an environment they are for.
//
// The home of a project's shared work (the hub; without one, the store itself)
// keeps them: for each such test, the environments it is for, the push that
// last left it out, by whom and from what machine, and since when. A machine
// the test is for runs it in its next hs verify, once it has that push, and
// says what happened:
//
//   passed, on the shared code   the run is no longer owed (with changes of its own on top,
//                                once those are pushed: the push carries the result)
//   failed                       it stays, marked failed with the output, and
//                                the agent that pushed is told (hs inbox)
//
// A failure of a test that is only owed does not fail the verification of the
// agent that ran it: that agent did not make the change. If its own change
// reaches the test, the test is one of its own and counts as always.
// hs tests pending (MCP: hs_tests_pending) lists them by environment.
#include <nlohmann/json.hpp>
#include <string>

#include "core/store.h"
#include "ops/repo.h"

namespace hs {

// ---- the home's side: one call, {op, ...} ----------------------------------
//
//   pushed  {report, commit, agent}        a verified state was accepted: what its report says
//                                          was not performed is owed; what it ran is settled
//   ran     {results, commit, agent, machine}   tests run on the shared code, outside a push
//   list    {}                             {owed: [...]}
nlohmann::json owed_call(Store& s, const nlohmann::json& call);
bool owed_call_writes(const nlohmann::json& call);
// The list, for a page; never creates anything.
nlohmann::json owed_peek(Store& s);

// ---- the agent's side ------------------------------------------------------

// What is owed, or an empty list where the home keeps none (an older hub) or
// cannot be reached; available says which.
nlohmann::json owed_list(Repo& repo, bool* available = nullptr);
// Tells the home a verified state was accepted without a push (no hub).
void owed_pushed(Repo& repo, const nlohmann::json& report);
// Tells the home what owed tests did, run on the shared state at commit.
void owed_ran(Repo& repo, const nlohmann::json& results, const std::string& commit);
// Whether commit is in the history of this branch's head.
bool in_history(Repo& repo, const std::string& commit);
// For people and agents: {machine, available, environments: [{env, can_run_here, tests: [...]}],
// total, here, next}. here = how many this machine can run.
nlohmann::json pending_runs(Repo& repo);

}  // namespace hs
