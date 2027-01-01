// The compiler runs on the CLI thread, independently of the running program.
// Nothing from a failed, partial or already superseded build reaches dispatch.
#include "driver/watch.h"

#include "backend/hot_reload.h"
#include "backend/ir_interpreter.h"
#include "base/failure.h"
#include "base/text.h"
#include "driver/compiler.h"
#include "driver/compiled_watch.h"
#include "packages/manifest.h"

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <thread>

namespace azora {
namespace {

// Request a normal unwind on the first interrupt. A second interrupt retains
// its default action even when a host call cannot return to a cancellation point.
static_assert(std::atomic<int>::is_always_lock_free);
std::atomic<int> interrupted{0};
void interrupt(int signal) { interrupted.store(signal, std::memory_order_relaxed); }

struct Interrupts {
#ifdef _WIN32
    using Handler=void(*)(int);
    Handler oldInt,oldTerm;
    Interrupts() {interrupted=0; oldInt=signal(SIGINT,interrupt);oldTerm=signal(SIGTERM,interrupt);}
    ~Interrupts() {signal(SIGINT,oldInt);signal(SIGTERM,oldTerm);}
#else
    struct sigaction previousInt{}, previousTerm{};
    Interrupts() {
        interrupted = 0;
        struct sigaction action{};
        action.sa_handler = interrupt;
        action.sa_flags = SA_RESETHAND;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, &previousInt);
        sigaction(SIGTERM, &action, &previousTerm);
    }
    ~Interrupts() {
        sigaction(SIGINT, &previousInt, nullptr);
        sigaction(SIGTERM, &previousTerm, nullptr);
    }
#endif

};

void status(const std::string& message) {
    std::fprintf(stderr, "[watch] %s\n", message.c_str());
}

// Editors can replace a file by rename or restore its original mtime.
struct Stamp {
    dev_t device;
    ino_t inode;
    off_t size;
    time_t modified, changed;
    long modifiedNs, changedNs;
    bool operator==(const Stamp&) const = default;
};
using Snapshot = std::map<std::string, Stamp>;

Snapshot snapshot(const WatchRun& run) {
    Snapshot result;
    for (const auto& file : run.files()) {
        struct stat info{};
        if (::stat(file.c_str(), &info) != 0) fail("cannot stat " + file);
#ifdef _WIN32
        timespec modified{info.st_mtime,0},changed{info.st_ctime,0};
#elif defined(__APPLE__)
        auto modified = info.st_mtimespec, changed = info.st_ctimespec;
#else
        auto modified = info.st_mtim, changed = info.st_ctim;
#endif
        result[file] = {info.st_dev, info.st_ino, info.st_size, modified.tv_sec, changed.tv_sec, modified.tv_nsec, changed.tv_nsec};
    }
    return result;
}

struct Generation {
    Arena arena;
    CompileResult result;
    std::vector<std::string> declarations;
};

struct Running {
    HotReload reload;
    std::vector<std::string> declarations;
    std::atomic<bool> done{false};
    std::thread worker;

    Running(const HotReload::Program& program, std::vector<std::string> tokens, const std::vector<std::string>& arguments)
        : reload(program), declarations(std::move(tokens)), worker([this, program, arguments] {
            IrInterpreter interpreter;
            interpreter.reload = &reload;
            interpreter.programArgs = arguments;
            interpreter.outputSink = [](const std::string& text) {
                std::fwrite(text.data(), 1, text.size(), stdout);
                std::fflush(stdout);
            };
            try {
                interpreter.interpret(*program);
                if (!reload.stopping) status("program finished, waiting for edits");
            } catch (const interp::InterpError& error) {
                if (!reload.stopping) status("runtime error: " + error.messageOrName());
            } catch (const CompileFailure& error) {
                if (!reload.stopping) status(error.kind == FailureKind::StackOverflow ? "stack overflow" : error.message);
            }
            done = true;
        }) {}

    ~Running() {
        reload.stopping = true;
        worker.join();  // includes every task and its deferred cleanup
    }
};

void apply(const WatchRun& run, const Snapshot& input, std::unique_ptr<Running>& active, CompiledWatch& compiled) {
    auto unit = run.read();
    auto generation = std::make_shared<Generation>();
    Compiler compiler(std::move(unit.libraries));
    compiler.targets = {run.backend == WatchBackend::Llvm, run.backend == WatchBackend::Wasm || run.backend == WatchBackend::Browser};
    compiler.tests = false;
    compiler.warningsAsErrors = run.warningsAsErrors;
    compiler.watchDeclarations = &generation->declarations;
    auto& result = generation->result;
    result = compiler.compile(generation->arena, unit.source, run.release, false, run.defines);
    if (interrupted || snapshot(run) != input) return;
    for (const auto& line : result.messages(run.entry, unit.source)) std::fprintf(stderr, "%s\n", line.c_str());
    if (!result.success) fail("compilation failed");
    auto functions = result.ir->functions();
    if (std::none_of(functions.begin(), functions.end(), [](auto* f) { return f->name == "main"; }))
        fail("missing 'main' function");

    // The alias keeps both the node arena and the injected libraries alive.
    HotReload::Program program(generation, &*result.ir);
    if (run.backend != WatchBackend::Interpreter) {
        compiled.apply(program, generation->declarations, [&] { return !interrupted && snapshot(run) == input; });
        return;
    }
    if (active && !active->done) {
        auto reason = active->reload.replace(program, generation->declarations == active->declarations);
        if (!reason && !active->done) {
            status("hot reload applied");
            return;
        }
        if (reason) status("restarting: " + *reason);
    }
    active.reset();
    if (interrupted) return;
    if (::chdir(run.directory.c_str()) != 0) fail("cannot enter " + run.directory);
    status("starting " + run.entry + " (interpreter)");
    active = std::make_unique<Running>(program, std::move(generation->declarations), run.arguments);
}

}  // namespace

void WatchRun::configure(const std::vector<std::string>& options) {
    for (const auto& option : options) {
        if (option == "--llvm" || option == "--native") backend = WatchBackend::Llvm;
        if (option == "--browser") backend = WatchBackend::Browser;
        if (option == "--wasm" && backend != WatchBackend::Browser) backend = WatchBackend::Wasm;
        if (startsWith(option, "--target=")) target = substringAfter(option, "=");
    }
}

int WatchRun::run() const {
    using namespace std::chrono_literals;
    Interrupts interrupts;
    std::unique_ptr<Running> active;
    CompiledWatch compiled(*this);
    std::optional<Snapshot> observed;
    bool pending = false;
    std::string lastError;
    auto report = [&](const std::string& reason) {
        if (lastError != reason) status(reason + ((active && !active->done) || compiled.running() ? ", keeping running program" : ", waiting for edits"));
        lastError = reason;
    };
    while (!interrupted) {
        try {
            Snapshot input = snapshot(*this);
            if (!observed || input != *observed) {
                observed = std::move(input);
                lastError.clear();
                pending = true;
            } else if (pending) {
                pending = false;
                apply(*this, input, active, compiled);
            }
        } catch (const CompileFailure& error) {
            report(error.kind == FailureKind::StackOverflow ? "stack overflow" : error.message);
        } catch (const PackageError& error) {
            report(error.message);
        }
        if (active && active->done) active.reset();
        compiled.running();
        std::this_thread::sleep_for(pending ? 75ms : 175ms);
    }
    return 128 + interrupted.load();
}

}  // namespace azora
