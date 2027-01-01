// The `azora` program: the native command line, and the hidden command the
// test cases use (`__case`, tests/cases).
#include "base/stack_guard.h"
#include "driver/case_runner.h"
#include "driver/cli.h"

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#include <cstdio>
#endif
#include <string>
#include <vector>

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdout),_O_BINARY);
    _setmode(_fileno(stdin),_O_BINARY);
    _set_fmode(_O_BINARY);
#endif
    azora::initStackGuard();
    std::vector<std::string> args(argv + 1, argv + argc);
    if (!args.empty() && args[0] == "__case") return azora::runCases({args.begin() + 1, args.end()});
    return azora::runCli(args);
}
