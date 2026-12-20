#pragma once
// Review pages in the browser, served by `hs ui` (your local database) and by
// hshub (the hub's database) from the same code:
//
//   /ui                          projects
//   /ui/p/<project>              project overview and links into that project
//   /ui/p/<project>/commits      commits, verification/review flags and pushes
//   /ui/p/<project>/commit/<h>   one commit: per-function diffs with test
//                                summaries, reviews, and the review form
//   /ui/p/<project>/work         uncommitted changes
//   /ui/p/<project>/tests        test results per function
//   /ui/p/<project>/requirements what was asked: state, holder, date and commit
//   /ui/p/<project>/requirement/<id>  one: prompt, checks, brief, changes, pad
//   /ui/p/<project>/source       stored file tree and nested region folding (?path=)
//   /ui/p/<project>/def?name=    one definition: code, tests, notes, history
//
// Reviews recorded here are human reviews. They never block anything.
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace httplib {
class Server;
}

namespace hs {

class Repo;

struct UiSite {
  std::string where = "local";  // "local" or "hub": which approval queue setting applies
  std::function<std::vector<std::string>()> projects;
  std::function<Repo*(const std::string&)> open;  // nullptr if there is no such project
  // Independent read connection pinned to a consistent snapshot for one page.
  // When supplied, GET pages never use mu or the writable open callback.
  std::function<std::unique_ptr<Repo>(const std::string&)> read_open;
  std::mutex* mu = nullptr;                      // held while a page reads the store
  // Instead of mu: locks just the page's project, for pages that change it (a
  // hub's per-project lock). Not owning the lock it returns = busy, try later.
  std::function<std::unique_lock<std::timed_mutex>(const std::string& project)> lock_project;
  int read_budget_ms = 10000;                   // isolated reads may need time on a cold store
  std::string review_token;                      // hub: needed to record a human review ("" = none)
  // Called after a page changed the project (a review), so a hub can write
  // its workspace back to the backend. Optional.
  std::function<void(const std::string&)> changed;
};

void mount_ui(httplib::Server& srv, const UiSite& site);

// Shared with the hub's other pages (web/access_ui.h).
std::string ui_page(const std::string& title, const std::string& project, const std::string& body,
                    const std::string& section = "");
std::string html_esc(const std::string& s);
std::string url_encode(const std::string& s);
void ui_show_access_nav(bool on);  // hub: link each project's access page

}  // namespace hs
