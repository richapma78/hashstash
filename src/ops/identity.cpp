#include "ops/identity.h"

#include "ops/repo.h"

namespace hs {

using json = nlohmann::json;

json Actor::to_json() const {
  json j = {{"name", name}, {"method", method}, {"verified", verified}};
  if (!role.empty()) j["role"] = role;
  if (!key_id.empty()) j["key"] = key_id;
  if (!issued_by.empty()) j["issued_by"] = issued_by;
  if (!detail.empty()) j["detail"] = detail;
  return j;
}

Actor Actor::from_json(const json& j) {
  Actor a;
  if (!j.is_object()) return a;
  a.name = j.value("name", "");
  a.method = j.value("method", "");
  a.verified = j.value("verified", false);
  a.role = j.value("role", "");
  a.key_id = j.value("key", "");
  a.issued_by = j.value("issued_by", "");
  a.detail = j.value("detail", "");
  return a;
}

Actor Actor::declared(const std::string& name) {
  Actor a;
  a.name = name;
  a.method = "declared";
  return a;
}

std::string Actor::describe() const {
  std::string how;
  if (method == "access_key")
    how = (role.empty() ? std::string("access") : role) + " key " + key_id + ", checked by the hub";
  else if (method == "hub_console") how = "on the hub machine";
  else if (method == "declared") how = "name declared, not verified";
  else how = method + (verified ? ", verified" : ", not verified");
  return name + " (" + how + ")";
}

namespace {

// The [cleanup] who setting, or the authority's default.
std::string policy(const Repo& repo, const char* fallback) {
  const std::string& who = repo.config().cleanup_who;
  return who.empty() ? fallback : who;
}

std::string decide(const std::string& who, const Actor& a, const std::string& action, const char* where) {
  if (who == "anyone") return "";
  if (who != "key" && who != "orchestrator")
    return "[cleanup] who = \"" + who + "\" is not a known setting (anyone | key | orchestrator): " + action +
           " refused until it is fixed";
  if (!a.verified)
    return action + " needs a verified identity " + where + " ([cleanup] who = \"" + who + "\"); this request is from " + a.describe() +
           ". Send an access key (HS_ORCH_KEY or HS_WORK_KEY; X-HS-Key over HTTP), or run it on "
           "the hub machine with hshub cleanup ... --by <name>";
  if (who == "key") return "";
  if (a.method == "hub_console" || a.role == "orchestrator" || a.role == "person") return "";
  return action + " needs an orchestrator key " + where + " ([cleanup] who = \"orchestrator\"); " + a.describe() +
         " is not one";
}

class LocalAuthority : public Authority {
 public:
  std::string refusal(const Repo& repo, const Actor& a, const std::string& action) const override {
    return decide(policy(repo, "anyone"), a, action, "in this store");
  }
};

class HubAuthority : public Authority {
 public:
  std::string refusal(const Repo& repo, const Actor& a, const std::string& action) const override {
    return decide(policy(repo, "orchestrator"), a, action, "on this hub");
  }
};

}  // namespace

const Authority& local_authority() {
  static LocalAuthority a;
  return a;
}

const Authority& hub_authority() {
  static HubAuthority a;
  return a;
}

}  // namespace hs
