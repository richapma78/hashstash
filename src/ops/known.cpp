#include "ops/known.h"

#include <algorithm>
#include <ctime>
#include <map>
#include <set>

#include "core/util.h"
#include "ops/editor.h"
#include "ops/locks.h"
#include "ops/query.h"
#include "ops/scope.h"
#include "ops/tests.h"
#include "ops/verify.h"

namespace hs {

using nlohmann::json;

namespace {

const char* const kPlatforms[] = {"macos", "windows", "linux"};

const char* const kHeader =
    "# Tests known to fail, and why. hs verify runs them all the same; where a rule applies, the test's\n"
    "# failure is reported as known and does not fail the verification, and a test that passes again is\n"
    "# reported so its rule is taken off. Kept by hashstash: change it with \"hs tests known\" (MCP:\n"
    "# hs_tests_known). One rule per line: test (a name or a glob), on (macos, windows, linux; empty =\n"
    "# everywhere), reason, by, since.\n";

bool is_glob(const std::string& s) { return s.find_first_of("*?") != std::string::npos; }

std::string today() {
  std::time_t t = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[16];
  std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
  return buf;
}

std::vector<std::string> platforms_of(const std::string& on) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : on + ",") {
    if (c == ',' || c == ' ') {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else cur += (char)std::tolower((unsigned char)c);
  }
  return out;
}

// "" or a sorted comma list of known platforms; all three is everywhere.
std::string normal_on(const std::string& on) {
  std::set<std::string> set;
  for (auto& p : platforms_of(on)) {
    if (p == "all" || p == "everywhere" || p == "any") return "";
    std::string name = p == "mac" || p == "darwin" || p == "osx" ? "macos" : p == "win" || p == "win32" ? "windows" : p;
    if (std::find_if(std::begin(kPlatforms), std::end(kPlatforms), [&](const char* k) { return name == k; }) ==
        std::end(kPlatforms))
      throw std::runtime_error("no platform \"" + p + "\": say macos, windows or linux (several with commas), or "
                               "leave it out for everywhere");
    set.insert(name);
  }
  if (set.size() == std::size(kPlatforms)) return "";
  std::string out;
  for (auto& p : set) out += (out.empty() ? "" : ",") + p;
  return out;
}

std::string one_line(std::string s) {
  for (char& c : s)
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
  return trim(s);
}

std::string need_reason(const std::string& reason) {
  std::string r = one_line(reason);
  int words = 0;
  bool in = false;
  for (char c : r) {
    if (c == ' ') in = false;
    else if (!in) in = true, ++words;
  }
  if (r.size() < 15 || words < 3)
    throw std::runtime_error(
        "say why the test cannot pass (--reason): what it needs that is not there, in a sentence someone else "
        "can check, such as \"needs the Windows Job Object API\" or \"reads sensitive/sequences, which is kept "
        "out of the store\". A test that fails because of a change, a package that can be installed or a wrong "
        "[tests] command is fixed, not recorded");
  return r;
}

// Every test definition of the working state.
std::vector<std::string> test_names(Repo& repo) {
  std::vector<std::string> out;
  for (auto& r : list_defs(repo, ""))
    if (is_test_def(r.file, r.qname, &repo.config())) out.push_back(r.qname);
  return out;
}

std::vector<KnownFailure> working_rules(Repo& repo) {
  return known_failures(repo.store(), repo.work_ns());
}

// The verification report of the state a commit by this agent takes, as it is now.
json report_of_now(Repo& repo, Hash* state = nullptr) {
  CommitScope scope = commit_scope(repo, {});
  if (state) *state = scope.ns;
  Stmt st(repo.store().db(), "SELECT report FROM verification WHERE ns = ?");
  st.bind(1, scope.ns);
  if (!st.step())
    throw std::runtime_error("the state as it is now has not been verified: run hs verify first (hs_verify). It "
                             "runs the tests and finds which of them fail here; then ask again");
  return json::parse(st.text(0));
}

// Writes the rules as the stored file, under its lock, and lets the
// verification already made of this state count for the new one where only
// the rules differ: the tests need not all run again for a list to change.
json save_rules(Repo& repo, std::vector<KnownFailure> rules, const std::string& reason) {
  std::sort(rules.begin(), rules.end(), [](const KnownFailure& a, const KnownFailure& b) { return a.test < b.test; });
  const std::string file = kKnownFailuresFile, text = format_known_failures(rules);
  Hash before = commit_scope(repo, {}).ns;
  Namespace ns = repo.work_ns();
  auto it = ns.files.find(file);
  if (it == ns.files.end()) {
    put_blob_text(repo, file, "", "", text, reason);
  } else {
    std::string old = repo.store().must_get(it->second.hash).body;
    if (old == text) return {{"file", file}, {"changed", false}};
    LockInfo lock = acquire_lock(repo, "file:" + file, file);
    put_blob_text(repo, file, lock_key(lock), old, text, reason);
  }
  json out = {{"file", file}, {"changed", true}};
  json carried = carry_verification(repo, before);
  if (carried.is_object()) {
    out["verification"] = carried["status"];
    out["known_failures"] = carried.value("known_failures", json::array()).size();
    out["failures"] = carried["failures"];
    out["next"] = carried["status"] == "passed"
                      ? "The test run already made of this state counts for it with the new rules: verification "
                        "passed. Commit the change (hs commit; hs_commit); a push needs nothing more."
                      : "The test run already made of this state counts for it with the new rules, and it still "
                        "fails: see failures. Fix those, or run hs verify (hs_verify) after your next change.";
  } else {
    out["next"] = "Run hs verify (hs_verify) to see the state with these rules, then commit the change.";
  }
  return out;
}

json rules_json(const std::vector<KnownFailure>& rules) {
  json out = json::array();
  for (auto& r : rules) out.push_back(r.to_json());
  return out;
}

void put_rule(std::vector<KnownFailure>& rules, KnownFailure rule) {
  for (auto& r : rules)
    if (r.test == rule.test) {
      // The same test again: known in both places, for the reason given now.
      rule.on = r.on.empty() || rule.on.empty() ? "" : normal_on(r.on + "," + rule.on);
      r = rule;
      return;
    }
  rules.push_back(rule);
}

}  // namespace

bool KnownFailure::matches(const std::string& test_name) const {
  return test == test_name || (is_glob(test) && glob_match(test, test_name));
}

bool KnownFailure::applies(const std::string& platform) const {
  if (on.empty()) return true;
  for (auto& p : platforms_of(on))
    if (p == platform) return true;
  return false;
}

json KnownFailure::to_json() const {
  return {{"test", test}, {"on", on}, {"reason", reason}, {"by", by}, {"since", since}};
}

std::string host_platform() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#else
  return "linux";
#endif
}

std::vector<KnownFailure> parse_known_failures(const std::string& text) {
  std::vector<KnownFailure> out;
  int n = 0;
  size_t at = 0;
  while (at <= text.size()) {
    size_t end = text.find('\n', at);
    if (end == std::string::npos) end = text.size();
    std::string line = trim(text.substr(at, end - at));
    at = end + 1;
    ++n;
    if (line.empty() || line[0] == '#') continue;
    auto bad = [&](const std::string& why) {
      return std::runtime_error(std::string(kKnownFailuresFile) + " line " + std::to_string(n) + " is not a rule (" + why +
                                "): no test is taken as a known failure until it is put right. Rules are written "
                                "with hs tests known (hs_tests_known), one JSON object per line");
    };
    json j = json::parse(line, nullptr, false);
    if (!j.is_object()) throw bad("it is not a JSON object");
    KnownFailure k;
    if (!j.contains("test") || !j["test"].is_string() || trim(j["test"].get<std::string>()).empty()) throw bad("it names no test");
    k.test = trim(j["test"].get<std::string>());
    auto text_of = [&](const char* key) { return j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string(); };
    try {
      k.on = normal_on(text_of("on"));
    } catch (std::exception& e) {
      throw bad(e.what());
    }
    k.reason = one_line(text_of("reason"));
    if (k.reason.empty()) throw bad("it gives no reason");
    k.by = text_of("by"), k.since = text_of("since");
    out.push_back(k);
  }
  return out;
}

std::string format_known_failures(const std::vector<KnownFailure>& rules) {
  std::string out = kHeader;
  for (auto& r : rules) out += r.to_json().dump() + "\n";
  return out;
}

std::vector<KnownFailure> known_failures(const Store& s, const Namespace& ns) {
  auto it = ns.files.find(kKnownFailuresFile);
  if (it == ns.files.end()) return {};
  if (it->second.kind != "blob") throw std::runtime_error(std::string(kKnownFailuresFile) + " is not stored as a text file");
  return parse_known_failures(s.must_get(it->second.hash).body);
}

const KnownFailure* known_failure_of(const std::vector<KnownFailure>& rules, const std::string& test,
                                     const std::string& platform) {
  for (auto& r : rules)
    if (r.applies(platform) && r.matches(test)) return &r;
  return nullptr;
}

json known_list(Repo& repo) {
  auto rules = working_rules(repo);
  const std::string platform = host_platform();
  json out = json::array();
  std::vector<std::string> tests;
  if (!rules.empty()) tests = test_names(repo);
  for (auto& r : rules) {
    json j = r.to_json();
    j["applies_here"] = r.applies(platform);
    j["tests"] = std::count_if(tests.begin(), tests.end(), [&](const std::string& t) { return r.matches(t); });
    out.push_back(j);
  }
  return {{"platform", platform}, {"file", kKnownFailuresFile}, {"rules", out}};
}

json known_add(Repo& repo, const std::vector<std::string>& tests, const std::string& reason, const std::string& on_in) {
  if (tests.empty())
    throw std::runtime_error("name the tests (a test's name, or a glob such as \"pipeline/tests/test_win.py:*\"), or "
                             "say --failing for every test that failed in the last hs verify");
  const std::string why = need_reason(reason), on = normal_on(on_in);
  auto rules = working_rules(repo);
  auto all = test_names(repo);
  json added = json::array();
  for (auto& given : tests) {
    KnownFailure k;
    k.test = trim(given);
    if (!is_glob(k.test) && std::find(all.begin(), all.end(), k.test) == all.end()) {
      // A short name: the test it means.
      IndexRow row = resolve_name(repo, k.test);
      if (!is_test_def(row.file, row.qname, &repo.config()))
        throw std::runtime_error(row.qname + " is not a test definition: only tests are known failures");
      k.test = row.qname;
    }
    long long n = std::count_if(all.begin(), all.end(), [&](const std::string& t) { return k.matches(t); });
    if (n == 0) throw std::runtime_error("\"" + k.test + "\" matches no test in the store (hs ls lists names; * does not cross a /, ** does)");
    k.on = on, k.reason = why, k.by = repo.agent(), k.since = today();
    put_rule(rules, k);
    json j = k.to_json();
    j["tests"] = n;
    added.push_back(j);
  }
  json out = save_rules(repo, rules, "known failures: " + why);
  out["added"] = added;
  return out;
}

json known_add_failing(Repo& repo, const std::string& reason, const std::string& on_in, const std::vector<std::string>& only) {
  const std::string why = need_reason(reason), on = normal_on(on_in), platform = host_platform();
  if (!on.empty() && !KnownFailure{"", on, "", "", ""}.applies(platform))
    throw std::runtime_error("the tests failed here, on " + platform + ": --on must include it (or leave it out for everywhere)");
  Hash state;
  json report = report_of_now(repo, &state);
  auto rules = working_rules(repo);
  // What failed, by file; and for each file, whether that was all of its tests.
  std::map<std::string, std::vector<std::string>> failed;
  bool any_failed = false;
  int outside = 0;  // failed, but not among the tests asked for
  for (auto& t : report.value("tests_run", json::array())) {
    std::string name = t.value("test", "");
    std::string file = name.substr(0, name.find(':'));
    if (t.value("status", "") == "passed") continue;
    any_failed = true;
    bool wanted = only.empty() || std::any_of(only.begin(), only.end(), [&](const std::string& p) {
                    return KnownFailure{trim(p), "", "", "", ""}.matches(name);
                  });
    if (!wanted) ++outside;
    else if (!known_failure_of(rules, name, platform)) failed[file].push_back(name);
  }
  if (failed.empty() && outside)
    throw std::runtime_error("no test that failed in the verification of this state matches what you named (" +
                             std::to_string(outside) + " failed elsewhere)");
  if (failed.empty())
    throw std::runtime_error(!any_failed ? "no test failed in the verification of this state: nothing to record"
                                         : "no test failed in the verification of this state that is not a known failure "
                                           "already" + std::string(report.value("failures", json::array()).empty()
                                                                       ? "" : "; what fails it is something else (hs verify shows it)"));
  Namespace under_test = load_namespace(repo.store(), state);
  json added = json::array();
  int count = 0;
  for (auto& [file, names] : failed) {
    count += (int)names.size();
    std::set<std::string> in_file;
    for (auto& f : flatten_file(repo.store(), under_test, file))
      if (is_test_def(f.file, f.qname, &repo.config())) in_file.insert(f.qname);
    std::set<std::string> failed_set(names.begin(), names.end());
    std::vector<std::string> as_rules = names;
    if (names.size() > 1 && failed_set == in_file) as_rules = {file + ":*"};  // every test of the file
    for (auto& test : as_rules) {
      KnownFailure k{test, on, why, repo.agent(), today()};
      put_rule(rules, k);
      json j = k.to_json();
      j["tests"] = is_glob(test) ? (long long)names.size() : 1LL;
      added.push_back(j);
    }
  }
  json out = save_rules(repo, rules, "known failures: " + why);
  out["added"] = added;
  out["tests"] = count;
  return out;
}

json known_remove(Repo& repo, const std::vector<std::string>& tests) {
  if (tests.empty()) throw std::runtime_error("name the rules to take off (their test text as hs tests known lists it), or say --passing");
  auto rules = working_rules(repo);
  json removed = json::array();
  for (auto& given : tests) {
    std::string t = trim(given);
    auto it = std::find_if(rules.begin(), rules.end(), [&](const KnownFailure& r) { return r.test == t; });
    if (it == rules.end()) {
      // A test's name: the one rule written for exactly it.
      try {
        std::string q = resolve_name(repo, t).qname;
        it = std::find_if(rules.begin(), rules.end(), [&](const KnownFailure& r) { return r.test == q; });
      } catch (std::exception&) {
      }
    }
    if (it == rules.end()) throw std::runtime_error("no known-failure rule \"" + t + "\" (hs tests known lists them)");
    removed.push_back(it->to_json());
    rules.erase(it);
  }
  json out = save_rules(repo, rules, "known failures: " + std::to_string(removed.size()) + " rule(s) taken off");
  out["removed"] = removed;
  return out;
}

json known_remove_passing(Repo& repo) {
  const std::string platform = host_platform();
  json report = report_of_now(repo);
  auto rules = working_rules(repo);
  std::vector<KnownFailure> kept;
  json removed = json::array(), narrowed = json::array();
  for (auto& r : rules) {
    int ran = 0, passed = 0;
    if (r.applies(platform))
      for (auto& t : report.value("tests_run", json::array()))
        if (r.matches(t.value("test", ""))) ++ran, passed += t.value("status", "") == "passed";
    if (ran == 0 || passed != ran) {
      kept.push_back(r);
      continue;
    }
    // It passes here. Elsewhere nobody looked: a rule for everywhere stays for the other platforms.
    std::string rest;
    for (const char* p : kPlatforms)
      if (p != platform && r.applies(p)) rest += (rest.empty() ? "" : ",") + std::string(p);
    if (rest.empty()) {
      removed.push_back(r.to_json());
      continue;
    }
    KnownFailure k = r;
    k.on = normal_on(rest);
    narrowed.push_back(k.to_json());
    kept.push_back(k);
  }
  if (removed.empty() && narrowed.empty())
    throw std::runtime_error("no rule whose tests all passed here in the verification of this state: nothing to take off");
  json out = save_rules(repo, kept, "known failures: tests that pass on " + platform + " taken off");
  out["removed"] = removed;
  out["narrowed"] = narrowed;
  out["platform"] = platform;
  return out;
}

}  // namespace hs
