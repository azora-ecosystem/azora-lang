#include "driver/compiled_watch.h"

#include "backend/llvm_codegen.h"
#include "backend/llvm_units.h"
#include "backend/wasm_assembler.h"
#include "backend/wasm_codegen.h"
#include "backend/wasm_host.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/process.h"
#include "base/text.h"
#include "driver/browser_watch.h"
#include "driver/native_watch.h"
#include "driver/watch_hosts.h"

#include <fcntl.h>
#include <signal.h>
#ifdef _WIN32
#include "base/windows_process.h"
#else
#include <sys/socket.h>
#include <sys/wait.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <cstdio>

namespace azora {
namespace {

// A normal return from an entry loop runs the backend's usual defers. Keep
// cancellation out of cleanup code, callbacks and shared user functions.
IrProgram withStopChecks(Arena& arena, const IrProgram& source) {
    IrProgram copy = source;
    const std::string name = "__azora_watch_stopping";
    bool needed = false;
    for (auto& item : copy.items) {
        auto* f = as<IrTopLevelFunc>(item);
        if (!f || f->function.name != "main" || !irIs<IrTypeUnit>(f->function.returnType)) continue;
        auto* entry = make(arena, *f);
        for (auto& statement : entry->function.body) {
            auto guard = [&](auto* loop) {
                if (!loop) return;
                needed = true;
                auto* changed = make(arena, *loop);
                auto* check = make(arena, IrExprCall{name, {}, IrTypes::boolean()});
                auto* stop = make(arena, IrStmtIf{check, {make(arena, IrStmtReturn{})}});
                changed->body.insert(changed->body.begin(), IrStmt(stop));
                statement = IrStmt(changed);
            };
            guard(as<IrStmtLoop>(statement));
            guard(as<IrStmtWhile>(statement));
            guard(as<IrStmtFor>(statement));
            guard(as<IrStmtForEach>(statement));
        }
        item = IrTopLevel(entry);
    }
    if (needed) copy.items.emplace_back(make(arena, IrTopLevelExtern{name, {}, IrTypes::boolean(), true}));
    return copy;
}

void build(const std::vector<std::string>& command, const std::string& directory) {
    auto output = captureProcess(command, directory);
    if (output.status) {
        if (!output.output.empty()) std::fprintf(stderr, "%s\n", trimEnd(output.output).c_str());
        fail(command.front() + " failed (status " + std::to_string(output.status) + ")");
    }
}

// Existing callers may have elided copies based on properties of the old
// callee. These assumptions form part of the compiled calling convention.
void recordReads(std::vector<std::string>& layout, ElementReads& reads, const IrProgram& program) {
    for (auto* f : program.functions()) {
        auto indices = reads.readersOf(f->name);
        if (!indices) continue;
        for (auto i : *indices) layout.push_back("read " + f->name + " " + std::to_string(i));
    }
}

LlvmUnits::LiveModule nativeModule(const IrProgram& program, bool patch, bool windows, const std::string& triple) {
    LlvmCodegen codegen;
    codegen.targetTriple = triple;
    OrderedSet<std::string> names;
    for (auto* f : program.functions()) names.add(f->name);
    auto module = LlvmUnits::liveModule(codegen.generate(program), names, patch, windows);
    for (const auto& name : codegen.textFacts().quiet) module.layout.push_back("quiet " + name);
    auto& facts = codegen.viewFacts();
    for (auto* set : {&facts.looked, &facts.changed}) {
        for (const auto& [name, indices] : *set) {
            for (auto i : indices) module.layout.push_back(name + " " + std::to_string(i));
        }
        module.layout.push_back("end views");
    }
    recordReads(module.layout, codegen.elementReads, program);
    return module;
}

}  // namespace

CompiledWatch::CompiledWatch(const WatchRun& run) : run(run) {
    if (run.backend == WatchBackend::Interpreter) return;
    if (run.backend == WatchBackend::Llvm) target = std::make_unique<NativeWatch>(run);
    auto directory = createTemporaryDirectory("azora-watch");
    if (!directory) fail("cannot create watch directory");
    work = absolutePath(*directory);
}

CompiledWatch::~CompiledWatch() {
    stop();
    if (!work.empty()) removeAll(work);
}

#ifdef _WIN32
bool CompiledWatch::running() {
    if(!child) return false;
    if(WaitForSingleObject(child,0)==WAIT_TIMEOUT) return true;
    stop();
    return false;
}
void CompiledWatch::stop() {
    if(!child) return;
    CloseHandle(control);
    if(WaitForSingleObject(child,1200)==WAIT_TIMEOUT) TerminateProcess(child,137);
    CloseHandle(child);
    child=control=nullptr;
}
void CompiledWatch::launch(std::vector<std::string> command) {
    if(!target) {
        command.push_back(work);
        command.insert(command.end(),run.arguments.begin(),run.arguments.end());
    }
    stop();
    win::Handle reader,writer;
    win::pipe(reader,writer,false);
    child=win::launch(command,run.directory,reader.value);
    control=writer.take();
}
#else
bool CompiledWatch::running() {
    if (pid < 0) return false;
    int status = 0;
    auto result = waitpid(pid, &status, WNOHANG);
    if (!result || (result < 0 && errno == EINTR)) return true;
    if (WIFSIGNALED(status)) std::fprintf(stderr, "[watch] program terminated by signal %d\n", WTERMSIG(status));
    else std::fprintf(stderr, "[watch] program finished (status %d), waiting for edits\n", WEXITSTATUS(status));
    close(channel);
    channel = pid = -1;
    return false;
}

void CompiledWatch::stop() {
    if (pid < 0) return;
    close(channel);
    // Closing the socket requests a normal return at an entry-loop boundary.
    // Foreign calls and programs without such a boundary still need a limit.
    for (int i = 0; i < 120; ++i) {
        if (i == 100) kill(pid, SIGTERM);
        if (waitpid(pid, nullptr, WNOHANG) == pid) {
            pid = channel = -1;
            return;
        }
        usleep(10000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    pid = channel = -1;
}

void CompiledWatch::launch(std::vector<std::string> command) {
    if (!target) {
        command.push_back(work);
        command.insert(command.end(), run.arguments.begin(), run.arguments.end());
    }
    const int childChannel = target && target->usesStdin() ? 0 : 3;
    std::vector<char*> argv;
    for (auto& arg : command) argv.push_back(arg.data());
    argv.push_back(nullptr);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) fail("cannot create watch channel");
    int flags = 0;
#ifdef SO_NOSIGPIPE
    int yes = 1;
    flags = setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    if (flags || fcntl(pair[0], F_SETFD, FD_CLOEXEC) ||
        (run.backend == WatchBackend::Wasm && fcntl(pair[1], F_SETFL, O_NONBLOCK))) {
        close(pair[0]);
        close(pair[1]);
        fail("cannot configure watch channel");
    }
    stop();
    pid = fork();
    if (pid == 0) {
        close(pair[0]);
        if (dup2(pair[1], childChannel) < 0 || chdir(run.directory.c_str())) _exit(126);
        if (pair[1] != childChannel) close(pair[1]);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(pair[1]);
    if (pid < 0) {
        close(pair[0]);
        fail("cannot start watched program");
    }
    channel = pair[0];
}

#endif
void CompiledWatch::apply(HotReload::Program program, const std::vector<std::string>& declarations,
                          const std::function<bool()>& current) {
    bool active = running();
    auto reason = active ? HotReload::check(*initial, *program, tokens == declarations) : std::nullopt;
    Arena arena;
    auto guarded = withStopChecks(arena, *program);
    auto id = std::to_string(++serial);
    auto base = work + "/" + id;
    bool native = run.backend == WatchBackend::Llvm;
    bool browser = run.backend == WatchBackend::Browser;
    for (;;) {
        bool patch = active && !reason;
        auto path = base + (patch ? ".patch" : native ? ".run" : ".cjs");
        std::vector<std::string> command;
        std::vector<std::string> nextLayout;
        std::unique_ptr<WasmLiveState> next;
        if (native) {
            if (!patch && target->windows()) path += ".exe";
            auto module = nativeModule(guarded, patch, target->windows(), run.target);
            nextLayout = std::move(module.layout);
            if (patch && nextLayout != layout) {
                reason = "LLVM storage or calling convention changed";
                continue;
            }
            target->link(work, path, executable, module, patch);
            if (!patch) command = target->command(path, work);
        } else {
            next = patch ? std::make_unique<WasmLiveState>(*wasm) : std::make_unique<WasmLiveState>();
            WasmCodegen codegen;
            codegen.live = next.get();
            auto wat = codegen.generate(guarded);
            auto binary = patch ? path : (browser ? base : path) + ".wasm";
            try {
                writeFile(binary, WasmAssembler::assembleLive(wat, patch, next->layout));
            } catch (const WasmAssemblyError& error) {
                fail("Wasm assembly failed: " + error.message);
            }
            nextLayout = std::move(next->layout);
            recordReads(nextLayout, codegen.elementReads, *program);
            auto imports = WasmHost::importsOf(wat);
            for (const auto& name : imports) {
                if (name != "__azora_watch_stopping" && !WasmHost::provides(name)) {
                    fail("Wasm host does not provide '" + name + "'");
                }
                nextLayout.push_back("import " + name);
            }
            if (patch && (nextLayout != layout || next->cursor > next->heapBase)) {
                reason = next->cursor > next->heapBase ? "Wasm constant space exhausted" : "Wasm imports, storage or calling convention changed";
                continue;
            }
            auto node = envVar("AZORA_NODE").value_or("node");
            build({node, "-e", "new WebAssembly.Module(require('fs').readFileSync(process.argv[1]))", binary}, run.directory);
            if (!patch) {
                auto host = "const azoraHost = " + WasmHost::glue(imports) + "\n";
                if (browser) {
                    writeFile(base + ".js", host);
                    if (!active) writeFile(path, WatchHosts::browser);
                } else writeFile(path, host + WatchHosts::wasm);
            }
            command = {node, path};
        }
        if (!current()) return;
        if ((patch || (browser && active)) && !running()) {
            active = false;
            continue;
        }
        if (!patch) {
            if (reason) std::fprintf(stderr, "[watch] restarting: %s\n", reason->c_str());
            if (!browser || !active) {
                std::fprintf(stderr, "[watch] starting %s (%s)\n", run.entry.c_str(), native ? "LLVM" : browser ? "browser" : "Wasm");
                launch(command);
                executable = path;
            }
        }
        if (patch || browser) {
            std::string message = id + " " + std::to_string(next ? next->tableSize : 0) + "\n";
            if (browser) message.insert(0, patch ? "patch " : "base ");
#ifdef _WIN32
            DWORD sent=0;
            if(!WriteFile(control,message.data(),(DWORD)message.size(),&sent,nullptr) || sent!=message.size())
                fail("watch channel closed");
#else
            int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
            flags |= MSG_NOSIGNAL;
#endif
            if (send(channel, message.data(), message.size(), flags) != (ssize_t)message.size()) fail("watch channel closed");
#endif
        }
        if (!patch) {
            initial = program;
            tokens = declarations;
            layout = std::move(nextLayout);
        }
        wasm = std::move(next);
        return;
    }
}

}  // namespace azora
