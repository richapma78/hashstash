#pragma once
// Requirements: what a project was asked to do, kept as entries the code is
// built from.
//
// A person asks for something in a chat. The agent they talk to records the
// prompt as it was given and breaks it down into requirements. Each one is a
// piece of work a single agent can finish, and carries everything that agent
// needs, since it may never have seen the chat:
//   statement   what must be true when it is met
//   checks      how to tell: one or more things that can be tested, each
//               marked met with its evidence (a test that passes, an output)
//   brief       the work order: where the code is, what exists, what to add
//               or change, the limits, how to test it
//   difficulty  1 (one definition, nothing to decide) to 5 (architecture; the
//               most capable agent and a person's review), with the reason,
//               so work is handed to an agent that can do it
//   depends     requirements that must be in the shared branch first
//
// Serving. An agent asking for work (claim) gets the open requirement that
// goes first - highest priority, then oldest - among those whose
// dependencies have landed and whose difficulty it asked for. The requirement
// is then that agent's: nobody else is given it.
//
// Keeping it open. A claim lasts [requirements] claim_minutes (30) and is
// renewed by every sign of work under it: a lock taken, a change saved, a
// note on its scratch pad, a commit, or an explicit keep. Unlike a lock on
// code, which is never renewed because others wait for that code, a
// requirement spans many locks; what must not happen is that an agent that
// died holds it for good. A claim nobody kept open lapses: the requirement
// is open again and the next agent that asks is given it, with all that the
// one before left - the scratch pad, the commits made for it, the checks
// already met, and what it left uncommitted in the store.
//
// The scratch pad. Notes kept with the requirement, in order, by whoever
// worked on it: the plan, what was found, what is done, what is next. It is
// what makes the work resumable, so an agent writes there what it would need
// to be told if it started again with an empty context.
//
// The gate. With [requirements] require = "block", nothing changes the
// project unless the agent doing it holds a requirement open: a lock, a save,
// a move and a commit are refused without one, and a hub refuses a push that
// brings a commit not recorded under a requirement. "warn" lets the change
// through and says so on the commit. "off" (the default) only records.
// Every commit made while a requirement is held is recorded as a change of
// that requirement.
//
// Three pieces of work, each handed out on its own. A requirement is not
// implemented because the agent that built it says so:
//   build     the code is written and committed
//   tests     every check has tests in the store that prove it (written by
//             the builder or by anyone else, before or after the code)
//   evaluate  an agent that neither built it nor wrote its tests runs those
//             tests on the shared branch and judges every check: all pass and
//             it is implemented; otherwise it goes back to be built or tested
//             again, with what was found on the pad
// An agent asking for work is given a requirement and the piece of it that is
// next; the claim, the keeping open and the pad are the same for all three.
//
// States: open (some piece of work is waiting) -> claimed (an agent holds it
// for one piece) -> ... -> implemented, with the date, who built it, who
// wrote its tests, who evaluated it and the commit. It has landed when its
// commits are on the shared branch (a verified push accepted by the hub;
// without a hub, a passing verify): evaluation is served only then, so an
// implemented requirement has landed. blocked: it needs an answer from a
// person before anyone can go on. dropped: not wanted any more.
//
// Where they live: with the locks and work items (ops/coord.h). The hub when
// the project has one, otherwise this store. The settings that count are the
// ones there. A requirement that is claimed becomes the agent's work item, so
// its locks and requests show what they are for, and an access key issued for
// that work item (hub/access.h) lets a replacement agent carry on as it.
#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>
#include <vector>

#include "core/store.h"

namespace hs {

class Repo;
struct CommitResult;

// [requirements] of the settings where coordination lives.
struct ReqSettings {
  std::string require = "off";  // off | warn | block
  int claim_minutes = 30;       // how long a claim stays open without a sign of work
  std::string evaluator = "other";  // other: not an agent that built it or wrote its tests | any
};

// One thing that can be tested to tell the requirement is met.
struct ReqCheck {
  std::string text;      // what to observe: "hs req next returns REQ-2 only after REQ-1 landed"
  std::vector<std::string> tests;  // the test definitions that prove it
  bool met = false;      // the evaluator's verdict (time != 0: one was given)
  std::string evidence;  // what showed it: the tests that passed, or what failed
  std::string by;        // the evaluator
  long long time = 0;
  nlohmann::json to_json() const;
  static ReqCheck from_json(const nlohmann::json& j);
};

struct Requirement {
  std::string id;          // REQ-12
  long long prompt = 0;    // the prompt it came from (0: recorded without one)
  std::string title, statement, brief;
  std::vector<ReqCheck> checks;
  int difficulty = 0;      // 1..5
  std::string difficulty_why;
  std::string kind = "feature";  // feature | bug | chore: the kind of its work item
  int priority = -1;       // -1: the default for the kind
  std::vector<std::string> depends, scope;
  std::string status = "open";  // open | claimed | implemented | blocked | dropped
  std::string holder, last_holder;
  long long claimed = 0, expires = 0;
  int attempts = 0;        // times it was claimed
  std::string recorder;    // the agent that recorded it
  long long implemented = 0;
  std::string implemented_by, commit;
  long long landed = 0;    // when its commit reached the shared branch
  std::string question;    // blocked: what has to be answered
  long long created = 0, updated = 0;
  // Its pieces of work.
  std::string work;        // claimed: what the holder is doing - build | tests | evaluate
  long long built = 0;     // when the code was finished ("" / 0: to build)
  std::string built_by;
  long long tested = 0;    // when its tests were finished: every check has tests in the store
  std::string tests_by;
  std::string evaluated_by;
  int round = 1;           // evaluations it went through, counting the one to come
  long long since = 0;     // the last recorded change before this round: a build needs one made after it
  std::vector<std::string> workers;  // who built it or wrote its tests, ever: they do not evaluate it
  nlohmann::json run;      // the evaluator's run of its tests: {test: {status, time, output}}
  nlohmann::json stages_json() const;        // the fields above, as they are stored
  void read_stages(const nlohmann::json& j);
  // The piece of work an open requirement needs next: build | tests | evaluate.
  std::string next_work() const { return !built ? "build" : !tested ? "tests" : "evaluate"; }
  nlohmann::json to_json() const;
  static Requirement from_json(const nlohmann::json& j);
};

// How to write a requirement another agent can finish; the refusal of one
// that is too thin says this.
extern const char* const kRequirementGuide;
// What the numbers of difficulty mean.
extern const char* const kDifficultyScale;

// The requirements of a store, as the calls a hub serves: {op, ...}. One
// transaction each. The ops: policy, record, list, get, claim, keep, gate,
// note, tests, ran, check, change, done, reject, release, block, unblock,
// drop, reopen, amend, land, push_check. Reached through Coordination::requirements, so a
// client's calls go to its hub.
nlohmann::json requirements_call(Store& s, const ReqSettings& cfg, const nlohmann::json& q);
// The requirements as this store holds them, without changing anything (no
// lapsed claim is swept): for pages reading a snapshot. id "": all of them,
// as "list" gives them; otherwise that one, as "get" does. A store from
// before requirements has none ({"requirements": [], "absent": true}).
nlohmann::json requirements_peek(Store& s, const std::string& id = "");
// True for the ops that change something (a hub with access keys wants a key).
bool requirement_call_writes(const nlohmann::json& q);

// ---- for the agent a Repo acts as --------------------------------------------

// A change was refused because [requirements] require = "block" and the
// agent holds no requirement open. what() says how to get one.
struct RequirementNeeded : std::runtime_error {
  explicit RequirementNeeded(const std::string& message) : std::runtime_error(message) {}
};

// One call to where this project's requirements are kept. Fills in the agent.
// Says so plainly when the project's hub is older than requirements.
nlohmann::json requirements(Repo& repo, nlohmann::json q);

// What the gate found for the agent: the policy, and the requirement it holds
// open ("" for none). Holding one, its claim was renewed by asking.
struct ReqGate {
  std::string require = "off";
  std::string held;
  std::string work;  // what it holds it for: build | tests | evaluate
  long long expires = 0;
};
ReqGate requirement_gate(Repo& repo);
// The gate of every change: throws RequirementNeeded when the policy is
// "block" and the agent holds none. what: "lock mul", "save an update".
// Returns the requirement the change is made for ("" for none).
std::string require_requirement(Repo& repo, const std::string& what);
// What this process remembers of the gate is dropped (after a claim, a
// release; a test that changes the settings).
void forget_requirement_gate();

// Records a prompt and the requirements it was broken down into. items: an
// array of {title, statement, checks: [text | {text, test}], brief,
// difficulty, difficulty_why, kind, priority, depends, scope, id}. depends may
// name an item of the same call as "#<n>" (the n-th, from 1).
nlohmann::json record_requirements(Repo& repo, const std::string& prompt, const std::string& author,
                                   const std::string& source, const nlohmann::json& items);

// Claims a requirement for the agent - the one named, or with id "" the next
// one to be served - for the piece of work it needs next, and makes it the
// agent's work item. work: the kinds the agent takes (build, tests,
// evaluate; none given = all). The answer is the whole work order
// (requirement_view) with "work" and what to do next; {"none": true, "why":
// ...} when nothing can be served.
nlohmann::json claim_requirement(Repo& repo, const std::string& id, int min_difficulty = 0, int max_difficulty = 0,
                                 const std::vector<std::string>& work = {});

// Everything about one requirement: the prompt it came from, its checks, the
// scratch pad, the changes made for it, the state of what it depends on. With
// id "" the one the agent holds.
nlohmann::json requirement_view(Repo& repo, const std::string& id);

// The id the agent means: the one given, else the one it holds. Throws when
// it gave none and holds none.
std::string requirement_id(Repo& repo, const std::string& given);

// Building or writing its tests: these test definitions prove check n. They
// must be in the store. Replaces what the check named before.
nlohmann::json set_requirement_tests(Repo& repo, const std::string& id, int n, const std::vector<std::string>& tests);

// Evaluating: runs the tests of every check on the state this agent's commit
// would take (the shared branch, for an evaluator that changed nothing), and
// records what each did with the requirement. Renews the claim.
nlohmann::json run_requirement_tests(Repo& repo, const std::string& id);

// Evaluating: the verdict on check n. Passed is refused unless every test of
// the check passed in this evaluator's run; failed needs what was found.
nlohmann::json check_requirement(Repo& repo, const std::string& id, int n, bool met, const std::string& evidence);

// Finishes the piece of work the agent holds it for and gives the claim up.
// build: a commit was made for it (or no_change, with why). tests: every
// check has tests in the store. evaluate: every check passed - it is
// implemented, with the date, who built, tested and evaluated it, and the
// commit, and its work item is closed.
nlohmann::json finish_requirement(Repo& repo, const std::string& id, const std::string& summary, bool no_change);
// Evaluating: it does not pass. to: build | tests | both - what must be done
// again. findings go on the pad for whoever does it.
nlohmann::json reject_requirement(Repo& repo, const std::string& id, const std::string& to, const std::string& findings);
// Gives the claim up without finishing: the handoff note goes on the pad for
// whoever takes it next.
nlohmann::json release_requirement(Repo& repo, const std::string& id, const std::string& handoff, bool force = false);

// After a commit by an agent that holds a requirement: the commit is recorded
// as a change made for it. Returns the requirement's id ("" when none held).
std::string record_requirement_commit(Repo& repo, const CommitResult& c, const std::string& message);

// No hub: requirements whose commits are on this branch have landed once a
// verify passed. Returns how many.
int land_requirements(Repo& repo);

// Text for a person: one line, and the whole entry.
std::string describe_requirement(const nlohmann::json& r);
std::string requirement_text(const nlohmann::json& view);

}  // namespace hs
