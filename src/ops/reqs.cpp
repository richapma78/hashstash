#include "ops/reqs.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <optional>
#include <set>

#include "core/hash.h"
#include "core/util.h"
#include "lang/lang.h"
#include "ops/coord.h"
#include "ops/history.h"
#include "ops/query.h"
#include "ops/repo.h"
#include "ops/scope.h"
#include "ops/sync.h"
#include "ops/tests.h"
#include "ops/verify.h"
#include "ops/work.h"

namespace hs {

using json = nlohmann::json;

const char* const kRequirementGuide =
    "Write each requirement so an agent that never saw the conversation can finish it. title: what it is, in a "
    "few words. statement: what must be true when it is met, and why it is wanted (at least a sentence). checks: "
    "one or more things that can be tested to tell it is met - an input and the output expected, an error for a "
    "bad case, a test that must pass (name it in test) - not 'works well'. brief: the work order - where the code "
    "is (files, definitions), what exists already, what to add or change, what must not change, how to test it. "
    "difficulty: 1 to 5, with difficulty_why saying what makes it that hard. Split anything one agent cannot "
    "finish in one go into several requirements, and say which depend on which (depends).";

const char* const kDifficultyScale =
    "1: one definition, mechanical, nothing to decide. 2: a few definitions in one file, the approach is clear. "
    "3: several files or a small new module, some design inside stated limits. 4: cuts across the project, "
    "changes an interface or stored data, needs careful tests. 5: architecture or an open question; give it to "
    "the most capable agent and have a person review it.";

// ---- JSON forms ---------------------------------------------------------------

namespace {

std::vector<std::string> strings_of(const json& j) {
  std::vector<std::string> out;
  if (j.is_string()) {
    if (!trim(j.get<std::string>()).empty()) out.push_back(trim(j.get<std::string>()));
  } else if (j.is_array()) {
    for (auto& v : j)
      if (v.is_string() && !trim(v.get<std::string>()).empty()) out.push_back(trim(v.get<std::string>()));
  }
  return out;
}

json parsed(const std::string& text, json otherwise) {
  try {
    return json::parse(text);
  } catch (...) {
    return otherwise;
  }
}

int words_in(const std::string& text) {
  int n = 0;
  bool in_word = false;
  for (char c : text) {
    bool w = !(c == ' ' || c == '\t' || c == '\n' || c == '\r');
    if (w && !in_word) ++n;
    in_word = w;
  }
  return n;
}

bool thin(const std::string& text, size_t chars, int words) {
  std::string t = trim(text);
  return t.size() < chars || words_in(t) < words;
}

std::string first_line(const std::string& text, size_t most = 200) {
  std::string t = trim(text);
  size_t nl = t.find('\n');
  if (nl != std::string::npos) t = t.substr(0, nl);
  if (t.size() > most) t = t.substr(0, most - 3) + "...";
  return t;
}

}  // namespace

json ReqCheck::to_json() const {
  json j = {{"text", text}, {"met", met}};
  if (!tests.empty()) j["tests"] = tests;
  if (!evidence.empty()) j["evidence"] = evidence;
  if (!by.empty()) j["by"] = by;
  if (time) j["time"] = time;
  return j;
}

ReqCheck ReqCheck::from_json(const json& j) {
  ReqCheck c;
  if (j.is_string()) {
    c.text = trim(j.get<std::string>());
    return c;
  }
  if (!j.is_object()) return c;
  c.text = trim(j.value("text", ""));
  if (j.contains("tests")) c.tests = strings_of(j["tests"]);
  if (j.contains("test"))  // one test, as a requirement is often written
    for (auto& t : strings_of(j["test"]))
      if (std::find(c.tests.begin(), c.tests.end(), t) == c.tests.end()) c.tests.push_back(t);
  c.met = j.value("met", false);
  c.evidence = j.value("evidence", "");
  c.by = j.value("by", "");
  c.time = j.value("time", 0LL);
  return c;
}

json Requirement::to_json() const {
  json cs = json::array();
  int met = 0;
  for (auto& c : checks) cs.push_back(c.to_json()), met += c.met;
  json j = {{"id", id}, {"prompt", prompt}, {"title", title}, {"statement", statement}, {"brief", brief},
            {"checks", cs}, {"checks_met", met}, {"difficulty", difficulty}, {"difficulty_why", difficulty_why},
            {"kind", kind}, {"priority", priority}, {"depends", depends}, {"scope", scope}, {"status", status},
            {"holder", holder}, {"last_holder", last_holder}, {"claimed", claimed}, {"expires", expires},
            {"attempts", attempts}, {"recorder", recorder}, {"implemented", implemented},
            {"implemented_by", implemented_by}, {"commit", commit}, {"landed", landed}, {"question", question},
            {"created", created}, {"updated", updated}};
  if (status == "claimed") j["expires_in_seconds"] = std::max(0LL, expires - now_seconds());
  if (implemented) j["implemented_on"] = format_time(implemented);
  if (landed) j["landed_on"] = format_time(landed);
  json stages = stages_json();  // kept: items() of a temporary would dangle
  for (auto& [k, v] : stages.items()) j[k] = v;
  if (status == "open") j["next_work"] = next_work();
  return j;
}

json Requirement::stages_json() const {
  return {{"work", work}, {"built", built}, {"built_by", built_by}, {"tested", tested}, {"tests_by", tests_by},
          {"evaluated_by", evaluated_by}, {"round", round}, {"since", since}, {"workers", workers},
          {"run", run.is_object() ? run : json::object()}};
}

void Requirement::read_stages(const json& j) {
  if (!j.is_object()) return;
  work = j.value("work", "");
  built = j.value("built", 0LL);
  built_by = j.value("built_by", "");
  tested = j.value("tested", 0LL);
  tests_by = j.value("tests_by", "");
  evaluated_by = j.value("evaluated_by", "");
  round = std::max(1, j.value("round", 1));
  since = j.value("since", 0LL);
  workers = j.contains("workers") ? strings_of(j["workers"]) : std::vector<std::string>{};
  run = j.contains("run") && j["run"].is_object() ? j["run"] : json::object();
}

Requirement Requirement::from_json(const json& j) {
  Requirement r;
  if (!j.is_object()) return r;
  r.id = trim(j.value("id", ""));
  r.prompt = j.value("prompt", 0LL);
  r.title = trim(j.value("title", ""));
  r.statement = trim(j.value("statement", ""));
  r.brief = trim(j.value("brief", ""));
  if (j.contains("checks")) {
    if (j["checks"].is_array())
      for (auto& c : j["checks"]) r.checks.push_back(ReqCheck::from_json(c));
    else if (j["checks"].is_string()) r.checks.push_back(ReqCheck::from_json(j["checks"]));
  }
  r.difficulty = j.value("difficulty", 0);
  r.difficulty_why = trim(j.value("difficulty_why", ""));
  r.kind = j.value("kind", "feature");
  if (r.kind.empty()) r.kind = "feature";
  r.priority = j.value("priority", -1);
  if (j.contains("depends")) r.depends = strings_of(j["depends"]);
  if (j.contains("scope")) r.scope = strings_of(j["scope"]);
  r.status = j.value("status", "open");
  r.holder = j.value("holder", "");
  r.last_holder = j.value("last_holder", "");
  r.claimed = j.value("claimed", 0LL);
  r.expires = j.value("expires", 0LL);
  r.attempts = j.value("attempts", 0);
  r.recorder = j.value("recorder", "");
  r.implemented = j.value("implemented", 0LL);
  r.implemented_by = j.value("implemented_by", "");
  r.commit = j.value("commit", "");
  r.landed = j.value("landed", 0LL);
  r.question = j.value("question", "");
  r.created = j.value("created", 0LL);
  r.updated = j.value("updated", 0LL);
  r.read_stages(j);
  return r;
}

bool requirement_call_writes(const json& q) {
  static const std::set<std::string> reads = {"policy", "list", "get", "gate", "push_check", "unlanded"};
  // (gate renews a claim its agent took with a key; it changes nothing else)
  return !reads.count(q.value("op", ""));
}

// ---- the requirements of a store -------------------------------------------------

namespace {

const char* kCols =
    "id, prompt, title, statement, brief, checks, difficulty, difficulty_why, kind, priority, depends, scope, "
    "status, holder, last_holder, claimed, expires, attempts, recorder, implemented, implemented_by, commit_hash, "
    "landed, question, created, updated, stages";

Requirement read_requirement(Stmt& st) {
  Requirement r;
  r.id = st.text(0);
  r.prompt = st.integer(1);
  r.title = st.text(2);
  r.statement = st.text(3);
  r.brief = st.text(4);
  for (auto& c : parsed(st.text(5), json::array())) r.checks.push_back(ReqCheck::from_json(c));
  r.difficulty = (int)st.integer(6);
  r.difficulty_why = st.text(7);
  r.kind = st.text(8);
  r.priority = (int)st.integer(9);
  r.depends = strings_of(parsed(st.text(10), json::array()));
  r.scope = strings_of(parsed(st.text(11), json::array()));
  r.status = st.text(12);
  r.holder = st.text(13);
  r.last_holder = st.text(14);
  r.claimed = st.integer(15);
  r.expires = st.integer(16);
  r.attempts = (int)st.integer(17);
  r.recorder = st.text(18);
  r.implemented = st.integer(19);
  r.implemented_by = st.text(20);
  r.commit = st.text(21);
  r.landed = st.integer(22);
  r.question = st.text(23);
  r.created = st.integer(24);
  r.updated = st.integer(25);
  r.run = json::object();
  r.read_stages(parsed(st.text(26), json::object()));
  return r;
}

// What is wrong with a requirement as written: empty when another agent could act on it.
std::vector<std::string> problems_of(const Requirement& r) {
  std::vector<std::string> p;
  if (words_in(r.title) < 2 || r.title.size() > 140) p.push_back("title: a few words saying what it is (at most 140 characters)");
  if (thin(r.statement, 40, 6)) p.push_back("statement: say what must be true when it is met, and why it is wanted");
  if (r.checks.empty()) p.push_back("checks: at least one thing that can be tested to tell it is met");
  for (size_t i = 0; i < r.checks.size(); ++i)
    if (thin(r.checks[i].text, 20, 4))
      p.push_back("check " + std::to_string(i + 1) + " (\"" + r.checks[i].text +
                  "\"): say what to do and what must be seen, so it can be tested");
  if (thin(r.brief, 120, 20))
    p.push_back("brief: too short to work from. Say where the code is, what exists, what to add or change, what "
                "must not change and how to test it");
  if (r.difficulty < 1 || r.difficulty > 5) p.push_back(std::string("difficulty: a number from 1 to 5. ") + kDifficultyScale);
  if (thin(r.difficulty_why, 20, 4)) p.push_back("difficulty_why: what makes it that hard (or that easy)");
  if (r.kind != "feature" && r.kind != "bug" && r.kind != "chore") p.push_back("kind: feature, bug or chore");
  return p;
}

bool good_id(const std::string& id) {
  if (id.empty() || id.size() > 48 || id[0] == '#') return false;
  for (unsigned char c : id)
    if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) return false;
  return true;
}

class Book {
 public:
  Book(Store& s, const ReqSettings& cfg) : s_(s), cfg_(cfg) {
    if (cfg_.require != "warn" && cfg_.require != "block") cfg_.require = "off";
    if (cfg_.claim_minutes <= 0) cfg_.claim_minutes = ReqSettings{}.claim_minutes;
    if (cfg_.evaluator != "any") cfg_.evaluator = "other";
  }

  json call(const json& q) {
    std::string op = q.value("op", "");
    json out;
    s_.transaction([&] {
      if (op != "policy" && op != "push_check") sweep();
      if (op == "policy") out = policy();
      else if (op == "record") out = record(q);
      else if (op == "list") out = list(q);
      else if (op == "get") out = view(need(q.value("id", "")));
      else if (op == "claim") out = claim(q);
      else if (op == "keep") out = keep(q);
      else if (op == "gate") out = gate(q);
      else if (op == "note") out = note(q);
      else if (op == "tests") out = tests(q);
      else if (op == "ran") out = ran(q);
      else if (op == "check") out = check(q);
      else if (op == "change") out = change(q);
      else if (op == "done" || op == "implemented") out = done(q);
      else if (op == "reject") out = reject(q);
      else if (op == "release") out = release(q);
      else if (op == "block") out = block(q);
      else if (op == "unblock") out = unblock(q);
      else if (op == "drop") out = drop(q);
      else if (op == "reopen") out = reopen(q);
      else if (op == "amend") out = amend(q);
      else if (op == "land") out = land(q);
      else if (op == "unlanded") out = unlanded();
      else if (op == "push_check") out = push_check(q);
      else throw std::runtime_error("unknown requirements call " + op);
    });
    return out;
  }

  json peek(const std::string& id) { return id.empty() ? list({{"all", true}}) : view(need(id)); }

 private:
  long long window() const { return 60LL * cfg_.claim_minutes; }

  json policy() {
    return {{"require", cfg_.require}, {"claim_minutes", cfg_.claim_minutes}, {"evaluator", cfg_.evaluator}};
  }

  std::optional<Requirement> find(const std::string& id) {
    Stmt st(s_.db(), (std::string("SELECT ") + kCols + " FROM requirement WHERE id = ?").c_str());
    st.bind(1, id);
    if (!st.step()) return std::nullopt;
    return read_requirement(st);
  }

  Requirement need(const std::string& id) {
    if (id.empty()) throw std::runtime_error("which requirement? Give its id (hs req list shows them)");
    auto r = find(id);
    if (!r) throw std::runtime_error("no requirement " + id + " (hs req list shows them)");
    return *r;
  }

  std::vector<Requirement> all(const std::string& where = "") {
    Stmt st(s_.db(), (std::string("SELECT ") + kCols + " FROM requirement " + where + " ORDER BY priority DESC, seq").c_str());
    std::vector<Requirement> out;
    while (st.step()) out.push_back(read_requirement(st));
    return out;
  }

  std::optional<Requirement> held_by(const std::string& agent) {
    if (agent.empty()) return std::nullopt;
    Stmt st(s_.db(), (std::string("SELECT ") + kCols + " FROM requirement WHERE status = 'claimed' AND holder = ? "
                                                         "ORDER BY claimed LIMIT 1").c_str());
    st.bind(1, agent);
    if (!st.step()) return std::nullopt;
    return read_requirement(st);
  }

  void save(Requirement& r) {
    r.updated = now_seconds();
    json cs = json::array();
    for (auto& c : r.checks) cs.push_back(c.to_json());
    Stmt st(s_.db(),
            "UPDATE requirement SET prompt = ?, title = ?, statement = ?, brief = ?, checks = ?, difficulty = ?, "
            "difficulty_why = ?, kind = ?, priority = ?, depends = ?, scope = ?, status = ?, holder = ?, "
            "last_holder = ?, claimed = ?, expires = ?, attempts = ?, recorder = ?, implemented = ?, "
            "implemented_by = ?, commit_hash = ?, landed = ?, question = ?, updated = ?, stages = ? WHERE id = ?");
    st.bind(1, r.prompt).bind(2, r.title).bind(3, r.statement).bind(4, r.brief).bind(5, cs.dump())
        .bind(6, (long long)r.difficulty).bind(7, r.difficulty_why).bind(8, r.kind).bind(9, (long long)r.priority)
        .bind(10, json(r.depends).dump()).bind(11, json(r.scope).dump()).bind(12, r.status).bind(13, r.holder)
        .bind(14, r.last_holder).bind(15, r.claimed).bind(16, r.expires).bind(17, (long long)r.attempts)
        .bind(18, r.recorder).bind(19, r.implemented).bind(20, r.implemented_by).bind(21, r.commit)
        .bind(22, r.landed).bind(23, r.question).bind(24, r.updated).bind(25, r.stages_json().dump()).bind(26, r.id).run();
  }

  // An entry on the scratch pad. kind note: written by an agent. kind trail:
  // what happened to the requirement (claimed, lapsed, amended...).
  json pad_add(const std::string& req, const std::string& agent, const std::string& kind, const std::string& text) {
    long long now = now_seconds();
    Stmt st(s_.db(), "INSERT INTO req_note(req, agent, time, kind, text) VALUES (?, ?, ?, ?, ?)");
    st.bind(1, req).bind(2, agent).bind(3, now).bind(4, kind).bind(5, text).run();
    Stmt id(s_.db(), "SELECT last_insert_rowid()");
    return {{"id", id.step() ? id.integer(0) : 0LL}, {"agent", agent}, {"time", now}, {"when", format_time(now)},
            {"kind", kind}, {"text", text}};
  }

  void emit(const std::string& agent, const std::string& kind, const Requirement& r, const std::string& text) {
    if (agent.empty()) return;
    json data = {{"requirement", brief_row(r)}, {"note", text}};
    Stmt st(s_.db(), "INSERT INTO event(agent, work, kind, data, time) VALUES (?, ?, ?, ?, ?)");
    st.bind(1, agent).bind(2, std::string()).bind(3, kind).bind(4, data.dump()).bind(5, now_seconds()).run();
  }

  // Claims nobody kept open: the requirement is open again, for the next agent.
  void sweep() {
    std::vector<Requirement> lapsed;
    {
      Stmt st(s_.db(), (std::string("SELECT ") + kCols + " FROM requirement WHERE status = 'claimed' AND expires <= ?").c_str());
      st.bind(1, now_seconds());
      while (st.step()) lapsed.push_back(read_requirement(st));
    }
    for (auto& r : lapsed) {
      std::string was = r.holder, doing = doing_text(r.work);
      let_go(r);
      save(r);
      std::string text = "the claim of " + was + " (to " + doing + ") lapsed: it gave no sign of work for " +
                         std::to_string(cfg_.claim_minutes) + " minutes. The requirement is open again. What " + was +
                         " left is here: this pad and the commits made for it; changes it saved and never "
                         "committed are still in the working state under its name (hs status)";
      pad_add(r.id, was, "trail", text);
      if (r.recorder != was) emit(r.recorder, "requirement_lapsed", r, text);
    }
  }

  void touch(Requirement& r) {
    r.expires = now_seconds() + window();
    Stmt st(s_.db(), "UPDATE requirement SET expires = ? WHERE id = ?");
    st.bind(1, r.expires).bind(2, r.id).run();
  }

  // The claim ends: the requirement is open for whoever is given it next.
  static void let_go(Requirement& r) {
    if (!r.holder.empty()) r.last_holder = r.holder;
    r.status = "open";
    r.holder.clear();
    r.work.clear();
    r.expires = 0;
  }

  static std::string doing_text(const std::string& work) {
    return work == "tests" ? "write its tests" : work == "evaluate" ? "evaluate it" : "build it";
  }

  // Who is acting, for the rule that an evaluator did not build or test what
  // it evaluates. An agent with a worker key acts under its work item's name,
  // as every agent given that work does, so there it is the key that tells
  // them apart.
  static std::string who(const json& q) {
    std::string key = q.value("key", "");
    return key.empty() ? q.value("agent", "") : "key:" + key;
  }

  static void add_worker(Requirement& r, const std::string& id) {
    if (!id.empty() && std::find(r.workers.begin(), r.workers.end(), id) == r.workers.end()) r.workers.push_back(id);
  }

  static void clear_verdicts(Requirement& r) {
    for (auto& c : r.checks) c.met = false, c.evidence.clear(), c.by.clear(), c.time = 0;
    r.run = json::object();
  }

  // The newest recorded change of any requirement: what comes after it was made later.
  long long last_change() {
    Stmt st(s_.db(), "SELECT COALESCE(MAX(id), 0) FROM req_change");
    return st.step() ? st.integer(0) : 0;
  }

  long long unlanded_of(const std::string& id) {
    Stmt st(s_.db(), "SELECT COUNT(*) FROM req_change WHERE req = ? AND landed = 0");
    st.bind(1, id);
    return st.step() ? st.integer(0) : 0;
  }

  // The piece of r an agent that takes these kinds of work would be given
  // ("" when it is none of them). Without a choice the code comes first; an
  // agent that only writes tests can write them before there is code.
  static std::string work_for(const Requirement& r, const std::set<std::string>& wanted) {
    auto takes = [&](const char* k) { return wanted.empty() || wanted.count(k) > 0; };
    if (r.built && r.tested) return takes("evaluate") ? "evaluate" : "";
    if (!r.built && takes("build")) return "build";
    if (!r.tested && takes("tests")) return "tests";
    return "";
  }

  // Why this agent cannot be given that piece of r now ("" when it can).
  std::string cannot(const Requirement& r, const std::string& work, const std::string& me) {
    if (work != "evaluate") return "";
    if (unlanded_of(r.id) > 0)
      return "its commits are not on the shared branch yet (they are verified and pushed first: it is evaluated "
             "as everyone will get it)";
    if (cfg_.evaluator == "other" && std::find(r.workers.begin(), r.workers.end(), me) != r.workers.end())
      return "you built it or wrote its tests, and it is evaluated by an agent that did neither";
    return "";
  }

  static std::string checks_without_tests(const Requirement& r) {
    std::string out;
    for (size_t i = 0; i < r.checks.size(); ++i)
      if (r.checks[i].tests.empty()) out += "\n  " + std::to_string(i + 1) + ". " + r.checks[i].text;
    return out;
  }

  // The requirement an op of its holder is about: the one named, or the one
  // the agent holds. Throws unless the agent holds it open.
  Requirement held_for(const json& q, const std::string& doing) {
    std::string agent = q.value("agent", ""), id = q.value("id", "");
    if (id.empty()) {
      auto h = held_by(agent);
      if (!h) throw std::runtime_error("you hold no requirement open: take one first (hs req next, or hs req claim <id>)");
      return *h;
    }
    Requirement r = need(id);
    if (r.status != "claimed" || r.holder != agent)
      throw std::runtime_error("to " + doing + " " + r.id + " you must hold it open, and you do not: it is " +
                               state_text(r) + ". Claim it first (hs req claim " + r.id + ")");
    return r;
  }

  static std::string state_text(const Requirement& r) {
    std::string made;
    if (r.built) made += "built by " + r.built_by;
    if (r.tested) made += std::string(made.empty() ? "" : ", ") + "tests by " + r.tests_by;
    if (r.status == "claimed")
      return "held by " + r.holder + " to " + doing_text(r.work) + " (its claim runs out at " + format_time(r.expires) +
             " unless it keeps it open)" + (made.empty() ? "" : "; " + made);
    if (r.status == "implemented")
      return "implemented on " + format_time(r.implemented) + ": built by " + r.implemented_by +
             (r.tests_by.empty() ? "" : ", tests by " + r.tests_by) +
             (r.evaluated_by.empty() ? "" : ", evaluated by " + r.evaluated_by) +
             (r.commit.empty() ? "" : ", commit #" + short_hash(r.commit)) +
             (r.landed ? "" : ", not yet on the shared branch");
    if (r.status == "blocked") return "blocked, waiting for an answer: " + r.question;
    if (r.status == "dropped") return "dropped";
    std::string next = r.next_work();
    std::string todo = next == "build" ? (r.tested ? "to build (its tests are written)" : "to build")
                       : next == "tests" ? "its tests to write"
                                         : "to be evaluated by another agent";
    return "open: " + todo + (made.empty() ? "" : " (" + made + ")") +
           (r.round > 1 ? ", after " + std::to_string(r.round - 1) + " evaluation(s) that did not pass" : "");
  }

  // A dependency counts once its change is on the shared branch - or at once
  // for the agent that implemented it, whose own store already has the change.
  std::vector<std::string> waiting_on(const Requirement& r, const std::string& agent) {
    std::vector<std::string> out;
    for (auto& d : r.depends) {
      auto dep = find(d);
      if (!dep) out.push_back(d + " (no such requirement)");
      else if (dep->status == "dropped") out.push_back(d + " (dropped: amend what this one depends on)");
      else if (dep->status != "implemented") out.push_back(d + " (" + dep->status + ")");
      else if (!dep->landed && dep->implemented_by != agent)
        out.push_back(d + " (implemented by " + dep->implemented_by + ", not on the shared branch yet)");
    }
    return out;
  }

  json brief_row(const Requirement& r) {
    int met = 0;
    for (auto& c : r.checks) met += c.met;
    json j = {{"id", r.id}, {"title", r.title}, {"status", r.status}, {"difficulty", r.difficulty},
              {"priority", r.priority}, {"kind", r.kind}, {"checks", std::to_string(met) + "/" + std::to_string(r.checks.size())},
              {"attempts", r.attempts}};
    if (!r.depends.empty()) j["depends"] = r.depends;
    if (r.status == "claimed") {
      j["holder"] = r.holder;
      j["work"] = r.work;
      j["expires_in_seconds"] = std::max(0LL, r.expires - now_seconds());
    }
    if (r.status == "open") j["next_work"] = r.next_work();
    if (r.built) j["built_by"] = r.built_by;
    if (r.tested) j["tests_by"] = r.tests_by;
    if (r.round > 1) j["round"] = r.round;
    if (r.status == "blocked") j["question"] = r.question;
    if (r.status == "implemented") {
      j["evaluated_by"] = r.evaluated_by;
      j["implemented_by"] = r.implemented_by;
      j["implemented_on"] = format_time(r.implemented);
      if (!r.commit.empty()) j["commit"] = short_hash(r.commit);
      j["landed"] = r.landed != 0;
    }
    return j;
  }

  json pad_of(const std::string& id) {
    json out = json::array();
    Stmt st(s_.db(), "SELECT id, agent, time, kind, text FROM req_note WHERE req = ? ORDER BY id");
    st.bind(1, id);
    while (st.step())
      out.push_back({{"id", st.integer(0)}, {"agent", st.text(1)}, {"time", st.integer(2)},
                     {"when", format_time(st.integer(2))}, {"kind", st.text(3)}, {"text", st.text(4)}});
    return out;
  }

  json changes_of(const std::string& id) {
    json out = json::array();
    Stmt st(s_.db(), "SELECT commit_hash, agent, time, summary, names, landed FROM req_change WHERE req = ? ORDER BY id");
    st.bind(1, id);
    while (st.step())
      out.push_back({{"commit", st.text(0)}, {"short", short_hash(st.text(0))}, {"agent", st.text(1)},
                     {"time", st.integer(2)}, {"when", format_time(st.integer(2))}, {"summary", st.text(3)},
                     {"names", parsed(st.text(4), json::array())}, {"landed", st.integer(5) != 0}});
    return out;
  }

  json view(const Requirement& r) {
    json j = {{"requirement", r.to_json()}, {"state", state_text(r)}, {"pad", pad_of(r.id)},
              {"changes", changes_of(r.id)}};
    if (r.prompt) {
      Stmt st(s_.db(), "SELECT id, text, author, recorder, source, created FROM req_prompt WHERE id = ?");
      st.bind(1, r.prompt);
      if (st.step())
        j["prompt"] = {{"id", st.integer(0)}, {"text", st.text(1)}, {"author", st.text(2)}, {"recorder", st.text(3)},
                       {"source", st.text(4)}, {"created", st.integer(5)}, {"when", format_time(st.integer(5))}};
    }
    json deps = json::array();
    for (auto& d : r.depends) {
      auto dep = find(d);
      deps.push_back(dep ? brief_row(*dep) : json{{"id", d}, {"status", "missing"}});
    }
    j["depends"] = deps;
    return j;
  }

  // ---- recording ----

  json record(const json& q) {
    std::string agent = q.value("agent", "");
    json items = q.value("requirements", json::array());
    if (!items.is_array() || items.empty())
      throw std::runtime_error(std::string("no requirements given. ") + kRequirementGuide);
    long long prompt = q.value("prompt_id", 0LL);
    json p = q.value("prompt", json::object());
    std::string text = p.is_string() ? p.get<std::string>() : p.value("text", "");
    if (prompt) {
      Stmt st(s_.db(), "SELECT 1 FROM req_prompt WHERE id = ?");
      st.bind(1, prompt);
      if (!st.step()) throw std::runtime_error("no recorded prompt P-" + std::to_string(prompt));
    } else if (trim(text).empty()) {
      throw std::runtime_error("every requirement comes from a prompt: give the prompt as it was asked, word for "
                               "word (or prompt_id, to add to one recorded before)");
    }
    // Check all of them before anything is stored.
    std::vector<Requirement> rs;
    std::string wrong;
    for (size_t i = 0; i < items.size(); ++i) {
      Requirement r = Requirement::from_json(items[i]);
      for (auto& c : r.checks) c.met = false, c.evidence.clear(), c.by.clear(), c.time = 0;
      r.read_stages(json::object());
      r.run = json::object();
      if (r.priority < 0) r.priority = default_priority(r.kind);
      std::string label = "requirement " + std::to_string(i + 1) + (r.title.empty() ? "" : " (" + first_line(r.title, 60) + ")");
      for (auto& problem : problems_of(r)) wrong += "\n  " + label + ": " + problem;
      if (!r.id.empty() && !good_id(r.id)) wrong += "\n  " + label + ": id may hold letters, digits, - _ and . only";
      if (!r.id.empty() && find(r.id)) wrong += "\n  " + label + ": there is a requirement " + r.id + " already";
      rs.push_back(r);
    }
    if (!wrong.empty())
      throw std::runtime_error("not recorded: nothing was stored." + wrong + "\n" + kRequirementGuide);
    long long now = now_seconds();
    if (!prompt) {
      Stmt st(s_.db(), "INSERT INTO req_prompt(text, author, recorder, source, created) VALUES (?, ?, ?, ?, ?)");
      st.bind(1, text).bind(2, p.is_object() ? p.value("author", "") : std::string()).bind(3, agent)
          .bind(4, p.is_object() ? p.value("source", "") : std::string()).bind(5, now).run();
      Stmt id(s_.db(), "SELECT last_insert_rowid()");
      if (id.step()) prompt = id.integer(0);
    }
    // Ids: the one given, else REQ-<n>.
    long long seq = 0;
    {
      Stmt st(s_.db(), "SELECT COALESCE(MAX(seq), 0) FROM requirement");
      if (st.step()) seq = st.integer(0);
    }
    std::set<std::string> taken;
    for (auto& r : rs)
      if (!r.id.empty() && !taken.insert(r.id).second)
        throw std::runtime_error("not recorded: two requirements of this call have the id " + r.id);
    std::vector<long long> seqs;
    for (auto& r : rs) {
      seqs.push_back(++seq);
      if (!r.id.empty()) continue;
      long long n = seq;
      while (find("REQ-" + std::to_string(n)) || taken.count("REQ-" + std::to_string(n))) ++n;
      r.id = "REQ-" + std::to_string(n);
      taken.insert(r.id);
    }
    // What each depends on: "#2" is the second of this call.
    for (auto& r : rs) {
      for (auto& d : r.depends) {
        if (!d.empty() && d[0] == '#') {
          size_t n = 0;
          try {
            n = (size_t)std::stoul(d.substr(1));
          } catch (...) {
          }
          if (n < 1 || n > rs.size())
            throw std::runtime_error("not recorded: " + r.id + " depends on " + d + ", and this call has " +
                                     std::to_string(rs.size()) + " requirements");
          d = rs[n - 1].id;
        }
        if (d == r.id) throw std::runtime_error("not recorded: " + r.id + " depends on itself");
        if (!taken.count(d) && !find(d))
          throw std::runtime_error("not recorded: " + r.id + " depends on " + d + ", which is not a requirement");
      }
    }
    std::map<std::string, std::vector<std::string>> edges;
    for (auto& r : rs) edges[r.id] = r.depends;
    for (auto& r : rs)
      if (reaches(r.id, r.id, edges))
        throw std::runtime_error("not recorded: " + r.id + " depends on itself through the others");
    json made = json::array();
    for (size_t i = 0; i < rs.size(); ++i) {
      Requirement& r = rs[i];
      r.prompt = prompt;
      r.status = "open";
      r.recorder = agent;
      r.created = r.updated = now;
      json cs = json::array();
      for (auto& c : r.checks) cs.push_back(c.to_json());
      Stmt st(s_.db(),
              "INSERT INTO requirement(id, seq, prompt, title, statement, brief, checks, difficulty, difficulty_why, "
              "kind, priority, depends, scope, status, holder, last_holder, claimed, expires, attempts, recorder, "
              "implemented, implemented_by, commit_hash, landed, question, created, updated, stages) "
              "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'open', '', '', 0, 0, 0, ?, 0, '', '', 0, '', ?, ?, ?)");
      st.bind(1, r.id).bind(2, seqs[i]).bind(3, prompt).bind(4, r.title).bind(5, r.statement).bind(6, r.brief)
          .bind(7, cs.dump()).bind(8, (long long)r.difficulty).bind(9, r.difficulty_why).bind(10, r.kind)
          .bind(11, (long long)r.priority).bind(12, json(r.depends).dump()).bind(13, json(r.scope).dump())
          .bind(14, agent).bind(15, now).bind(16, now).bind(17, r.stages_json().dump()).run();
      pad_add(r.id, agent, "trail", "recorded by " + agent + " from prompt P-" + std::to_string(prompt));
      made.push_back(r.to_json());
    }
    return {{"prompt", prompt}, {"requirements", made}};
  }

  // True when to can be reached from from's dependencies.
  bool reaches(const std::string& from, const std::string& to, const std::map<std::string, std::vector<std::string>>& extra) {
    std::set<std::string> seen;
    std::vector<std::string> todo;
    auto deps = [&](const std::string& id) {
      auto it = extra.find(id);
      if (it != extra.end()) return it->second;
      auto r = find(id);
      return r ? r->depends : std::vector<std::string>{};
    };
    for (auto& d : deps(from)) todo.push_back(d);
    while (!todo.empty()) {
      std::string id = todo.back();
      todo.pop_back();
      if (id == to) return true;
      if (!seen.insert(id).second) continue;
      for (auto& d : deps(id)) todo.push_back(d);
    }
    return false;
  }

  json list(const json& q) {
    std::string status = q.value("status", ""), agent = q.value("agent", "");
    bool everything = q.value("all", false);
    long long prompt = q.value("prompt", 0LL);
    json rows = json::array();
    std::map<std::string, int> counts;
    for (auto& r : all()) {
      ++counts[r.status];
      if (prompt && r.prompt != prompt) continue;
      if (!status.empty()) {
        if (r.status != status) continue;
      } else if (!everything && (r.status == "dropped" || (r.status == "implemented" && r.landed))) {
        continue;  // finished business
      }
      json j = brief_row(r);
      if (r.status == "open") {
        auto w = waiting_on(r, agent);
        if (w.empty()) {
          std::string why = cannot(r, r.next_work(), who(q));
          if (!why.empty()) w.push_back(why);
        }
        j["ready"] = w.empty();
        if (!w.empty()) j["waiting_on"] = w;
      }
      rows.push_back(j);
    }
    return {{"requirements", rows}, {"counts", counts}, {"policy", policy()}};
  }

  // ---- claiming and keeping open ----

  json claim(const json& q) {
    std::string agent = q.value("agent", ""), id = q.value("id", ""), me = who(q);
    if (agent.empty()) throw std::runtime_error("a claim needs the agent it is for");
    int lo = q.value("min_difficulty", 0), hi = q.value("max_difficulty", 0);
    std::set<std::string> wanted;
    for (auto& w : strings_of(q.value("work", json::array()))) {
      if (w != "build" && w != "tests" && w != "evaluate")
        throw std::runtime_error("there is no kind of work '" + w + "': build, tests or evaluate");
      wanted.insert(w);
    }
    if (auto mine = held_by(agent)) {
      if (!id.empty() && id != mine->id)
        throw std::runtime_error("you hold " + mine->id + " (" + mine->title + ") open, and an agent works on one "
                                 "requirement at a time: finish your part of it (hs req done), or give it up with a "
                                 "handoff note (hs req release -m \"...\"), then take " + id);
      // Asked again (a restart with the same name): the same one, kept open.
      touch(*mine);
      json j = view(*mine);
      j["resumed"] = true;
      j["work"] = mine->work;
      return j;
    }
    Requirement r;
    std::string work;
    if (!id.empty()) {
      r = need(id);
      if (r.status != "open") throw std::runtime_error(r.id + " cannot be claimed: it is " + state_text(r));
      auto w = waiting_on(r, agent);
      if (!w.empty()) {
        std::string list;
        for (auto& x : w) list += (list.empty() ? "" : ", ") + x;
        throw std::runtime_error(r.id + " cannot be started yet: it depends on " + list +
                                 ". A requirement is served once what it depends on is implemented and on the "
                                 "shared branch (verified and pushed)");
      }
      work = work_for(r, wanted);
      if (work.empty())
        throw std::runtime_error(r.id + " is " + state_text(r) + ", which is not a kind of work you asked for");
      std::string why = cannot(r, work, me);
      if (!why.empty()) throw std::runtime_error(r.id + " is " + state_text(r) + ", but not by you now: " + why);
    } else {
      json waiting = json::array();
      int outside = 0, open = 0, other_work = 0;
      struct Offer {
        Requirement r;
        std::string work;
        int rank;
      };
      std::vector<Offer> offers;
      for (auto& c : all("WHERE status = 'open'")) {
        ++open;
        if ((lo > 0 && c.difficulty < lo) || (hi > 0 && c.difficulty > hi)) {
          ++outside;
          continue;
        }
        auto w = waiting_on(c, agent);
        if (!w.empty()) {
          waiting.push_back({{"id", c.id}, {"title", c.title}, {"waiting_on", w}});
          continue;
        }
        std::string k = work_for(c, wanted);
        if (k.empty()) {
          ++other_work;
          continue;
        }
        std::string why = cannot(c, k, me);
        if (!why.empty()) {
          waiting.push_back({{"id", c.id}, {"title", c.title}, {"waiting_on", json::array({"to be evaluated: " + why})}});
          continue;
        }
        offers.push_back({c, k, k == "evaluate" ? 2 : k == "tests" ? 1 : 0});
      }
      if (offers.empty()) {
        int held = 0, blocked = 0;
        for (auto& c : all("WHERE status IN ('claimed', 'blocked')")) (c.status == "claimed" ? held : blocked)++;
        std::string why = open == 0 ? "no requirement is open" : "no open requirement can be worked on by you now";
        if (outside) why += "; " + std::to_string(outside) + " are outside the difficulty you asked for";
        if (other_work) why += "; " + std::to_string(other_work) + " need a kind of work you did not ask for";
        if (!waiting.empty()) why += "; " + std::to_string(waiting.size()) + " wait (see waiting)";
        if (held) why += "; " + std::to_string(held) + " are held by other agents";
        if (blocked) why += "; " + std::to_string(blocked) + " are blocked on a question for a person";
        return {{"none", true}, {"why", why}, {"waiting", waiting}, {"outside_difficulty", outside},
                {"other_work", other_work}, {"held_by_others", held}, {"blocked", blocked}};
      }
      // Highest priority; then what is nearest to done, so work is finished
      // before more is started; then the oldest.
      std::stable_sort(offers.begin(), offers.end(), [](const Offer& a, const Offer& b) {
        return a.r.priority != b.r.priority ? a.r.priority > b.r.priority : a.rank > b.rank;
      });
      r = offers[0].r, work = offers[0].work;
    }
    long long now = now_seconds();
    r.status = "claimed";
    r.holder = agent;
    r.work = work;
    r.claimed = now;
    r.expires = now + window();
    r.attempts += 1;
    if (work == "evaluate") clear_verdicts(r);  // a verdict is this evaluator's, on what is there now
    save(r);
    pad_add(r.id, agent, "trail", "claimed by " + agent + " to " + doing_text(work) + " (claim " + std::to_string(r.attempts) + ")");
    json j = view(r);
    j["resumed"] = false;
    j["work"] = work;
    return j;
  }

  json keep(const json& q) {
    Requirement r = held_for(q, "keep");
    touch(r);
    return {{"id", r.id}, {"expires", r.expires}, {"expires_in_seconds", window()}, {"until", format_time(r.expires)}};
  }

  json gate(const json& q) {
    json j = policy();
    j["held"] = "";
    if (auto r = held_by(q.value("agent", ""))) {
      touch(*r);
      j["held"] = r->id;
      j["work"] = r->work;
      j["expires"] = r->expires;
    }
    return j;
  }

  // ---- the work on one ----

  json note(const json& q) {
    std::string agent = q.value("agent", ""), text = trim(q.value("text", ""));
    if (text.empty()) throw std::runtime_error("a note needs its text");
    if (text.size() > 20000) throw std::runtime_error("a note is at most 20000 characters: keep the pad to what the next agent needs");
    Requirement r;
    if (q.value("id", "").empty()) r = held_for(q, "note on");
    else r = need(q.value("id", ""));
    if (r.status == "claimed" && r.holder == agent) touch(r);
    return {{"id", r.id}, {"note", pad_add(r.id, agent, "note", text)}};
  }

  ReqCheck& check_of(Requirement& r, const json& q) {
    int n = q.value("n", 0);
    if (n < 1 || n > (int)r.checks.size())
      throw std::runtime_error(r.id + " has " + std::to_string(r.checks.size()) + " checks: say which (1 to " +
                               std::to_string(r.checks.size()) + ")");
    return r.checks[n - 1];
  }

  // The tests that prove a check, named by whoever builds it or writes its tests.
  json tests(const json& q) {
    Requirement r = held_for(q, "name the tests of");
    if (r.work == "evaluate")
      throw std::runtime_error("you hold " + r.id + " to evaluate it: its tests are named by whoever writes them. If "
                               "a check has the wrong tests, or too few, reject it (to tests) with what you found");
    ReqCheck& c = check_of(r, q);
    auto names = strings_of(q.value("tests", json::array()));
    if (names.empty())
      throw std::runtime_error("name at least one test definition for check " + std::to_string(q.value("n", 0)) + ": " + c.text);
    c.tests = names;
    r.expires = now_seconds() + window();
    save(r);
    std::string list;
    for (auto& t : names) list += (list.empty() ? "" : ", ") + t;
    pad_add(r.id, q.value("agent", ""), "trail",
            q.value("agent", "") + " named the tests of check " + std::to_string(q.value("n", 0)) + ": " + list);
    return view(r);
  }

  // The evaluator ran tests: what each did is kept with the requirement.
  json ran(const json& q) {
    Requirement r = held_for(q, "record a test run of");
    std::string agent = q.value("agent", "");
    if (r.work != "evaluate")
      throw std::runtime_error("the run that counts for " + r.id + " is its evaluator's. Run your tests as you work "
                               "(hs_verify); finish your part (hs req done) and another agent evaluates it");
    long long now = now_seconds();
    int passed = 0;
    std::string failed;
    for (auto& t : q.value("results", json::array())) {
      if (!t.is_object() || t.value("test", "").empty()) continue;
      std::string status = t.value("status", ""), output = t.value("output", "");
      if (output.size() > 4000) output = output.substr(0, 4000) + "\n...";
      r.run[t.value("test", "")] = {{"status", status}, {"time", now}, {"output", output}};
      if (status == "passed") ++passed;
      else failed += (failed.empty() ? "" : ", ") + t.value("test", "") + " (" + (status.empty() ? "not run" : status) + ")";
    }
    r.expires = now + window();
    save(r);
    pad_add(r.id, agent, "trail",
            agent + " ran its tests: " + std::to_string(passed) + " passed" + (failed.empty() ? "" : "; not passed: " + failed));
    return view(r);
  }

  // The evaluator's verdict on one check.
  json check(const json& q) {
    Requirement r = held_for(q, "judge a check of");
    std::string agent = q.value("agent", "");
    if (r.work != "evaluate")
      throw std::runtime_error("the checks of " + r.id + " are judged by its evaluator, not by who " +
                               (r.work == "tests" ? "writes its tests" : "builds it") + ". Finish your part (hs req "
                               "done): another agent then runs the tests and gives the verdict on every check");
    ReqCheck& c = check_of(r, q);
    std::string n = std::to_string(q.value("n", 0));
    bool met = q.value("met", true);
    std::string evidence = trim(q.value("evidence", ""));
    if (met) {
      if (c.tests.empty())
        throw std::runtime_error("check " + n + " of " + r.id + " has no tests, so nothing shows it: it does not pass. "
                                 "Reject the requirement (to tests) saying so");
      std::string good, bad;
      for (auto& t : c.tests) {
        std::string status = r.run.contains(t) ? r.run[t].value("status", "") : "";
        if (status == "passed") good += (good.empty() ? "" : ", ") + t;
        else bad += (bad.empty() ? "" : ", ") + t + " (" + (status.empty() ? "not run by you" : status) + ")";
      }
      if (!bad.empty())
        throw std::runtime_error("check " + n + " of " + r.id + " cannot pass: " + bad + ". Its tests must pass in a "
                                 "run of your own (hs req run; hs_requirement_update run): what another agent saw "
                                 "does not count. If a test fails, the check fails: say so (hs req check " + n +
                                 " --fail --evidence \"...\")");
      evidence = "passed: " + good + " (run by " + agent + ")" + (evidence.empty() ? "" : ". " + evidence);
    } else if (thin(evidence, 10, 2)) {
      throw std::runtime_error("a check that fails needs what was found: which test failed and how, or why its tests "
                               "do not show what the check says. Check " + n + ": " + c.text);
    }
    c.met = met;
    c.evidence = evidence;
    c.by = agent;
    c.time = now_seconds();
    r.expires = now_seconds() + window();
    save(r);
    return view(r);
  }

  json change(const json& q) {
    Requirement r = held_for(q, "record a change of");
    if (r.work == "evaluate")
      throw std::runtime_error("you hold " + r.id + " to evaluate it, and an evaluation changes nothing of it. If "
                               "something must change, reject it with what you found (hs req reject)");
    std::string commit = q.value("commit", "");
    if (commit.empty()) throw std::runtime_error("a change is recorded by its commit");
    Stmt st(s_.db(), "INSERT OR IGNORE INTO req_change(req, commit_hash, agent, time, summary, names, landed) "
                     "VALUES (?, ?, ?, ?, ?, ?, 0)");
    st.bind(1, r.id).bind(2, commit).bind(3, q.value("agent", "")).bind(4, now_seconds())
        .bind(5, first_line(q.value("summary", ""), 300)).bind(6, q.value("names", json::array()).dump()).run();
    touch(r);
    return {{"id", r.id}, {"commit", commit}, {"changes", changes_of(r.id)}};
  }

  // The holder finished its piece of the work.
  json done(const json& q) {
    Requirement r = held_for(q, "finish your part of");
    std::string work = r.work;
    json j = work == "tests" ? tests_done(r, q) : work == "evaluate" ? evaluated(r, q) : built(r, q);
    j["done"] = work;
    return j;
  }

  // What the client found when it looked the checks' tests up in its store.
  static std::string tests_not_in_store(const json& q) {
    if (!q.value("tests_checked", false))
      throw std::runtime_error("the tests of a requirement are looked up in the store of whoever finishes: use hs req "
                               "done (hs_requirement_update done)");
    std::string missing;
    for (auto& t : strings_of(q.value("missing_tests", json::array()))) missing += (missing.empty() ? "" : ", ") + t;
    return missing;
  }

  json built(Requirement& r, const json& q) {
    std::string agent = q.value("agent", ""), summary = trim(q.value("summary", ""));
    long long changes = 0;
    {
      Stmt st(s_.db(), "SELECT COUNT(*) FROM req_change WHERE req = ? AND id > ?");
      st.bind(1, r.id).bind(2, r.since);
      if (st.step()) changes = st.integer(0);
    }
    bool none = q.value("no_change", false);
    if (changes == 0 && !none)
      throw std::runtime_error(r.id + " has no change on record" + (r.round > 1 ? " since it was sent back" : "") +
                               ": commit what you made for it (each commit made while you hold it is recorded), "
                               "then finish. If it was met already and nothing had to change, say so: no_change with "
                               "a summary of what you found");
    if (changes == 0 && thin(summary, 20, 4))
      throw std::runtime_error("finishing without a change needs a summary: what you found that already meets it");
    long long now = now_seconds();
    r.built = now;
    r.built_by = agent;
    add_worker(r, who(q));
    // The builder may have written the tests as well: then that piece is done too.
    bool with_tests = false;
    if (!r.tested && checks_without_tests(r).empty() && q.value("tests_checked", false) &&
        strings_of(q.value("missing_tests", json::array())).empty()) {
      r.tested = now;
      r.tests_by = agent;
      with_tests = true;
    }
    let_go(r);
    save(r);
    pad_add(r.id, agent, "trail",
            "built by " + agent + (changes == 0 ? " without a change" : "") + (summary.empty() ? "" : ": " + summary) +
                (with_tests ? ". Its tests are written too" : r.tested ? "" : ". Its tests are still to be written"));
    return view(r);
  }

  json tests_done(Requirement& r, const json& q) {
    std::string agent = q.value("agent", ""), summary = trim(q.value("summary", ""));
    std::string lacking = checks_without_tests(r);
    if (!lacking.empty())
      throw std::runtime_error("the tests of " + r.id + " are not written while a check has none. Write a test for "
                               "each (hs_add_def), commit, and name it (hs req tests <n> <test>...; "
                               "hs_requirement_update tests):" + lacking);
    std::string missing = tests_not_in_store(q);
    if (!missing.empty())
      throw std::runtime_error("these tests of " + r.id + " are not test definitions in the store: " + missing +
                               ". Write them and commit, or name the right ones (hs req tests <n> <test>...)");
    size_t count = 0;
    for (auto& c : r.checks) count += c.tests.size();
    r.tested = now_seconds();
    r.tests_by = agent;
    add_worker(r, who(q));
    let_go(r);
    save(r);
    pad_add(r.id, agent, "trail",
            "tests written by " + agent + ": " + std::to_string(count) + " for " + std::to_string(r.checks.size()) +
                " check(s)" + (summary.empty() ? "" : ": " + summary));
    return view(r);
  }

  json evaluated(Requirement& r, const json& q) {
    std::string agent = q.value("agent", ""), summary = trim(q.value("summary", ""));
    std::string open, failed;
    for (size_t i = 0; i < r.checks.size(); ++i) {
      const ReqCheck& c = r.checks[i];
      std::string line = "\n  " + std::to_string(i + 1) + ". " + c.text;
      if (!c.time || c.by != agent) open += line;
      else if (!c.met) failed += line + " - " + c.evidence;
    }
    if (!open.empty())
      throw std::runtime_error(r.id + " is not evaluated while a check has no verdict. Run its tests (hs req run), "
                               "read what each test does, and judge every check (hs req check <n>, or hs req check "
                               "<n> --fail --evidence \"...\"):" + open);
    if (!failed.empty())
      throw std::runtime_error(r.id + " does not pass:" + failed + "\nSend it back with what you found, to be built "
                               "or tested again: hs req reject --to build|tests|both -m \"...\" "
                               "(hs_requirement_update reject)");
    std::string why = cannot(r, "evaluate", who(q));
    if (!why.empty()) throw std::runtime_error(r.id + " cannot be passed now: " + why);
    std::string last;
    {
      Stmt st(s_.db(), "SELECT commit_hash FROM req_change WHERE req = ? ORDER BY id DESC LIMIT 1");
      st.bind(1, r.id);
      if (st.step()) last = st.text(0);
    }
    long long now = now_seconds();
    let_go(r);
    r.status = "implemented";
    r.implemented = now;
    r.implemented_by = r.built_by;
    r.evaluated_by = agent;
    r.commit = last;
    r.landed = now;  // it was evaluated on the shared branch
    save(r);
    std::string text = "implemented: built by " + r.built_by + ", tests by " + r.tests_by + ", evaluated by " + agent +
                       (last.empty() ? ", without a change" : ", commit #" + short_hash(last)) +
                       (summary.empty() ? "" : ": " + summary);
    pad_add(r.id, agent, "trail", text);
    std::set<std::string> told{agent, ""};
    for (auto& to : {r.recorder, r.built_by, r.tests_by})
      if (told.insert(to).second) emit(to, "requirement_implemented", r, text);
    return view(r);
  }

  // The evaluator sends it back: something must be built or tested again.
  json reject(const json& q) {
    Requirement r = held_for(q, "reject");
    std::string agent = q.value("agent", ""), to = q.value("to", ""), findings = trim(q.value("findings", ""));
    if (r.work != "evaluate")
      throw std::runtime_error("only its evaluator rejects " + r.id + ", and you hold it to " + doing_text(r.work) +
                               ". If you cannot finish, release it with a handoff note");
    if (to != "build" && to != "tests" && to != "both")
      throw std::runtime_error("say what must be done again (to): build - the code does not do what a check says; "
                               "tests - a test is missing, wrong, or does not show what its check says; both");
    if (thin(findings, 20, 4))
      throw std::runtime_error("rejecting " + r.id + " needs what you found, for whoever does it again: what failed, "
                               "with which input, what was expected and what came");
    std::string verdicts;
    for (size_t i = 0; i < r.checks.size(); ++i)
      if (r.checks[i].time)
        verdicts += "\n  " + std::to_string(i + 1) + ". [" + (r.checks[i].met ? "passed" : "FAILED") + "] " +
                    r.checks[i].text + (r.checks[i].met ? "" : " - " + r.checks[i].evidence);
    std::string builder = r.built_by, tester = r.tests_by;
    if (to != "tests") r.built = 0;
    if (to != "build") r.tested = 0;
    int round = r.round;
    r.round += 1;
    r.since = last_change();
    clear_verdicts(r);
    let_go(r);
    save(r);
    std::string again = to == "both" ? "built and tested" : to == "build" ? "built" : "tested";
    pad_add(r.id, agent, "note", "evaluation " + std::to_string(round) + " did not pass; to be " + again + " again. " +
                                     findings + verdicts);
    pad_add(r.id, agent, "trail", "rejected by " + agent + ": to be " + again + " again");
    std::set<std::string> told{agent, ""};
    for (auto& w : {to != "tests" ? builder : std::string(), to != "build" ? tester : std::string(), r.recorder})
      if (told.insert(w).second) emit(w, "requirement_rejected", r, "to be " + again + " again: " + findings);
    return view(r);
  }

  json release(const json& q) {
    std::string agent = q.value("agent", ""), handoff = trim(q.value("note", ""));
    bool force = q.value("force", false);
    Requirement r;
    if (force && !q.value("id", "").empty()) {
      r = need(q.value("id", ""));
      if (r.status != "claimed") throw std::runtime_error(r.id + " is not held by anyone: it is " + state_text(r));
    } else {
      r = held_for(q, "release");
    }
    if (thin(handoff, 20, 4))
      throw std::runtime_error("releasing " + r.id + " needs a handoff note for whoever takes it next: what is done, "
                               "what is not, where to start" + (r.holder == agent ? "" : " (or why you take it from " + r.holder + ")"));
    std::string was = r.holder, doing = doing_text(r.work);
    let_go(r);
    save(r);
    pad_add(r.id, agent, "note", "handoff: " + handoff);
    pad_add(r.id, agent, "trail", (was == agent ? "released by " + agent : agent + " took it from " + was) +
                                      " (it was held to " + doing + ")");
    if (was != agent) emit(was, "requirement_released", r, agent + " released your claim on " + r.id + ": " + handoff);
    return view(r);
  }

  json block(const json& q) {
    std::string agent = q.value("agent", ""), question = trim(q.value("question", ""));
    Requirement r;
    if (q.value("id", "").empty()) r = held_for(q, "block");
    else r = need(q.value("id", ""));
    if (r.status == "claimed" && r.holder != agent)
      throw std::runtime_error(r.id + " is " + state_text(r) + ": only its holder blocks it");
    if (r.status != "open" && r.status != "claimed")
      throw std::runtime_error(r.id + " cannot be blocked: it is " + state_text(r));
    if (thin(question, 20, 4))
      throw std::runtime_error("blocking " + r.id + " needs the question a person must answer before anyone can go "
                               "on, with what you tried and what the choices are");
    let_go(r);
    r.status = "blocked";
    r.question = question;
    save(r);
    pad_add(r.id, agent, "trail", "blocked by " + agent + ", waiting for an answer: " + question);
    if (r.recorder != agent) emit(r.recorder, "requirement_blocked", r, question);
    return view(r);
  }

  json unblock(const json& q) {
    std::string agent = q.value("agent", ""), answer = trim(q.value("answer", ""));
    Requirement r = need(q.value("id", ""));
    if (r.status != "blocked") throw std::runtime_error(r.id + " is not blocked: it is " + state_text(r));
    if (thin(answer, 10, 2)) throw std::runtime_error("unblocking " + r.id + " needs the answer to: " + r.question);
    pad_add(r.id, agent, "note", "answer to \"" + r.question + "\": " + answer);
    pad_add(r.id, agent, "trail", "unblocked by " + agent);
    r.status = "open";
    r.question.clear();
    save(r);
    if (!r.last_holder.empty() && r.last_holder != agent)
      emit(r.last_holder, "requirement_unblocked", r, answer);
    return view(r);
  }

  json drop(const json& q) {
    std::string agent = q.value("agent", ""), reason = trim(q.value("reason", ""));
    Requirement r = need(q.value("id", ""));
    if (r.status == "implemented") throw std::runtime_error(r.id + " is implemented: reopen it if it is wrong");
    if (r.status == "dropped") return view(r);
    if (r.status == "claimed" && r.holder != agent)
      throw std::runtime_error(r.id + " is " + state_text(r) + ": have it released first");
    if (thin(reason, 10, 2)) throw std::runtime_error("dropping " + r.id + " needs the reason");
    let_go(r);
    r.status = "dropped";
    save(r);
    pad_add(r.id, agent, "trail", "dropped by " + agent + ": " + reason);
    return view(r);
  }

  json reopen(const json& q) {
    std::string agent = q.value("agent", ""), reason = trim(q.value("reason", ""));
    Requirement r = need(q.value("id", ""));
    if (r.status != "implemented" && r.status != "dropped")
      throw std::runtime_error(r.id + " is not closed: it is " + state_text(r));
    if (thin(reason, 10, 2)) throw std::runtime_error("reopening " + r.id + " needs the reason: what is wrong or missing");
    std::string was = state_text(r);
    // Wrong although it passed: its code and its tests are both to be looked at again.
    bool closed = r.status == "implemented";
    r.status = "open";
    r.implemented = 0, r.landed = 0;
    r.implemented_by.clear();
    r.evaluated_by.clear();
    r.commit.clear();
    if (closed) {
      r.built = 0, r.tested = 0;
      r.round += 1;
      r.since = last_change();
    }
    clear_verdicts(r);
    save(r);
    pad_add(r.id, agent, "trail", "reopened by " + agent + " (it was " + was + "): " + reason);
    return view(r);
  }

  json amend(const json& q) {
    std::string agent = q.value("agent", "");
    Requirement r = need(q.value("id", ""));
    if (r.status == "claimed" && r.holder != agent)
      throw std::runtime_error(r.id + " is " + state_text(r) + ": its holder amends it, or put what you know on its pad (hs req note)");
    if (r.status == "implemented" || r.status == "dropped")
      throw std::runtime_error(r.id + " is " + state_text(r) + ": reopen it to change it");
    json f = q.value("fields", json::object());
    std::string changed;
    auto text_field = [&](const char* key, std::string& into) {
      if (!f.contains(key) || !f[key].is_string()) return;
      into = trim(f[key].get<std::string>());
      changed += std::string(changed.empty() ? "" : ", ") + key;
    };
    text_field("title", r.title);
    text_field("statement", r.statement);
    text_field("brief", r.brief);
    text_field("difficulty_why", r.difficulty_why);
    text_field("kind", r.kind);
    if (f.contains("difficulty") && f["difficulty"].is_number_integer())
      r.difficulty = f["difficulty"].get<int>(), changed += std::string(changed.empty() ? "" : ", ") + "difficulty";
    if (f.contains("priority") && f["priority"].is_number_integer())
      r.priority = f["priority"].get<int>(), changed += std::string(changed.empty() ? "" : ", ") + "priority";
    if (f.contains("scope")) r.scope = strings_of(f["scope"]), changed += std::string(changed.empty() ? "" : ", ") + "scope";
    if (f.contains("depends")) {
      r.depends = strings_of(f["depends"]);
      for (auto& d : r.depends) {
        if (d == r.id || !find(d)) throw std::runtime_error(r.id + " cannot depend on " + d + ": not another requirement");
      }
      if (reaches(r.id, r.id, {{r.id, r.depends}}))
        throw std::runtime_error(r.id + " would depend on itself through the others");
      changed += std::string(changed.empty() ? "" : ", ") + "depends";
    }
    if (f.contains("checks")) {
      // A check that reads as before keeps what was found for it.
      std::vector<ReqCheck> before = r.checks;
      r.checks.clear();
      json cs = f["checks"].is_array() ? f["checks"] : json::array({f["checks"]});
      for (auto& c : cs) {
        ReqCheck n = ReqCheck::from_json(c);
        n.met = false, n.evidence.clear(), n.by.clear(), n.time = 0;
        // A check that reads as before keeps its tests, unless others are named.
        for (auto& o : before)
          if (o.text == n.text && (n.tests.empty() || n.tests == o.tests)) n = o;
        r.checks.push_back(n);
      }
      if (r.tested && !checks_without_tests(r).empty()) r.tested = 0;  // a new check has no tests yet
      changed += std::string(changed.empty() ? "" : ", ") + "checks";
    }
    if (changed.empty())
      throw std::runtime_error("nothing to amend: give fields (title, statement, brief, checks, difficulty, "
                               "difficulty_why, kind, priority, depends, scope)");
    std::string wrong;
    for (auto& problem : problems_of(r)) wrong += "\n  " + problem;
    if (!wrong.empty()) throw std::runtime_error("not amended:" + wrong + "\n" + kRequirementGuide);
    if (r.status == "claimed") r.expires = now_seconds() + window();
    save(r);
    pad_add(r.id, agent, "trail", "amended by " + agent + ": " + changed);
    if (r.status == "claimed" && r.holder != agent) emit(r.holder, "requirement_amended", r, changed);
    return view(r);
  }

  // ---- landing ----

  // These commits reached the shared branch: the changes they are land, and
  // a requirement that is implemented with every change landed has landed.
  json land(const json& q) {
    std::set<std::string> commits;
    for (auto& c : q.value("commits", json::array()))
      if (c.is_string()) commits.insert(c.get<std::string>());
    long long now = now_seconds();
    std::set<std::string> touched;
    {
      std::vector<std::pair<long long, std::string>> rows;
      Stmt st(s_.db(), "SELECT id, commit_hash, req FROM req_change WHERE landed = 0");
      while (st.step())
        if (commits.count(st.text(1))) rows.push_back({st.integer(0), st.text(2)});
      for (auto& [id, req] : rows) {
        Stmt up(s_.db(), "UPDATE req_change SET landed = ? WHERE id = ?");
        up.bind(1, now).bind(2, id).run();
        touched.insert(req);
      }
    }
    int n = 0;
    json ids = json::array();
    for (auto& id : touched) {
      auto r = find(id);
      if (!r || r->status != "implemented" || r->landed) continue;
      Stmt left(s_.db(), "SELECT COUNT(*) FROM req_change WHERE req = ? AND landed = 0");
      left.bind(1, id);
      if (left.step() && left.integer(0) > 0) continue;
      r->landed = now;
      save(*r);
      pad_add(id, "", "trail", "landed: its change is on the shared branch");
      if (!r->recorder.empty()) emit(r->recorder, "requirement_landed", *r, "its change is on the shared branch");
      ids.push_back(id);
      ++n;
    }
    return {{"landed", n}, {"requirements", ids}};
  }

  json unlanded() {
    json out = json::array();
    Stmt st(s_.db(), "SELECT DISTINCT commit_hash FROM req_change WHERE landed = 0");
    while (st.step()) out.push_back(st.text(0));
    return {{"commits", out}};
  }

  // A push brings these commits. With require = "block" each must be a
  // recorded change of a requirement.
  json push_check(const json& q) {
    if (cfg_.require != "block") return {{"ok", true}, {"require", cfg_.require}};
    std::string missing;
    int n = 0;
    for (auto& c : q.value("commits", json::array())) {
      if (!c.is_string()) continue;
      Stmt st(s_.db(), "SELECT 1 FROM req_change WHERE commit_hash = ? LIMIT 1");
      st.bind(1, c.get<std::string>());
      if (st.step()) continue;
      if (n++ < 5) missing += (missing.empty() ? "" : ", ") + ("#" + short_hash(c.get<std::string>()));
    }
    if (n)
      throw std::runtime_error("push: " + std::to_string(n) + (n == 1 ? " commit is" : " commits are") +
                               " not recorded under a requirement (" + missing + (n > 5 ? ", ..." : "") +
                               "). This project builds only from requirements ([requirements] require = \"block\"): "
                               "claim the requirement the work was for and record each commit (hs req change "
                               "<commit>), then push");
    return {{"ok", true}, {"require", cfg_.require}};
  }

  Store& s_;
  ReqSettings cfg_;
};

}  // namespace

json requirements_call(Store& s, const ReqSettings& cfg, const json& q) { return Book(s, cfg).call(q); }

json requirements_peek(Store& s, const std::string& id) {
  {
    Stmt st(s.db(), "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'requirement'");
    if (!st.step()) return {{"requirements", json::array()}, {"absent", true}};
  }
  return Book(s, ReqSettings{}).peek(id);
}

// ---- for the agent a Repo acts as ----------------------------------------------

namespace {

// The hub of this project is older than requirements.
struct RequirementsUnavailable : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct GateSeen {
  ReqGate gate;
  long long until = 0;
};
std::mutex g_gate_mu;
std::map<std::string, GateSeen> g_gate_seen;

std::string gate_key(Repo& repo) { return to_generic(repo.hs_dir()) + "\n" + repo.agent(); }

const char* kPad =
    "Write to its scratch pad as you go (hs_requirement_note; hs req note): your plan, what you found, what is "
    "done, what is next - whatever an agent with an empty context would need to carry on, because that agent may "
    "be you after a restart. If you cannot go on, do not sit on it: release it with a handoff note, or block it "
    "with the question a person must answer.";

const char* kBuildWork =
    "You hold it to BUILD it: make the code do what the statement and every check say. Work the usual cycle "
    "(hs_context, hs_lock, hs_edit_def or hs_add_def, hs_verify, hs_commit): every commit you make while you hold "
    "it is recorded as a change of this requirement. You do not mark the checks: another agent runs the tests and "
    "judges them. You may write the tests that prove the checks yourself - add them, commit, and name them for "
    "each check (hs_requirement_update tests; hs req tests <n> <test>...) - or leave them to another agent. When "
    "the code is committed, finish your part (hs_requirement_update done; hs req done) and push. ";

const char* kTestsWork =
    "You hold it to WRITE ITS TESTS: for every check, one or more test definitions that pass only if the check "
    "is true - the input the check names, the output it expects, the error for the bad case. Write them from the "
    "checks and the statement, not from what the code happens to do. Add them (hs_add_def), link them to what "
    "they test (hs_link_tests), commit, and name them for each check (hs_requirement_update tests; hs req tests "
    "<n> <test>...). When every check has its tests and they are committed, finish your part "
    "(hs_requirement_update done; hs req done) and push. If the code is there, run them (hs_verify): a test that "
    "fails because the code is wrong stays as it is - say so on the pad; the evaluator will send the code back. ";

const char* kEvaluateWork =
    "You hold it to EVALUATE it: you did not build it and did not write its tests, and nothing counts but what "
    "you see. Pull first, so you have the shared branch. Run its tests yourself (hs_requirement_update run; hs "
    "req run). Read each test: does it show what its check says, or would it pass anyway? Then give your verdict "
    "on every check (hs_requirement_update check; hs req check <n>, or --fail --evidence \"...\"): a check "
    "passes only if its tests passed in your run and really test it. Every check passed: finish "
    "(hs_requirement_update done; hs req done) and the requirement is implemented. Otherwise send it back "
    "(hs_requirement_update reject; hs req reject --to build|tests|both -m \"...\") with what you found: what "
    "failed, with which input, what was expected. You change no code and no test yourself. ";

// The tests the checks name that are not test definitions in this store.
json missing_tests_of(Repo& repo, const Requirement& r) {
  json missing = json::array();
  for (auto& c : r.checks)
    for (auto& t : c.tests) {
      try {
        IndexRow row = resolve_name(repo, t);
        if (!is_test_def(row.file, row.qname, &repo.config())) missing.push_back(t + " (not a test)");
      } catch (std::exception&) {
        missing.push_back(t);
      }
    }
  return missing;
}

}  // namespace

json requirements(Repo& repo, json q) {
  if (!q.contains("agent")) q["agent"] = repo.agent();
  // On a hub, through its MCP endpoint, with a worker key: the key tells apart
  // agents that act under the same work item (who evaluates is not who built).
  if (!q.contains("key")) {
    Actor a = repo.actor();
    if (a.role == "worker" && !a.key_id.empty()) q["key"] = a.key_id;
  }
  try {
    return coordination(repo)->requirements(q);
  } catch (std::exception& e) {
    if (std::string(e.what()).find("unknown coordination call") == std::string::npos) throw;
    throw RequirementsUnavailable("this project's hub does not keep requirements yet: it runs a hashstash from "
                                  "before them (" + remote_url(repo, "origin").value_or("its hub") +
                                  "). They work once the hub is updated; nothing was changed");
  }
}

void forget_requirement_gate() {
  std::lock_guard<std::mutex> g(g_gate_mu);
  g_gate_seen.clear();
}

ReqGate requirement_gate(Repo& repo) {
  // Asking a hub costs a round trip for every save, so what it said is kept
  // for a few seconds: never a refusal, which must end the moment the agent
  // takes a requirement.
  bool hub = coordinated_by_hub(repo);
  std::string key = gate_key(repo);
  long long now = now_seconds();
  if (hub) {
    std::lock_guard<std::mutex> g(g_gate_mu);
    auto it = g_gate_seen.find(key);
    if (it != g_gate_seen.end() && it->second.until > now) return it->second.gate;
  }
  ReqGate gate;
  long long keep = 20;
  try {
    json r = requirements(repo, {{"op", "gate"}});
    gate.require = r.value("require", "off");
    gate.held = r.value("held", "");
    gate.work = r.value("work", "");
    gate.expires = r.value("expires", 0LL);
  } catch (RequirementsUnavailable&) {
    keep = 300;  // an older hub: no requirements there, and it will not grow them in a minute
  } catch (std::exception&) {
    return gate;  // the hub cannot be asked now: it checks what is pushed
  }
  if (hub && !(gate.require == "block" && gate.held.empty())) {
    std::lock_guard<std::mutex> g(g_gate_mu);
    g_gate_seen[key] = {gate, now + keep};
  }
  return gate;
}

std::string require_requirement(Repo& repo, const std::string& what) {
  ReqGate gate = requirement_gate(repo);
  if (gate.held.empty() && gate.require == "block")
    throw RequirementNeeded(
        "refused: " + what + " needs a requirement, and you (" + repo.agent() + ") hold none open. This project "
        "builds only from requirements ([requirements] require = \"block\"): every change is made by an agent that "
        "holds the requirement it is for. Take one: hs_requirement_claim (hs req next) gives you the next open "
        "one, or the one you name. If what you were asked to do is not recorded yet, record the prompt and the "
        "requirements it breaks down into first (hs_requirements_record; hs req record), then claim one. Nothing "
        "was changed.");
  if (gate.work == "evaluate" && gate.require == "block")
    throw RequirementNeeded(
        "refused: " + what + " is a change, and you (" + repo.agent() + ") hold " + gate.held + " to evaluate it. An "
        "evaluator changes no code and no test: if something is wrong, send the requirement back with what you "
        "found (hs_requirement_update reject; hs req reject --to build|tests|both -m \"...\"), and it is given "
        "out again. Nothing was changed.");
  return gate.held;
}

json record_requirements(Repo& repo, const std::string& prompt, const std::string& author, const std::string& source,
                         const json& items) {
  json q = {{"op", "record"}, {"requirements", items}};
  // "P-3" or "3": add to a prompt recorded before.
  std::string p = trim(prompt);
  bool earlier = p.size() > 2 && (p[0] == 'P' || p[0] == 'p') && p[1] == '-' &&
                 p.find_first_not_of("0123456789", 2) == std::string::npos;
  if (earlier) q["prompt_id"] = std::stoll(p.substr(2));
  else q["prompt"] = {{"text", prompt}, {"author", author}, {"source", source}};
  json r = requirements(repo, q);
  r["next"] = "Recorded and open. Each is now handed out as three pieces of work, to agents that ask "
              "(hs_requirement_claim; hs req next): building it, writing the tests of its checks, and - by an "
              "agent that did neither - running those tests and judging every check. It is implemented when that "
              "evaluation passes. Check each reads as a complete work order (hs_requirement; hs req show <id>): "
              "whoever takes it has only what is written there.";
  return r;
}

std::string requirement_id(Repo& repo, const std::string& given) {
  if (!trim(given).empty()) return trim(given);
  ReqGate gate = requirement_gate(repo);
  if (gate.held.empty()) {
    forget_requirement_gate();
    gate = requirement_gate(repo);
  }
  if (gate.held.empty())
    throw std::runtime_error("you (" + repo.agent() + ") hold no requirement open: name one (hs req list shows them), "
                             "or take one (hs req next)");
  return gate.held;
}

json requirement_view(Repo& repo, const std::string& id) {
  return requirements(repo, {{"op", "get"}, {"id", requirement_id(repo, id)}});
}

json claim_requirement(Repo& repo, const std::string& id, int min_difficulty, int max_difficulty,
                       const std::vector<std::string>& work) {
  json r = requirements(repo, {{"op", "claim"}, {"id", trim(id)}, {"min_difficulty", min_difficulty},
                               {"max_difficulty", max_difficulty}, {"work", work}});
  forget_requirement_gate();
  if (r.value("none", false)) {
    r["next"] = "Nothing to take now. Look again later (hs req next --wait <seconds> waits for one), or see what "
                "is there: hs_requirements (hs req list).";
    return r;
  }
  Requirement q = Requirement::from_json(r["requirement"]);
  // It is the agent's work item from here: its locks and requests say what they are for.
  try {
    WorkItem w;
    w.id = q.id;
    w.title = q.title;
    w.kind = q.kind;
    w.priority = q.priority;
    start_work(repo, w);
  } catch (std::exception& e) {
    r["warning"] = std::string("claimed, but it could not be made your work item: ") + e.what();
  }
  // What the agent before left in this store without committing it.
  if (!q.last_holder.empty() && q.last_holder != repo.agent() && q.work != "evaluate") {
    json left = json::array();
    try {
      for (auto& w : work_changes(repo))
        if (w.by == q.last_holder) left.push_back({{"name", w.name}, {"change", w.kind}});
    } catch (std::exception&) {
    }
    if (!left.empty()) {
      r["left_uncommitted"] = {{"by", q.last_holder}, {"changes", left},
                               {"note", q.last_holder + " saved these and never committed them. They are in the "
                                        "working state now: read them (hs_diff), and to take one over lock it and "
                                        "name it in your commit"}};
    }
  }
  long long minutes = std::max(1LL, (q.expires - now_seconds() + 59) / 60);
  std::string next = q.id + " is yours" + (r.value("resumed", false) ? " still" : "") +
                     ", and stays yours for as long as you keep it open: the claim lasts " + std::to_string(minutes) +
                     " minutes and every lock, save, commit and note under it renews it (hs_requirement_update keep "
                     "when you only read or run tests for longer). If it lapses, the requirement goes to the next "
                     "agent that asks, with everything you left. ";
  if (q.attempts > 1 || r.value("resumed", false))
    next += "It was worked on before: read the pad and the changes first, and carry on from there instead of "
            "starting again. ";
  if (q.round > 1 && q.work != "evaluate")
    next += "An evaluation sent it back: what the evaluator found is on the pad, and that is what to put right. ";
  next += q.work == "tests" ? kTestsWork : q.work == "evaluate" ? kEvaluateWork : kBuildWork;
  next += kPad;
  r["next"] = next;
  return r;
}

json set_requirement_tests(Repo& repo, const std::string& id_in, int n, const std::vector<std::string>& tests) {
  std::string id = requirement_id(repo, id_in);
  std::vector<std::string> names;
  for (auto& t : tests) {
    IndexRow row;
    try {
      row = resolve_name(repo, t);
    } catch (std::exception&) {
      throw std::runtime_error(t + " is not in the store: write the test first (hs_add_def), then name it");
    }
    if (!is_test_def(row.file, row.qname, &repo.config()))
      throw std::runtime_error(row.qname + " is not a test definition: name the tests that prove the check");
    if (std::find(names.begin(), names.end(), row.qname) == names.end()) names.push_back(row.qname);
  }
  return requirements(repo, {{"op", "tests"}, {"id", id}, {"n", n}, {"tests", names}});
}

json run_requirement_tests(Repo& repo, const std::string& id_in) {
  std::string id = requirement_id(repo, id_in);
  Requirement r = Requirement::from_json(requirements(repo, {{"op", "get"}, {"id", id}})["requirement"]);
  if (r.status != "claimed" || r.holder != repo.agent() || r.work != "evaluate")
    throw std::runtime_error("hs req run is the evaluator's run of a requirement's tests, and you do not hold " + id +
                             " to evaluate it. Your own tests run with hs verify");
  // Each test once, by the name it has in this store; one that is not here
  // has not passed.
  std::vector<std::string> names;
  json results = json::array();
  std::map<std::string, std::string> asked;  // name in the store -> name in the check
  for (auto& c : r.checks)
    for (auto& t : c.tests) {
      try {
        IndexRow row = resolve_name(repo, t);
        if (!is_test_def(row.file, row.qname, &repo.config())) throw std::runtime_error("not a test");
        if (asked.emplace(row.qname, t).second) names.push_back(row.qname);
      } catch (std::exception&) {
        results.push_back({{"test", t}, {"status", "missing"},
                           {"output", "not a test definition in this store: pull, or it was never committed and pushed"}});
      }
    }
  json report = names.empty() ? json::object() : run_tests(repo, names);
  std::set<std::string> seen;
  for (auto& t : report.value("tests_run", json::array())) {
    std::string name = t.value("test", "");
    seen.insert(name);
    results.push_back({{"test", asked.count(name) ? asked[name] : name}, {"status", t.value("status", "")},
                       {"output", t.value("output", "")}});
  }
  std::string unrun;
  for (auto& w : report.value("warnings", json::array())) unrun += (unrun.empty() ? "" : "; ") + w.value("problem", "");
  for (auto& n : names)
    if (!seen.count(n))
      results.push_back({{"test", asked[n]}, {"status", "not run"},
                         {"output", unrun.empty() ? "the test was not run" : unrun}});
  json out = requirements(repo, {{"op", "ran"}, {"id", id}, {"results", results}});
  out["results"] = results;
  int passed = 0;
  for (auto& t : results) passed += t.value("status", "") == "passed";
  out["next"] = std::to_string(passed) + " of " + std::to_string(results.size()) + " test(s) passed. Now judge every "
                "check: read its tests - do they show what the check says? - and give your verdict "
                "(hs_requirement_update check; hs req check <n>, or --fail --evidence \"...\"). Then finish (done) "
                "if every check passed, or send it back (reject) with what you found.";
  return out;
}

json check_requirement(Repo& repo, const std::string& id_in, int n, bool met, const std::string& evidence) {
  return requirements(repo, {{"op", "check"}, {"id", requirement_id(repo, id_in)}, {"n", n}, {"met", met},
                             {"evidence", trim(evidence)}});
}

json finish_requirement(Repo& repo, const std::string& id_in, const std::string& summary, bool no_change) {
  std::string id = requirement_id(repo, id_in);
  Requirement before = Requirement::from_json(requirements(repo, {{"op", "get"}, {"id", id}})["requirement"]);
  json q = {{"op", "done"}, {"id", id}, {"summary", summary}, {"no_change", no_change}};
  if (before.work != "evaluate") {
    // What is handed on must be there for the next agent: committed, and the
    // tests the checks name must be test definitions in the store.
    std::string mine;
    int n = 0;
    for (auto& w : work_changes(repo))
      if (w.by == repo.agent() && n++ < 8) mine += (mine.empty() ? "" : ", ") + w.name;
    if (n)
      throw std::runtime_error("you have " + std::to_string(n) + " uncommitted change(s) (" + mine + (n > 8 ? ", ..." : "") +
                               "): commit what is final (hs_commit) or undo the rest, then finish. What you hand on "
                               "is what is committed");
    q["tests_checked"] = true;
    q["missing_tests"] = missing_tests_of(repo, before);
  }
  json r = requirements(repo, q);
  forget_requirement_gate();
  std::string push = coordinated_by_hub(repo) ? "hs_verify and hs_push" : "hs_verify";
  Requirement now = Requirement::from_json(r["requirement"]);
  if (now.status == "implemented") {
    try {
      finish_work(repo, id, "done");
    } catch (std::exception&) {
      // the work item is the smaller record; the requirement says it is implemented
    }
    r["next"] = id + " passed your evaluation and is implemented. Take the next piece of work: hs_requirement_claim "
                     "(hs req next).";
    return r;
  }
  leave_work(repo, id);
  std::string rest = now.next_work() == "evaluate"
                         ? "It is built and its tests are written: once its commits are on the shared branch (" + push +
                               "), an agent that did neither is given it to evaluate. That cannot be you."
                         : now.next_work() == "tests"
                               ? "Its tests are still to be written: the next agent that asks is given that - you, if "
                                 "you ask (hs req next), or another. Push your commits (" + push + ") so they have the code."
                               : "It is still to be built: the next agent that asks is given that. Push your commits (" +
                                     push + ") so they have the tests.";
  r["next"] = "Your part of " + id + " is done. " + rest + " Take the next piece of work: hs_requirement_claim (hs req next).";
  return r;
}

json reject_requirement(Repo& repo, const std::string& id_in, const std::string& to, const std::string& findings) {
  std::string id = requirement_id(repo, id_in);
  json r = requirements(repo, {{"op", "reject"}, {"id", id}, {"to", to}, {"findings", findings}});
  forget_requirement_gate();
  leave_work(repo, id);
  r["next"] = id + " is sent back with what you found on its pad, and is handed out again. When it comes back for "
                   "evaluation you may be given it again. Take the next piece of work: hs_requirement_claim (hs req next).";
  return r;
}

json release_requirement(Repo& repo, const std::string& id_in, const std::string& handoff, bool force) {
  std::string id = force ? trim(id_in) : requirement_id(repo, id_in);
  json r = requirements(repo, {{"op", "release"}, {"id", id}, {"note", handoff}, {"force", force}});
  forget_requirement_gate();
  leave_work(repo, r["requirement"].value("id", id));
  r["next"] = "Released: it is open for the next agent, with your note on its pad. Commit what of yours is final "
              "first, or say on the pad what you left uncommitted.";
  return r;
}

std::string record_requirement_commit(Repo& repo, const CommitResult& c, const std::string& message) {
  ReqGate gate = requirement_gate(repo);
  if (gate.held.empty() || gate.work == "evaluate") return "";  // an evaluation changes nothing of it
  json names = json::array();
  for (auto& d : c.diff.defs) {
    if (names.size() >= 200) break;
    names.push_back(d.kind + " " + (d.new_name.empty() ? d.old_name : d.new_name));
  }
  for (auto& f : c.diff.files_added)
    if (names.size() < 200) names.push_back("added " + f);
  for (auto& f : c.diff.files_removed)
    if (names.size() < 200) names.push_back("removed " + f);
  for (auto& f : c.diff.files_glue_changed)
    if (names.size() < 200) names.push_back("module code " + f);
  requirements(repo, {{"op", "change"}, {"id", gate.held}, {"commit", c.commit}, {"summary", message}, {"names", names}});
  return gate.held;
}

int land_requirements(Repo& repo) {
  if (coordinated_by_hub(repo)) return 0;  // the hub says what reached its branches
  auto head = repo.head_commit();
  if (!head) return 0;
  json waiting = requirements(repo, {{"op", "unlanded"}}).value("commits", json::array());
  if (waiting.empty()) return 0;
  std::set<std::string> history;
  std::vector<Hash> todo{*head};
  while (!todo.empty()) {
    Hash h = todo.back();
    todo.pop_back();
    if (h.empty() || !history.insert(h).second) continue;
    for (auto& p : load_commit(repo.store(), h).parents) todo.push_back(p);
  }
  json landed = json::array();
  for (auto& c : waiting)
    if (history.count(c.get<std::string>())) landed.push_back(c);
  if (landed.empty()) return 0;
  return requirements(repo, {{"op", "land"}, {"commits", landed}}).value("landed", 0);
}

// ---- text ------------------------------------------------------------------------

std::string describe_requirement(const json& r) {
  std::string s = r.value("id", "") + "  [" + r.value("status", "") + ", difficulty " +
                  std::to_string(r.value("difficulty", 0)) + ", priority " + std::to_string(r.value("priority", 0)) +
                  ", checks " + (r.contains("checks") && r["checks"].is_string() ? r["checks"].get<std::string>() : "?") +
                  "]  " + r.value("title", "");
  std::string status = r.value("status", "");
  auto doing = [](const std::string& w) { return w == "tests" ? "write its tests" : w == "evaluate" ? "evaluate" : "build"; };
  if (status == "open")
    s += std::string("  (") + (r.value("next_work", "") == "tests" ? "tests to write"
                               : r.value("next_work", "") == "evaluate" ? "to evaluate" : "to build") +
         (r.value("round", 1) > 1 ? ", sent back " + std::to_string(r.value("round", 1) - 1) + "x" : "") + ")";
  if (status == "claimed")
    s += "  (held by " + r.value("holder", "") + " to " + doing(r.value("work", "")) + ", " +
         std::to_string(r.value("expires_in_seconds", 0LL) / 60) + " min left)";
  if (status == "implemented")
    s += "  (built by " + r.value("implemented_by", "") + ", evaluated by " + r.value("evaluated_by", "") + " on " +
         r.value("implemented_on", "") + (r.value("commit", "").empty() ? "" : ", #" + r.value("commit", "")) +
         (r.value("landed", false) ? "" : ", not landed") + ")";
  if (status == "blocked") s += "  (question: " + first_line(r.value("question", ""), 100) + ")";
  if (r.contains("waiting_on")) {
    std::string w;
    for (auto& x : r["waiting_on"]) w += (w.empty() ? "" : ", ") + x.get<std::string>();
    s += "  (waits for " + w + ")";
  }
  return s;
}

std::string requirement_text(const json& v) {
  const json& r = v.at("requirement");
  std::string o = r.value("id", "") + "  " + r.value("title", "") + "\n";
  o += "  state:      " + v.value("state", r.value("status", "")) + "\n";
  o += "  kind:       " + r.value("kind", "") + ", priority " + std::to_string(r.value("priority", 0)) +
       ", claimed " + std::to_string(r.value("attempts", 0)) + " time(s)\n";
  o += "  difficulty: " + std::to_string(r.value("difficulty", 0)) + " of 5: " + r.value("difficulty_why", "") + "\n";
  if (v.contains("prompt"))
    o += "  prompt P-" + std::to_string(v["prompt"].value("id", 0LL)) +
         (v["prompt"].value("author", "").empty() ? "" : " from " + v["prompt"].value("author", "")) + ", " +
         v["prompt"].value("when", "") + ":\n" + indent(trim(v["prompt"].value("text", "")) + "\n", "    ");
  o += "  statement:\n" + indent(r.value("statement", "") + "\n", "    ");
  o += "  checks:\n";
  int n = 0;
  for (auto& c : r.value("checks", json::array())) {
    bool judged = c.value("time", 0LL) != 0;
    o += "    " + std::to_string(++n) + ". [" + (!judged ? "      " : c.value("met", false) ? "passed" : "FAILED") + "] " +
         c.value("text", "") + "\n";
    json run = r.value("run", json::object());
    for (auto& t : c.value("tests", json::array())) {
      std::string name = t.get<std::string>();
      o += "         test: " + name + (run.contains(name) ? "  [" + run[name].value("status", "") + "]" : "") + "\n";
    }
    if (c.value("tests", json::array()).empty()) o += "         test: none yet\n";
    if (!c.value("evidence", "").empty()) o += "         verdict (" + c.value("by", "") + "): " + c.value("evidence", "") + "\n";
  }
  o += "  brief:\n" + indent(r.value("brief", "") + "\n", "    ");
  if (!r.value("scope", json::array()).empty()) {
    std::string s;
    for (auto& x : r["scope"]) s += (s.empty() ? "" : ", ") + x.get<std::string>();
    o += "  scope:      " + s + "\n";
  }
  for (auto& d : v.value("depends", json::array()))
    o += "  depends on: " + d.value("id", "") + " [" + d.value("status", "") +
         (d.value("status", "") == "implemented" ? (d.value("landed", false) ? ", landed" : ", not landed") : "") + "] " +
         d.value("title", "") + "\n";
  for (auto& c : v.value("changes", json::array()))
    o += "  change:     #" + c.value("short", "") + " " + c.value("when", "") + " by " + c.value("agent", "") +
         (c.value("landed", false) ? " (landed)" : "") + ": " + c.value("summary", "") + "\n";
  json pad = v.value("pad", json::array());
  if (!pad.empty()) o += "  scratch pad:\n";
  for (auto& p : pad) {
    bool trail = p.value("kind", "") == "trail";
    o += "    " + p.value("when", "") + " " + (trail ? "-- " : p.value("agent", "") + ": ");
    std::string text = p.value("text", "");
    o += (text.find('\n') == std::string::npos ? text : "\n" + indent(text, "      "));
    if (o.back() != '\n') o += "\n";
  }
  return o;
}

}  // namespace hs
