// Runs every unit test, or those whose `file.name` contains an argument.
#include "unit.h"

#include "base/stack_guard.h"
#include "packages/manifest.h"

#include <cstdio>

namespace azora::unit {

namespace {

struct Test {
    std::string name;
    void (*body)();
};

std::vector<Test>& tests() {
    static std::vector<Test> all;
    return all;
}

std::vector<std::string> failures;

}  // namespace

bool add(const char* file, const char* name, void (*body)()) {
    std::string suite = file;
    size_t slash = suite.rfind('/');
    if (slash != std::string::npos) suite = suite.substr(slash + 1);
    tests().push_back({suite.substr(0, suite.find('.')) + "." + name, body});
    return true;
}

void failed(const char* file, int line, const std::string& what) {
    failures.push_back(std::string(file) + ":" + std::to_string(line) + ": " + what);
}

}  // namespace azora::unit

int main(int argc, char** argv) {
    using namespace azora::unit;
    azora::initStackGuard();
    int ran = 0;
    int bad = 0;
    for (const Test& test : tests()) {
        bool chosen = argc < 2;
        for (int i = 1; i < argc; i++) chosen = chosen || azora::contains(test.name, argv[i]);
        if (!chosen) continue;
        ran++;
        failures.clear();
        try {
            test.body();
        } catch (const azora::PackageError& error) {
            failures.push_back("package: " + error.message);
        } catch (const azora::CompileFailure& failure) {
            failures.push_back("failed: " + failure.message);
        }
        if (failures.empty()) continue;
        bad++;
        std::printf("FAIL %s\n", test.name.c_str());
        for (const std::string& failure : failures) std::printf("    %s\n", failure.c_str());
    }
    std::printf("%d unit tests, %d failed\n", ran, bad);
    return bad == 0 ? 0 : 1;
}
