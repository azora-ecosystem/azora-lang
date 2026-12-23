// `azora new`, `build`, `run`, `test`, `add` and `remove` for a project with an
// `azora.azon` (PACKAGES_DIP). A command runs on the project in the current
// directory, or the one `--project <dir>` names.
#pragma once

#include <string>
#include <vector>

namespace azora { struct TestRun; }

namespace azora::ProjectCommands {

/** Whether [dir] holds a manifest - a project, package or workspace - a bare `azora run` or `azora test` applies to. */
bool isProject(const std::string& dir);

/** Each answers the exit status. */
int fetch(const std::vector<std::string>& args, bool vendor);
int create(const std::vector<std::string>& args);
int add(const std::vector<std::string>& args);
int remove(const std::vector<std::string>& args);

/**
 * `azora build`: links a project into `build/<name>`; checks a package -
 * every module it declares, through the LLVM target - since a package has
 * no program of its own. At a workspace root, it does this for every member.
 */
int build(const std::vector<std::string>& args);

/** `azora run [-- <args>]`: builds the project and runs it in its directory. */
int run(const std::vector<std::string>& args);

/**
 * Runs the `test` blocks of a project's or package's own sources, each file
 * compiled with the rest of its sources and its packages as library modules;
 * at a workspace root, every member's. `--llvm` runs them natively, linked as
 * `azora build` links.
 */
int test(const std::vector<std::string>& args, TestRun& run);

}  // namespace azora::ProjectCommands
