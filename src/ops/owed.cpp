#include "ops/owed.h"

#include <sqlite3.h>

#include <map>
#include <set>
#include <unordered_set>

#include "core/model.h"
#include "core/util.h"
#include "ops/coord.h"
#include "ops/known.h"
#include "ops/work.h"

namespace hs {

using nlohmann::json;

namespace {

const char* const kCols =
    "test, env, status, since, commit_hash, agent, machine, pushes, run_time, run_agent, run_machine, run_commit, output";

json read_row(Stmt& st) {
  json j = {{"test", st.text(0)}, {"env", st.text(1)}, {"status", st.text(2)}, {"since", st.integer(3)},
            {"since_on", format_time(st.integer(3))}, {"commit", st.text(4)}, {"by", st.text(5)},
            {"from", st.text(6)}, {"pushes", st.integer(7)}};
  if (st.integer(8)) {
    j["run"] = {{"time", st.integer(8)}, {"on", format_time(st.integer(8))}, {"by", st.text(9)},
                {"machine", st.text(10)}, {"commit", st.text(11)}, {"output", st.text(12)}};
  }
  return j;
}

std::string joined(const json& names) {
  std::string out;
  if (names.is_array())
    for (auto& n : names) out += (out.empty() ? "" : ",") + n.get<std::string>();
  else if (names.is_string()) out = names.get<std::string>();
  return out;
}

class Ledger {
 public:
  explicit Ledger(Store& s) : s_(s) {}

  json list() {
    json out = json::array();
    Stmt st(s_.db(), (std::string("SELECT ") + kCols + " FROM test_owed ORDER BY env, test").c_str());
    while (st.step()) out.push_back(read_row(st));
    return {{"owed", out}};
  }

  // A test was left out by an accepted push: owed from now, or still.
  void owe(const std::string& test, const std::string& env, const std::string& commit, const std::string& agent,
           const std::string& machine) {
    Stmt st(s_.db(),
            "INSERT INTO test_owed(test, env, status, since, commit_hash, agent, machine, pushes) "
            "VALUES (?, ?, 'pending', ?, ?, ?, ?, 1) "
            "ON CONFLICT(test) DO UPDATE SET env = excluded.env, status = 'pending', commit_hash = excluded.commit_hash, "
            "agent = excluded.agent, machine = excluded.machine, pushes = pushes + 1, run_time = 0, run_agent = '', "
            "run_machine = '', run_commit = '', output = ''");
    st.bind(1, test).bind(2, env).bind(3, now_seconds()).bind(4, commit).bind(5, agent).bind(6, machine).run();
  }

  bool settle(const std::string& test) {
    Stmt st(s_.db(), "DELETE FROM test_owed WHERE test = ?");
    st.bind(1, test).run();
    return sqlite3_changes(s_.db()) > 0;
  }

  // It was run where it is for, and failed: whoever pushed is told, once.
  bool fail(const std::string& test, const std::string& output, const std::string& commit, const std::string& agent,
            const std::string& machine) {
    std::string status, pusher, env, left_out;
    {
      Stmt st(s_.db(), "SELECT status, agent, env, commit_hash FROM test_owed WHERE test = ?");
      st.bind(1, test);
      if (!st.step()) return false;
      status = st.text(0), pusher = st.text(1), env = st.text(2), left_out = st.text(3);
    }
    Stmt up(s_.db(), "UPDATE test_owed SET status = 'failed', run_time = ?, run_agent = ?, run_machine = ?, run_commit = ?, "
                     "output = ? WHERE test = ?");
    up.bind(1, now_seconds()).bind(2, agent).bind(3, machine).bind(4, commit).bind(5, output.substr(0, 4000)).bind(6, test).run();
    if (status != "failed" && !pusher.empty() && pusher != agent) {
      json data = {{"test", test}, {"env", env}, {"machine", machine}, {"by", agent}, {"commit", left_out},
                   {"output", output.substr(0, 600)}};
      Stmt ev(s_.db(), "INSERT INTO event(agent, work, kind, data, time) VALUES (?, ?, ?, ?, ?)");
      ev.bind(1, pusher).bind(2, std::string()).bind(3, "test_failed_elsewhere").bind(4, data.dump()).bind(5, now_seconds()).run();
    }
    return true;
  }

  // What tests did where they are for: {test, status, output}.
  json results(const json& list, const std::string& commit, const std::string& agent, const std::string& machine) {
    int settled = 0, failed = 0;
    for (auto& r : list) {
      std::string test = r.value("test", ""), status = r.value("status", "");
      if (status == "passed" || status == "gone" || r.contains("known")) settled += settle(test);
      else if (status == "failed") failed += fail(test, r.value("output", ""), commit, agent, machine);
    }
    return {{"settled", settled}, {"failed", failed}};
  }

  json call(const json& q) {
    std::string op = q.value("op", "");
    if (op == "list") return list();
    json out;
    s_.transaction([&] {
      if (op == "pushed") {
        json report = q.value("report", json::object());
        std::string commit = q.value("commit", ""), agent = q.value("agent", ""),
                    machine = joined(report.value("environment", json::array()));
        // What it ran is run; a test of its own that failed did not get here, so a failure among them was only owed.
        out = results(report.value("tests_run", json::array()), commit, agent, machine);
        int owed = 0;
        for (auto& e : report.value("other_environments", json::array())) {
          owe(e.value("name", ""), e.value("env", ""), commit, agent, machine);
          ++owed;
        }
        out["owed"] = owed;
      } else if (op == "ran") {
        out = results(q.value("results", json::array()), q.value("commit", ""), q.value("agent", ""), joined(q.value("machine", json())));
      } else {
        throw std::runtime_error("unknown owed op: " + op);
      }
    });
    return out;
  }

 private:
  Store& s_;
};

bool unavailable(const std::exception& e) {
  return std::string(e.what()).find("unknown coordination call") != std::string::npos;
}

}  // namespace

json owed_call(Store& s, const json& call) { return Ledger(s).call(call); }

bool owed_call_writes(const json& call) { return call.value("op", "") != "list"; }

json owed_peek(Store& s) {
  {
    Stmt st(s.db(), "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'test_owed'");
    if (!st.step()) return {{"owed", json::array()}, {"absent", true}};
  }
  return Ledger(s).list();
}

json owed_list(Repo& repo, bool* available) {
  if (available) *available = true;
  try {
    return coordination(repo)->owed({{"op", "list"}})["owed"];
  } catch (std::exception&) {
    // A hub from before these, or one that cannot be reached: nothing is known to be owed.
    if (available) *available = false;
    return json::array();
  }
}

void owed_pushed(Repo& repo, const json& report) {
  auto head = repo.head_commit();
  try {
    coordination(repo)->owed({{"op", "pushed"}, {"report", report}, {"commit", head ? *head : std::string()}, {"agent", repo.agent()}});
  } catch (std::exception& e) {
    if (!unavailable(e)) throw;
  }
}

void owed_ran(Repo& repo, const json& results, const std::string& commit) {
  if (results.empty()) return;
  coordination(repo)->owed({{"op", "ran"}, {"results", results}, {"commit", commit}, {"agent", repo.agent()},
                            {"machine", machine_environments(repo.config())}});
}

bool in_history(Repo& repo, const std::string& commit) {
  auto head = repo.head_commit();
  if (!head || commit.empty()) return false;
  Store& s = repo.store();
  std::unordered_set<Hash> seen;
  std::vector<Hash> todo{*head};
  while (!todo.empty()) {
    Hash h = todo.back();
    todo.pop_back();
    if (h == commit) return true;
    if (!seen.insert(h).second || !s.has(h)) continue;
    for (auto& p : load_commit(s, h).parents) todo.push_back(p);
  }
  return false;
}

json pending_runs(Repo& repo) {
  bool available = true;
  json owed = owed_list(repo, &available);
  auto machine = machine_environments(repo.config());
  auto rules = test_environments(repo.store(), repo.work_ns());
  std::map<std::string, json> by_env;
  std::map<std::string, bool> has;  // by commit: whether this store's branch has that push
  int here = 0, need_pull = 0, failed = 0;
  for (auto& o : owed) {
    std::string test = o.value("test", ""), env = o.value("env", "");
    // Where it is for now, if its flag changed since the push that left it out.
    const TestEnvironment* flag = environment_of(rules, test);
    TestEnvironment as_pushed{test, env, "", "", ""};
    std::string commit = o.value("commit", "");
    if (!has.count(commit)) has[commit] = in_history(repo, commit);
    bool have = has[commit];
    // With the push here, the flags here are the ones that count; without it, the flag it was pushed with.
    bool for_here = have ? (!flag || flag->passes_in(machine)) : as_pushed.passes_in(machine);
    json row = o;
    row["can_run_here"] = for_here && have;
    if (for_here && !have) row["needs_pull"] = true, ++need_pull;
    here += for_here && have;
    failed += o.value("status", "") == "failed";
    by_env[env].push_back(row);
  }
  json envs = json::array();
  for (auto& [env, tests] : by_env) {
    TestEnvironment probe{"", env, "", "", ""};
    envs.push_back({{"env", env}, {"this_machine", probe.passes_in(machine)}, {"count", tests.size()}, {"tests", tests}});
  }
  std::string next;
  if (!available) next = "This project's hub does not keep owed runs yet (it runs a hashstash from before them), or it cannot be reached.";
  else if (owed.empty()) next = "No run is owed: every test a push called for was performed in an environment it is for.";
  else if (here) next = std::to_string(here) + " of them can be run on this machine: hs verify (hs_verify) runs them and reports what they did.";
  else if (need_pull) next = "This machine can run " + std::to_string(need_pull) + " of them once it has the pushes that left them out: hs pull, then hs verify.";
  else next = "None of them is for this machine. They are run by hs verify on a machine they are for, after hs pull.";
  return {{"machine", machine}, {"available", available}, {"environments", envs}, {"total", owed.size()},
          {"here", here}, {"failed", failed}, {"next", next}};
}

}  // namespace hs
