#pragma once
// The help pages, served by hshub and by hs ui from the same code:
//
//   /ui/help                 the documents, and a search over all of them
//   /ui/help/<document>      one document of docs/ (manual, install, workflow, design ...)
//   /ui/help/commands        the command references, as hs help and hshub help print them
//   /ui/help/tools           the MCP tools with their parameters, from the tool list itself
//   /ui/help/downloads       hub: the client downloads and the commands that install them
//   /ui/help/search?q=       sections of the documents that have all the words
//   /ui/help/site/<file>     the plain web pages of docs/ (index.html, guide.html)
//
// The documents are the Markdown files of docs/, put into the programs when
// they are built (cmake/embed_docs.cmake), so a program shows the help of its
// own version wherever it runs from, with nothing installed beside it.
#include <cstddef>
#include <string>
#include <vector>

namespace httplib {
class Server;
}

namespace hs {

class Distribution;

struct EmbeddedDoc {
  const char* name;  // file name in docs/, e.g. "MANUAL.md"
  const char* data;
  size_t size;
};
// Generated at build time from docs/.
const std::vector<EmbeddedDoc>& embedded_docs();

struct HelpHeading {
  int level = 1;
  std::string id, text;
};
// Markdown as HTML: headings (with ids), paragraphs, lists, tables, code
// blocks, quotes, links, emphasis. A link to another document of docs/
// ("WORKFLOW.md#locks") becomes a link to its help page. headings, when
// given, receives the document's headings in order.
std::string markdown_html(const std::string& markdown, std::vector<HelpHeading>* headings = nullptr);

// dist: what the hub hands out (hub/dist.h), for the downloads page; null in hs ui.
// fallback_url: the hub's address when a request does not say.
void mount_help(httplib::Server& srv, Distribution* dist, const std::string& fallback_url);

}  // namespace hs
