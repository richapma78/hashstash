#pragma once
// Who is acting, how that was established, and who may do what.
//
// An agent's name proves nothing: anyone can set HS_AGENT. So every record of a
// sensitive step (a deletion, for now) keeps an Actor: the name it acted under,
// plus how that identity was established and whether a referee checked it.
//
//   method "declared"     the name was only claimed (a local store has no referee)
//   method "access_key"   a hub checked an access key (hub/access.h): verified
//   method "hub_console"  run on the hub machine itself (hshub ...), whose
//                         operator is the root of trust; the name is the one
//                         given with --by
//
// Certificates (a client certificate checked against a trust store, mutual TLS)
// are planned and not built. They slot in here: a new method ("certificate")
// filled in where the request arrives (hshub's actor_for_request, the client's
// apply_access_key), with the subject and fingerprint in `detail`. Nothing that
// consumes an Actor needs to change.
//
// An Authority decides whether an actor may run a step. Local stores and hubs
// use different ones (see local_authority / hub_authority below); a stricter
// one, e.g. certificates only, is another implementation of the same interface.
#include <nlohmann/json.hpp>

#include <string>

namespace hs {

class Repo;

struct Actor {
  std::string name;      // the name it acts under: agent label, work item, person
  std::string method;    // declared | access_key | hub_console (later: certificate)
  bool verified = false; // established by a referee, not just claimed
  std::string role;      // person | orchestrator | worker | "" (none)
  std::string key_id;    // the access key's public id (method access_key)
  std::string issued_by; // who issued that key: "user:<name>" or "key:<id>"
  std::string detail;    // anything else worth keeping: a key's label or scope
  nlohmann::json to_json() const;
  static Actor from_json(const nlohmann::json& j);
  // A name that was only claimed.
  static Actor declared(const std::string& name);
  // Short text for messages: "FEAT-12 (worker key k1, checked by the hub)".
  std::string describe() const;
};

class Authority {
 public:
  virtual ~Authority() = default;
  // Why actor may not run action (e.g. "cleanup"); "" = allowed.
  virtual std::string refusal(const Repo& repo, const Actor& actor, const std::string& action) const = 0;
};

// The policy for a step, from the store's [cleanup] who setting:
//   anyone        any actor, including a merely declared name
//   key           a verified actor (an access key checked by the hub, the hub console)
//   orchestrator  a verified orchestrator or person, or the hub console
// Local stores default to "anyone": there is no referee, so the record says the
// name was only declared. Hubs default to "orchestrator".
const Authority& local_authority();
const Authority& hub_authority();

}  // namespace hs
