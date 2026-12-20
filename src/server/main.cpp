// hshub: the hashstash hub server. Hosts projects, serves the sync protocol,
// shared locks, and the MCP tools over HTTP, and runs background jobs
// (publishing to git) after pushes.
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <map>
#include <algorithm>
#include <mutex>
#include <optional>
#include <thread>

#include "hub/backend.h"
#include "hub/dist.h"
#include "hub/service.h"
#include "hub/workspace.h"
#include "hub/lan.h"
#include "hub/mdns.h"
#include <set>

#include "core/version.h"
#include "mcp/server.h"
#include "ops/migrate.h"
#include "ops/usage.h"
#include "ops/cleanup.h"
#include "ops/identity.h"
#include "ops/query.h"
#include "web/access_ui.h"
#include "web/help.h"
#include "ops/publish.h"
#include "ops/repo.h"
#include "web/ui.h"

using namespace hs;
using json = nlohmann::json;

#include "core/diagnostics.h"
#include "core/diagnostics.h"
namespace {

std::map<std::string, std::string> opts(int argc, char** argv, std::vector<std::string>& pos) {
  std::map<std::string, std::string> o;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--verify-on-push" || a == "--force-cache" || a == "--no-discovery" || a == "--no-mdns" ||
        a == "--no-firewall" || a == "--no-elevate" || a == "--allow-remote" || a == "--import-ignore" ||
        a == "--no-unreachable" || a == "--sizes" || a == "--compact" || a == "--background" ||
        a == "--no-backup" || a == "--json") o[a] = "1";
    else if (starts_with(a, "--") && i + 1 < argc) o[a] = argv[++i];
    else pos.push_back(a);
  }
  return o;
}

std::string get(const std::map<std::string, std::string>& o, const std::string& k, const std::string& d) {
  auto it = o.find(k);
  return it == o.end() ? d : it->second;
}

// Tools that only read: open to anyone with the hub token.
const std::set<std::string> kReadTools = {"hs_status", "hs_state", "hs_files", "hs_read_file", "hs_queue", "hs_find", "hs_list", "hs_view", "hs_context", "hs_graph",
                                          "hs_locks", "hs_tests", "hs_missing_tests", "hs_diff", "hs_show",
                                          "hs_reviews", "hs_test_summary", "hs_log", "hs_history", "hs_requests",
                                          "hs_requirements", "hs_requirement", "hs_tests_pending",
                                          "hs_remotes", "hs_inbox", "hs_cleanup_plan", "hs_deletions",
                                          "hs_version", "hs_update_check", "hs_client_setup"};

// Who a request acts as (ops/identity.h), from what the hub checked: today the
// access key in X-HS-Key; without one, only the name the session declared.
// A client certificate checked against a trust store (mutual TLS) is planned and
// not built; when it is, it is read here: method "certificate", the subject
// and fingerprint in detail, verified once the trust store accepts it. What
// uses the Actor (the authority deciding who may clean up, the deletion
// records) needs no change.
Actor actor_for_request(HubBackend& backend, const Principal& who, const std::string& agent) {
  if (who.role.empty()) return Actor::declared(agent);
  Actor a;
  a.name = who.is_worker() ? who.work : (who.label.empty() ? who.role + " key " + who.key_id : who.label);
  a.method = "access_key";
  a.verified = true;
  a.role = who.role;
  a.key_id = who.key_id;
  json key = backend.key(who.key_id);
  if (key.is_object()) a.issued_by = key.value("issued_by", "");
  if (!who.scope.empty()) a.detail = "scope " + who.scope;
  return a;
}

// Why an MCP tool call over HTTP is refused ("" = allowed).
std::string mcp_refusal(Access& access, const std::string& project, const Principal& who, Repo& repo,
                        const std::string& tool, const json& args) {
  bool reads = kReadTools.count(tool) ||
               (tool == "hs_work" && (args.value("action", "status") == "status" || args.value("action", "") == "list")) ||
               (tool == "hs_git_ignore" && args.value("action", "list") == "list") ||
               (tool == "hs_tests_known" && args.value("action", "list") == "list") ||
               (tool == "hs_tests_env" && args.value("action", "list") == "list");
  if (reads) return "";
  if (who.role.empty())
    return access.required(project) ? "project " + project + " needs an access key to change anything: send your "
                                                             "worker key as the X-HS-Key header (ask your orchestrator)"
                                    : "";
  if (!who.is_worker()) return "";
  if (tool == "hs_work" && args.value("id", who.work) != who.work) return "your key is for work item " + who.work + " only";
  // A worker key is for one piece of work: the requirement it claims, keeps
  // open and finishes is that one. It may note on any pad and record new ones.
  if (tool == "hs_requirement_claim" && args.value("id", "") != who.work)
    return "your key is for " + who.work + ": claim that one (id \"" + who.work + "\")";
  if (tool == "hs_requirement_update" && args.value("id", who.work) != who.work)
    return "your key is for " + who.work + " only";
  std::vector<std::string> names;
  for (const char* k : {"name", "names"})
    if (args.contains(k)) {
      if (args[k].is_string()) names.push_back(args[k]);
      else if (args[k].is_array())
        for (auto& n : args[k]) names.push_back(n.get<std::string>());
    }
  for (auto& n : names) {
    std::string q = starts_with(n, "file:") ? n.substr(5) : n;  // a whole-file lock: scoped by its path
    try {
      q = resolve_name(repo, n).qname;
    } catch (...) {
    }
    if (!Access::in_scope(who.scope, q)) return q + " is outside your key's scope (" + who.scope + ")";
  }
  if (args.contains("file") && args["file"].is_string() && !Access::in_scope(who.scope, args["file"].get<std::string>()))
    return args["file"].get<std::string>() + " is outside your key's scope (" + who.scope + ")";
  return "";
}

int serve(const std::map<std::string, std::string>& o) {
  std::string root = get(o, "--root", "hub-data");
  auto env = [](const char* name, const std::string& fallback) {
    const char* value = std::getenv(name); return value && *value ? std::string(value) : fallback;
  };
  std::string host = get(o, "--host", env("HS_HUB_HOST", "0.0.0.0"));
  std::string hostname = get(o, "--name", env("HS_HUB_NAME", ""));
  if (hostname.empty()) hostname = machine_hostname();
  if (!valid_lan_hostname(hostname)) throw std::runtime_error("invalid hostname (--name)");
  auto port_option = [&](const std::string& option, const char* variable) {
    auto text = get(o, option, env(variable, "7420")); size_t used = 0;
    int value = std::stoi(text, &used);
    if (used != text.size() || value < 1 || value > 65535) throw std::runtime_error("invalid " + option);
    return value;
  };
  int port = port_option("--port", "HS_HUB_PORT");
  int discovery_port = port_option("--discovery-port", "HS_HUB_DISCOVERY_PORT");
  bool local_only = host == "127.0.0.1" || host == "localhost" || host.rfind("127.", 0) == 0;
  bool advertise = !local_only && !o.count("--no-discovery");
  // Multicast DNS: found by any Bonjour/Avahi browser, with no hs and no port known.
  bool announce = !local_only && !o.count("--no-mdns") && env("HS_HUB_NO_MDNS", "").empty();
  int mdns_port = announce ? kMdnsPort : 0;
  const std::string own_url = "http://" + (local_only ? host : hostname) + ":" + std::to_string(port);
#ifndef HS_SOURCE_URL
#define HS_SOURCE_URL ""
#endif
  Distribution dist(from_utf8(get(o, "--clients", env("HS_HUB_CLIENTS", ""))), get(o, "--source", env("HS_SOURCE_URL", HS_SOURCE_URL)));
  std::string mdns_firewall;  // set when other machines cannot reach mDNS through the firewall
  if (!local_only && !o.count("--no-firewall")) {
    try { ensure_lan_firewall(port, advertise ? discovery_port : 0); }
    catch (const std::exception& e) {
      if (o.count("--no-elevate")) throw;
      std::cerr << e.what() << "\nRequesting Windows permission to configure LAN-only firewall rules...\n";
      elevate_lan_firewall(port, advertise ? discovery_port : 0, mdns_port);  // the mDNS rule too, while elevated
    }
    // The mDNS rule is optional: a hub upgraded in place, without administrator rights
    // at hand, starts exactly as before and says how to add it.
    if (mdns_port) {
      try { ensure_lan_firewall(port, advertise ? discovery_port : 0, mdns_port); }
      catch (const std::exception&) {
        mdns_firewall = "; the Windows firewall has no rule for UDP 5353 yet, so other machines cannot see it:"
                        " run  hshub firewall  once as Administrator";
      }
    }
  }
  std::string token = get(o, "--token", std::getenv("HS_HUB_TOKEN") ? std::getenv("HS_HUB_TOKEN") : "");
  auto backend = make_sqlite_backend(root);
  HubOptions hopt;
  hopt.verify_on_push = o.count("--verify-on-push") > 0;
  hopt.cache_dir = get(o, "--cache", "");
  hopt.force_cache = o.count("--force-cache") > 0;
  // A publish job runs as a process of its own, at low priority and without a
  // window: `hshub publish <project> --background`. The memory a large publish
  // needs is that process's and is gone when it ends, and the machine stays
  // responsive while it runs. (A cached workspace is published in this process.)
  if (!hopt.force_cache) {
    std::string exe = own_executable();
    if (!exe.empty())
      hopt.publish_runner = [exe, root](const std::string& project, const std::string& branch) {
        std::vector<std::string> argv = {exe, "publish", project, "--root", to_generic(fs::absolute(from_utf8(root))), "--background"};
        if (!branch.empty()) argv.push_back("--branch"), argv.push_back(branch);
        RunResult r = run_program(fs::path(), argv, true);
        if (r.code != 0) throw std::runtime_error(trim(r.output).empty() ? "publish process failed" : trim(r.output));
        return trim(r.output);
      };
  }
  HubService service(*backend, hopt);
  // Cached backends prepare their read models before accepting page requests;
  // pushes/MCP writes keep these workspaces current afterward.
  const auto browse_root = hopt.force_cache
    ? (hopt.cache_dir.empty() ? fs::temp_directory_path() / "hshub-cache" : from_utf8(hopt.cache_dir))
    : from_utf8(root);
  if (hopt.force_cache)
    for (const auto& project : backend->projects()) {
      auto held = service.lock_state(project);
      service.workspace(project);
    }
  // There is no hub-wide lock: requests for different projects run side by
  // side, and within a project HubService locks only what a step changes, for
  // as long as it changes it (see hub/service.h). Clones and pulls read without
  // a lock; tests and publishing run without the project's state lock. All
  // state is in the backend, so more hub servers can run side by side too.

  httplib::Server srv;
  // Enough workers that agents waiting on event long polls (up to 60 s each)
  // and idle keep-alive connections leave plenty for everyone else.
  srv.new_task_queue = [] { return new httplib::ThreadPool(64); };
  srv.set_address_family(AF_INET);
  srv.set_payload_max_length(512ull * 1024 * 1024);
  auto authorized = [&](const httplib::Request& req, httplib::Response& res) {
    if (token.empty()) return true;
    if (req.get_header_value("Authorization") == "Bearer " + token) return true;
    res.status = 401;
    res.set_content(R"({"error":"unauthorized"})", "application/json");
    return false;
  };

  srv.Get("/", [&](const httplib::Request&, httplib::Response& res) { res.set_redirect("/ui"); });

  // Review pages. With a hub token, a browser enters it once (kept in a cookie).
  std::string review_token =
      get(o, "--review-token", std::getenv("HS_HUB_REVIEW_TOKEN") ? std::getenv("HS_HUB_REVIEW_TOKEN") : "");
  // Pages: with accounts, people sign in by name and password; otherwise,
  // with a hub token, a browser enters it once (kept in a cookie).
  Access& access = service.access();
  srv.set_pre_routing_handler([&](const httplib::Request& req, httplib::Response& res) {
    // Applies to every route, including UI, APIs and MCP; ignore forwarded headers.
    if (!o.count("--allow-remote") && !lan_peer(req.remote_addr)) {
      res.status = 403;
      res.set_content(R"({"error":"hub accepts local-subnet clients only"})", "application/json");
      return httplib::Server::HandlerResponse::Handled;
    }
    if (!starts_with(req.path, "/ui") || req.path == "/ui/login" || req.path == "/ui/logout")
      return httplib::Server::HandlerResponse::Unhandled;
    // Access uses its backend's short, internally synchronized queries.
    // Page authentication does not acquire the project write mutex.
    if (access.has_users()) {
      if (!signed_in_user(access, req).empty()) return httplib::Server::HandlerResponse::Unhandled;
      res.set_content(sign_in_page(""), "text/html; charset=utf-8");
      return httplib::Server::HandlerResponse::Handled;
    }
    if (token.empty() || cookie_value(req, "hs_token") == token) return httplib::Server::HandlerResponse::Unhandled;
    res.set_content("<!doctype html><meta charset=utf-8><title>hashstash hub</title>"
                    "<body style=\"font:16px system-ui;margin:40px\"><h1>hashstash hub</h1>"
                    "<form method=post action=/ui/login>Hub token <input type=password name=token autofocus> "
                    "<button>Open</button></form>",
                    "text/html; charset=utf-8");
    return httplib::Server::HandlerResponse::Handled;
  });
  // Access keeps nothing of its own: each call is one backend query, safe from any thread.
  srv.Post("/ui/login", [&](const httplib::Request& req, httplib::Response& res) {
    if (access.has_users()) {
      try {
        std::string t = access.sign_in(req.get_param_value("name"), req.get_param_value("password"));
        res.set_header("Set-Cookie", "hs_session=" + t + "; Path=/; HttpOnly; SameSite=Strict");
        res.set_redirect("/ui", 303);
      } catch (std::exception& e) {
        res.status = 401;
        res.set_content(sign_in_page(e.what()), "text/html; charset=utf-8");
      }
      return;
    }
    if (!token.empty() && req.get_param_value("token") == token)
      res.set_header("Set-Cookie", "hs_token=" + token + "; Path=/; HttpOnly; SameSite=Strict");
    res.set_redirect("/ui", 303);
  });
  srv.Get("/ui/logout", [&](const httplib::Request& req, httplib::Response& res) {
    access.sign_out(cookie_value(req, "hs_session"));
    res.set_header("Set-Cookie", "hs_session=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    res.set_redirect("/ui", 303);
  });
  UiSite site;
  site.where = "hub";
  site.projects = [&] { return backend->projects(); };
  // open and changed run only for pages that change something (recording a
  // review), with the project's state lock held (lock_project below).
  site.open = [&](const std::string& name) -> Repo* {
    Workspace* ws = service.workspace(name);
    return ws ? &ws->repo() : nullptr;
  };
  site.read_open = [root, browse_root](const std::string& name) -> std::unique_ptr<Repo> {
    if (name.empty() || name[0] == '.' || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
      throw std::runtime_error("invalid project name");
    auto native = from_utf8(root) / from_utf8(name);
    if (!fs::exists(native / ".hs" / "store.db")) return nullptr;
    auto path = browse_root / from_utf8(name);
    // A newly created, still-empty project may not have a workspace yet.
    if (!fs::exists(path / ".hs" / "store.db")) path = native;
    return Repo::open_readonly(path);
  };
  site.changed = [&](const std::string& name) {
    if (Workspace* ws = service.workspace(name)) ws->save("review pages");
  };
  site.lock_project = [&](const std::string& name) {
    return service.lock_state(name, std::chrono::seconds(10));
  };
  site.review_token = review_token;
  ui_show_access_nav(true);
  mount_ui(srv, site);
  AccessSite asite;
  asite.access = &access;  // no lock (asite.mu): see /ui/login
  asite.project_exists = [&](const std::string& name) { return backend->project(name, false) != nullptr; };
  mount_access_ui(srv, asite);
  // What this hub hands out to the machines that work with it (hub/dist.h).
  mount_distribution(srv, dist, own_url);
  mount_help(srv, &dist, own_url);
  srv.Get("/api/projects", [&](const httplib::Request& req, httplib::Response& res) {
    if (!authorized(req, res)) return;
    res.set_content(json{{"projects", backend->projects()}}.dump(), "application/json");
  });
  srv.Post(R"(/api/p/([A-Za-z0-9._-]+)/([a-z_]+))", [&](const httplib::Request& req, httplib::Response& res) {
    OperationLog audit(from_utf8(root)/"logs","hub.request",{{"project",req.matches[1].str()},{"operation",req.matches[2].str()}},req.get_header_value("X-HS-Trace"));
    res.set_header("X-HS-Trace",current_trace_id());
    if (!authorized(req, res)) {audit.error("authentication required"); return;}
    try {
      json body = req.body.empty() ? json::object() : json::parse(req.body);
      std::string project = req.matches[1], op = req.matches[2];
      // Long poll for events: ask, and if there is nothing yet, ask again
      // every half second (each ask locks the project only while it reads)
      // until wait runs out.
      int wait = op == "coord" && body.value("method", "") == "events" ? std::min(body.value("wait", 0), 60) : 0;
      auto until = std::chrono::steady_clock::now() + std::chrono::seconds(wait);
      json out;
      for (;;) {
        out = service.handle(project, op, body, req.get_header_value("X-HS-Key"));
        if (!wait || !out["events"].empty() || std::chrono::steady_clock::now() >= until) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
      }
      res.set_content(out.dump(), "application/json");
    } catch (std::exception& e) {
      audit.error(e.what());
      res.status = 400;
      res.set_content(json{{"error", e.what()}}.dump(), "application/json");
    }
  });
  // MCP over HTTP (JSON responses). The hub's tools act on the project's
  // working state there: edits made through it are like editing on the website.
  // Each call runs on a connection of its own (HubService::connect), as several
  // hs mcp processes do on one local store: an agent's call holds up neither
  // the project's other agents nor other projects, and their saves write
  // different rows (ops/workrows.h). The project's state lock is held only to
  // bring the workspace up to date first. (A cached workspace has no second
  // connection: its calls run one at a time under the state lock.)
  // hs_verify needs no hub lock at all (verify serializes use of its build
  // tree itself); hs_render and hs_publish write files, one at a time per
  // project, under its publish lock.
  // hs_cleanup_plan and hs_cleanup walk the whole stored history, so they run
  // the same way; hs_cleanup also takes the publish lock, so a publish never
  // renders while objects are being deleted.
  // hs_build and hs_run need no hub lock either: they take the lock on the
  // build tree themselves (ops/program.h).
  const std::set<std::string> kLongTools = {"hs_verify", "hs_render", "hs_publish", "hs_cleanup_plan", "hs_cleanup",
                                            "hs_build", "hs_run"};
  const std::set<std::string> kNoPublishLock = {"hs_verify", "hs_cleanup_plan", "hs_build", "hs_run"};
  srv.Post(R"(/mcp/([A-Za-z0-9._-]+))", [&](const httplib::Request& req, httplib::Response& res) {
    OperationLog audit(from_utf8(root)/"logs","hub.mcp",{{"project",req.matches[1].str()}},req.get_header_value("X-HS-Trace"));
    res.set_header("X-HS-Trace",current_trace_id());
    if (!authorized(req, res)) {audit.error("authentication required"); return;}
    try {
      std::string project = req.matches[1];
      json msg = json::parse(req.body);
      // Sessions live in the backend (who the agent is), so any hub server
      // can answer any request of a session.
      std::string sid = req.get_header_value("Mcp-Session-Id");
      json session = sid.empty() ? json(nullptr) : backend->load_session(project + "/" + sid);
      if (msg.value("method", "") == "initialize" || session.is_null()) {
        sid = new_uuid();
        session = {{"agent", ""}};
      }
      // Access keys: a worker key acts as its work item, inside its scope; on a
      // project that requires keys, only reading tools work without one.
      Principal who = service.access().authenticate(project, req.get_header_value("X-HS-Key"));
      std::string agent = who.is_worker() ? who.work : session.value("agent", "");
      if (agent.empty()) agent = "hub";
      Actor actor = actor_for_request(*backend, who, agent);
      std::string tool;
      json args = json::object();
      if (msg.value("method", "") == "tools/call") {
        tool = msg.value("/params/name"_json_pointer, std::string());
        if (msg.contains("params") && msg["params"].contains("arguments")) args = msg["params"]["arguments"];
      }
      // Runs the call on repo; "" = done, otherwise why it was refused.
      json out;
      auto run = [&](Repo& repo) -> std::string {
        if (!tool.empty()) {
          std::string refused = mcp_refusal(service.access(), project, who, repo, tool, args);
          if (!refused.empty()) return refused;
        }
        // Who acts, and the hub's rules for what they may do (cleanup).
        repo.set_actor(actor);
        repo.set_authority(&hub_authority());
        McpServer mcp(repo);
        mcp.set_hub(hub_url_of(req.get_header_value("Host"), own_url), project, &dist);
        out = mcp.handle(msg);
        agent = repo.agent();
        return "";
      };
      std::string refused;
      std::optional<WorkspaceConnection> own;
      std::unique_lock<std::timed_mutex> publishing;
      {
        if (kLongTools.count(tool) && !kNoPublishLock.count(tool)) publishing = service.lock_publish(project);
        auto held = service.lock_state(project);  // just to bring the workspace up to date
        Workspace* ws = service.workspace(project);
        if (!ws) throw std::runtime_error("no project '" + project + "'");
        own = service.connect(project, *ws, agent);  // none for a cached workspace: then it runs below, locked
      }
      if (own) {
        refused = run(*own->repo);
        service.release(project, std::move(*own));  // kept for the next call; dropped if this one threw
      } else {
        auto held = service.lock_state(project);
        Workspace* ws = service.workspace(project);
        if (!ws) throw std::runtime_error("no project '" + project + "'");
        Repo& repo = ws->repo();
        repo.set_agent(agent);
        try {
          refused = run(repo);
          if (refused.empty()) ws->save(repo.agent());
        } catch (...) {
          repo.set_agent("hub");
          repo.set_actor(std::nullopt);
          repo.set_authority(nullptr);
          throw;
        }
        repo.set_agent("hub");
        repo.set_actor(std::nullopt);
        repo.set_authority(nullptr);
      }
      res.set_header("Mcp-Session-Id", sid);
      if (!refused.empty()) {
        audit.error(refused);
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", msg.value("id", json())},
                             {"result", {{"content", json::array({{{"type", "text"}, {"text", refused}}})}, {"isError", true}}}}
                            .dump(),
                        "application/json");
        return;
      }
      if (out.value("/result/isError"_json_pointer, false)) audit.error("MCP operation failed; see project trace");
      session["agent"] = agent;
      backend->save_session(project + "/" + sid, session, now_seconds() + 7 * 24 * 3600);
      if (out.is_null()) {
        res.status = 202;
        return;
      }
      res.set_content(out.dump(), "application/json");
    } catch (std::exception& e) {
      audit.error(e.what());
      res.status = 400;
      res.set_content(json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32603}, {"message", e.what()}}}}.dump(),
                      "application/json");
    }
  });

  // Do not advertise an HTTP listener until its bind has succeeded.
  if (!srv.bind_to_port(host, port)) throw std::runtime_error("cannot listen on " + host + ":" + std::to_string(port));
  std::unique_ptr<LanAdvertisement> advertisement;
  // One id for this hub process in both announcements: a client that hears the hub
  // at several of its addresses, or both ways, lists it once.
  const std::string instance = new_uuid();
  // Best effort: a machine whose 5353 cannot be shared still serves and still answers hs discover.
  // Started before any other thread, so that a stop signal says goodbye first.
  std::shared_ptr<MdnsAdvertisement> mdns;
  std::string mdns_status = "disabled";
  if (announce) {
    try {
      mdns = std::make_shared<MdnsAdvertisement>(
          MdnsHub{hostname, port, advertise ? discovery_port : 0, !token.empty(), build_info().version, instance}, host);
      mdns_goodbye_on_exit_signal(mdns);
      mdns_status = "\"" + mdns_instance_name({hostname, port}) + "\" as _hashstash._tcp and _http._tcp" + mdns_firewall;
    } catch (const std::exception& e) {
      mdns_status = std::string("not available (") + e.what() + ")";
    }
  }
  if (advertise) advertisement = std::make_unique<LanAdvertisement>(hostname, port, discovery_port, host, !token.empty(), instance);

  // Background work runs off the request path, each kind on its own thread and
  // outside any request's lock: a long publish delays neither webhooks nor
  // requests. (Each step locks only the project it is working on.)
  std::atomic<bool> running{true};
  auto every_two_seconds = [&running](const char* what, std::function<void()> step) {
    return std::thread([&running, what, step] {
      while (running) {
        try {
          step();
        } catch (std::exception& e) {
          std::cerr << "hshub: " << what << ": " << e.what() << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
      }
    });
  };
  std::thread jobs = every_two_seconds("background jobs", [&] {
    int n = service.run_jobs();
    if (n) std::cout << "ran " << n << " background job(s)" << std::endl;
  });
  std::thread webhooks = every_two_seconds("webhooks", [&] { service.deliver_webhooks(); });
  // Scheduled publishing ([publish] nightly in a project's settings): looked at
  // twice a minute. Queued publishes are run by the jobs thread above.
  const long long started = now_seconds();
  std::atomic<int> ticks{0};
  std::thread schedule = every_two_seconds("scheduled publishing", [&] {
    if (ticks++ % 15) return;
    service.trim_idle(now_seconds());  // projects nobody is using hold no memory
    int n = service.schedule_publishes(now_seconds(), started);
    if (n) std::cout << "queued " << n << " scheduled publish(es)" << std::endl;
  });

  std::cout << "hshub serving " << to_generic(fs::absolute(from_utf8(root))) << " on http://" << host << ":" << port
            << (token.empty() ? "" : " (token required)") << "\n  review pages: http://" << (local_only ? host : hostname) << ":" << port
            << "/ui\n  MCP: http://" << (local_only ? host : hostname) << ":" << port << "/mcp/<project>"
            << "\n  help: " << own_url << "/ui/help\n  client downloads: " << dist.downloads().size() << " (" << own_url
            << "/api/version; more go in " << to_generic(dist.dir()) << ")"
            << (advertise ? "\n  LAN discovery: UDP " + std::to_string(discovery_port) : "\n  LAN discovery: disabled")
            << "\n  mDNS: " << mdns_status
            << (o.count("--allow-remote") ? "\n  HTTP remote clients: explicitly enabled" : "\n  HTTP access: local subnets only") << std::endl;
  bool ok = srv.listen_after_bind();
  if (mdns) mdns->stop();
  advertisement.reset();
  running = false;
  jobs.join();
  webhooks.join();
  schedule.join();
  if (!ok) {
    std::cerr << "hshub: cannot listen on " << host << ":" << port << "\n";
    return 1;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> pos;
  auto o = opts(argc, argv, pos);
  if (pos.empty() || pos[0] == "help") {
    std::cout << hshub_usage();
    return 0;
  }
  try {
    std::string root = get(o, "--root", "hub-data");
    if (pos[0] == "serve") return serve(o);
    if (pos[0] == "version" || pos[0] == "--version") {
      if (o.count("--json")) std::cout << version_json("hshub").dump(2) << "\n";
      else std::cout << version_line("hshub") << "\n";
      return 0;
    }
    if (pos[0] == "clients") {
      Distribution dist(from_utf8(get(o, "--clients", "")), "");
      json list = json::array();
      for (auto& d : dist.downloads()) list.push_back(d.to_json(""));
      if (o.count("--json")) {
        std::cout << json{{"folder", to_generic(dist.dir())}, {"downloads", list}}.dump(2) << "\n";
        return 0;
      }
      std::cout << "Client downloads (the hub's own programs, then " << to_generic(dist.dir()) << "):\n";
      for (auto& d : list)
        std::cout << "  " << d.value("file", "") << "  " << d.value("version", "?") << " build " << d.value("build", "?") << "  "
                  << d.value("size", 0ULL) << " bytes  sha256 " << d.value("sha256", "").substr(0, 16) << "...\n";
      if (list.empty()) std::cout << "  (none)\n";
      return 0;
    }
    if (pos[0] == "firewall") {
      ensure_lan_firewall(std::stoi(get(o, "--port", "7420")),
                          o.count("--no-discovery") ? 0 : std::stoi(get(o, "--discovery-port", "7420")),
                          o.count("--no-mdns") ? 0 : kMdnsPort);
      std::cout << "Hashstash LAN firewall rules are ready.\n";
      return 0;
    }
    if (pos[0] == "migrate") {
      // Converts the hub's own database and every project under --root (or
      // the named ones) to the current store format. Run it with the hub stopped.
      MigrateOptions mopt;
      mopt.backup = !o.count("--no-backup");
      json done = json::array();
      fs::path base = from_utf8(root);
      if (pos.size() < 2) done.push_back(migrate_plain_store(base / "hub.db", mopt));
      for (auto& e : fs::directory_iterator(base)) {
        if (!e.is_directory() || !fs::exists(e.path() / ".hs" / "store.db")) continue;
        std::string name = to_generic(e.path().filename());
        if (pos.size() > 1 && std::find(pos.begin() + 1, pos.end(), name) == pos.end()) continue;
        try {
          done.push_back(migrate_project(e.path(), mopt));
        } catch (std::exception& err) {
          done.push_back({{"project", to_generic(e.path())}, {"migrated", false}, {"error", err.what()}});
        }
      }
      std::cout << done.dump(2) << "\n";
      for (auto& d : done)
        if (d.contains("error")) return 1;
      return 0;
    }
    auto backend = make_sqlite_backend(root);
    if (pos[0] == "list") {
      for (auto& p : backend->projects()) std::cout << p << "\n";
      return 0;
    }
    if (pos.size() < 2) throw std::runtime_error("missing project name");
    if (pos[0] == "create") {
      backend->project(pos[1], true);
      std::cout << "Created project " << pos[1] << " in " << root << "\n";
      return 0;
    }
    if (pos[0] == "user") {
      if (pos.size() < 3 || pos[1] != "add") throw std::runtime_error("usage: hshub user add <name> [--password p]");
      std::string pw = get(o, "--password", std::getenv("HS_PASSWORD") ? std::getenv("HS_PASSWORD") : "");
      bool made = pw.empty();
      if (made) pw = random_hex(8);
      HubService service(*backend);
      service.access().add_user(pos[2], pw);
      std::cout << "User " << pos[2] << " can sign in to the hub's pages";
      if (made) std::cout << " with password " << pw << " (shown once)";
      std::cout << ".\n";
      return 0;
    }
    if (pos[0] == "key") {
      if (pos.size() < 3 || pos[1] != "orchestrator")
        throw std::runtime_error("usage: hshub key orchestrator <project> [--days 30] [--label l]");
      if (!backend->project(pos[2], false)) throw std::runtime_error("no project " + pos[2]);
      HubService service(*backend);
      auto issued = service.access().issue_orchestrator(pos[2], "hub-admin", std::stoi(get(o, "--days", "30")),
                                                        get(o, "--label", ""));
      std::cout << issued.text << "\n";
      std::cerr << "Orchestrator key for " << pos[2] << ", valid until " << format_time(issued.key.expires)
                << " (shown once). Give it to the orchestrator as HS_ORCH_KEY.\n";
      return 0;
    }
    if (pos[0] == "cleanup" || pos[0] == "deletions") {
      HubOptions hopt;
      hopt.cache_dir = get(o, "--cache", "");
      HubService service(*backend, hopt);
      Workspace* ws = service.workspace(pos[1]);
      if (!ws) throw std::runtime_error("no project " + pos[1]);
      auto own = ws->connect("hub-console");
      if (!own) throw std::runtime_error("cleanup works on a hub whose projects are hashstash stores (SQLite); this one has none");
      Repo& r = *own->repo;
      if (pos[0] == "deletions") {
        std::cout << deletion_records(r.store(), 0, std::stoi(get(o, "--limit", "20"))).dump(2) << "\n";
        return 0;
      }
      CleanupRequest q;
      std::string list = get(o, "--path", "");
      for (size_t i = 0; i <= list.size();) {
        size_t c = list.find(',', i);
        if (c == std::string::npos) c = list.size();
        if (!trim(list.substr(i, c - i)).empty()) q.paths.push_back(trim(list.substr(i, c - i)));
        i = c + 1;
      }
      q.import_ignore = o.count("--import-ignore") > 0;
      q.unreachable = !o.count("--no-unreachable");
      q.sizes = o.count("--sizes") > 0;
      q.compact = o.count("--compact") > 0;
      q.reason = get(o, "--reason", "");
      std::string sub = pos.size() > 2 ? pos[2] : "plan";
      if (sub == "plan") {
        std::cout << cleanup_plan(r, q).dump(2) << "\n";
        return 0;
      }
      if (sub != "apply") throw std::runtime_error("usage: hshub cleanup <project> [plan | apply --confirm <token> --by <name> --reason \"why\"]");
      std::string by = trim(get(o, "--by", ""));
      if (by.empty()) throw std::runtime_error("hshub cleanup apply needs --by <name>: it is recorded as who ran it");
      Actor a;  // the hub machine's operator is the hub's root of trust (hub/access.h)
      a.name = by;
      a.method = "hub_console";
      a.verified = true;
      a.role = "person";
      a.detail = "run on the hub machine; the name was given with --by";
      r.set_actor(a);
      r.set_authority(&hub_authority());
      std::cout << cleanup_apply(r, q, get(o, "--confirm", "")).dump(2) << "\n";
      return 0;
    }
    if (pos[0] == "publish") {
      if (o.count("--background")) lower_own_priority();
      HubOptions hopt;
      hopt.cache_dir = get(o, "--cache", "");
      hopt.force_cache = o.count("--force-cache") > 0;
      HubService service(*backend, hopt);
      Workspace* ws = service.workspace(pos[1]);
      if (!ws) throw std::runtime_error("no project " + pos[1]);
      std::cout << publish(ws->repo(), get(o, "--branch", "")).dump(2) << "\n";
      return 0;
    }
    std::cerr << hshub_usage();
    return 2;
  } catch (std::exception& e) {
    std::cerr << "hshub: " << e.what() << "\n";
    return 1;
  }
}
