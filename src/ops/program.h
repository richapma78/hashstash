#pragma once
// Building and running the project from generated source files. "hs build"
// writes the working state as files into .hs/build/tree and runs the [build]
// command there; "hs run <name>" starts a program named in [run] in that tree.
// The tree is kept between calls, and only changed files are rewritten, so a
// build tool rebuilds only what changed. A build holds the build lock alone and
// programs that run share it: a build waits for running programs to end, and a
// program waits for a build to end.
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "ops/repo.h"

namespace hs {

// Called with each piece of output as it arrives (the CLI prints it).
using OutputSink = std::function<void(std::string_view)>;

// Where hs build and hs run work.
fs::path build_tree(const Repo& repo);

// Writes the working state (or the stored namespace ns) into the build tree and
// runs the [build] command there. Returns {status: "passed" | "failed",
// exit_code, seconds, output (its last part), tree, written, deleted}. Throws
// when no build command is set.
nlohmann::json build_project(Repo& repo, const Hash& ns = "", const OutputSink& sink = {});

// Runs the [run] program `name` in the build tree, with args added to its
// command, each quoted. It uses the tree as the last build left it: nothing is
// generated or built first. Returns {status, exit_code, seconds, output (its
// last part), tree, command}. Throws when the name is not in [run] or nothing
// was built yet.
nlohmann::json run_named(Repo& repo, const std::string& name, const std::vector<std::string>& args,
                         const OutputSink& sink = {});

// The programs of [run], name -> command.
nlohmann::json run_programs(const Repo& repo);

}  // namespace hs
