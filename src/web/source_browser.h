#pragma once
#include <string>
namespace hs {
class Repo;
// Read-only browsing of stored project files, never the host filesystem.
//
// The page of a folder lists what it holds; the page of a file shows its text
// with every block (definition, fragment) foldable, numbered lines that can be
// linked to (#L120), an outline of its blocks, who has a block checked out,
// and a link from each definition to its own page. A file tree with a filter
// stands beside every page.
std::string source_browser_page(Repo& repo, const std::string& project, const std::string& path);
// Files by path, definitions by name, signature and description, and, asked,
// the lines of every stored text file.
std::string source_search_page(Repo& repo, const std::string& project, const std::string& query, bool in_code);
// A stored file's bytes as they would be rendered. binary: whether it is text.
std::string source_raw(Repo& repo, const std::string& path, bool& binary);
}
