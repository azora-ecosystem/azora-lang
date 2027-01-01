#include "driver/run_text.h"

#include "backend/interp_value.h"
#include "backend/ir_interpreter.h"
#include "base/dump.h"
#include "base/text.h"
#include "driver/analysis_protocol.h"
#include "frontend/lexer.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <functional>
#include <string_view>

#ifdef _WIN32
#include <memory>
#else
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#endif
#include <unistd.h>

namespace azora {

namespace {

const char* failureClassName(FailureKind kind) {
    switch (kind) {
        case FailureKind::IllegalState: return "IllegalStateException";
        case FailureKind::IllegalArgument: return "IllegalArgumentException";
        case FailureKind::NumberFormat: return "NumberFormatException";
        case FailureKind::IndexOutOfBounds: return "IndexOutOfBoundsException";
        case FailureKind::NoSuchElement: return "NoSuchElementException";
        case FailureKind::ClassCast: return "ClassCastException";
        case FailureKind::NullPointer: return "NullPointerException";
        case FailureKind::StackOverflow: return "StackOverflowError";
        case FailureKind::GpuCompile: return "GpuCompileException";
        case FailureKind::UnsupportedOperation: return "UnsupportedOperationException";
    }
    return "Exception";
}

/** How long one interpreted run may take before it is reported as a timeout. */
constexpr int RUN_SECONDS = 20;

void writeAll(int fd, std::string_view text) {
    while (!text.empty()) {
        ssize_t n = ::write(fd, text.data(), text.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        text.remove_prefix((size_t)n);
    }
}

/** The name a compiler failure raised during a run is reported by. */
const char* failureName(FailureKind kind) {
    switch (kind) {
        case FailureKind::IllegalState: return "IllegalState";
        case FailureKind::IllegalArgument: return "IllegalArgument";
        case FailureKind::NumberFormat: return "NumberFormat";
        case FailureKind::IndexOutOfBounds: return "IndexOutOfBounds";
        case FailureKind::NoSuchElement: return "NoSuchElement";
        case FailureKind::ClassCast: return "ClassCast";
        case FailureKind::NullPointer: return "NullPointer";
        case FailureKind::StackOverflow: return "StackOverflow";
        case FailureKind::GpuCompile: return "GpuCompile";
        case FailureKind::UnsupportedOperation: return "UnsupportedOperation";
    }
    return "Runtime";
}

/** How a run ended by a failure is reported: its kind's name, then its message (the name again when it has none). */
std::string endedBy(const std::string& name, const std::string& message) {
    return "=== failure " + name + "\n" + message + "\n";
}

/** What a bounded run wrote, and how it ended: nothing when its body returned. */
struct BoundedRun {
    std::string written;
    std::string ended;
};

/**
 * Runs [body] in a process of its own, given at most RUN_SECONDS. The body
 * writes its output to the first descriptor it is handed and reports how it
 * ended on the second.
 */
BoundedRun bounded(const std::function<void(int written, int ended)>& body) {
#ifdef _WIN32
    // Windows case isolation and the deadline are provided by the case runner.
    using File=std::unique_ptr<FILE,decltype(&fclose)>;
    File out(tmpfile(),fclose),end(tmpfile(),fclose);
    if(!out || !end) fail("cannot create case output");
    body(fileno(out.get()),fileno(end.get()));
    auto readAll=[](FILE *stream) {
        rewind(stream);
        std::string text;
        char data[4096];
        while(auto n=fread(data,1,sizeof data,stream)) text.append(data,n);
        return text;
    };
    BoundedRun run{readAll(out.get()),readAll(end.get())};
#else
    int out[2];
    int end[2];
    if (::pipe(out) != 0) fail("cannot open a pipe");
    if (::pipe(end) != 0) fail("cannot open a pipe");
    std::fflush(nullptr);
    pid_t child = ::fork();
    if (child < 0) fail("cannot start a process");
    if (child == 0) {
        ::close(out[0]);
        ::close(end[0]);
        body(out[1], end[1]);
        ::_exit(0);
    }
    ::close(out[1]);
    ::close(end[1]);
    BoundedRun run;
    std::string* sinks[2] = {&run.written, &run.ended};
    pollfd fds[2] = {{out[0], POLLIN, 0}, {end[0], POLLIN, 0}};
    int open = 2;
    bool timedOut = false;
    char buffer[65536];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(RUN_SECONDS);
    while (open > 0) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) {
            timedOut = true;
            break;
        }
        int ready = ::poll(fds, 2, (int)left);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < 2; i++) {
            if (fds[i].fd < 0 || (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
            ssize_t n = ::read(fds[i].fd, buffer, sizeof buffer);
            if (n > 0) {
                sinks[i]->append(buffer, (size_t)n);
            } else if (n == 0 || errno != EINTR) {
                ::close(fds[i].fd);
                fds[i].fd = -1;
                open--;
            }
        }
    }
    if (timedOut) ::kill(child, SIGKILL);
    for (pollfd& fd : fds) {
        if (fd.fd >= 0) ::close(fd.fd);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    if (timedOut) {
        run.ended = "=== timeout\n";
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        run.ended = "=== crashed " + str(status) + "\n";
    }
#endif
    return run;
}

/** Reports a failure that ended a run on [ended]. */
void reportFailure(int ended, std::exception_ptr failure) {
    try {
        std::rethrow_exception(failure);
    } catch (const interp::InterpError& error) {
        writeAll(ended, endedBy(interp::throwableName(error.kind), error.messageOrName()));
    } catch (const CompileFailure& error) {
        writeAll(ended, endedBy(failureName(error.kind), error.message));
    }
}

}  // namespace

std::string failureText(const CompileFailure& failure) {
    Dumper d;
    d.raw("(Failure ");
    d.raw(failureClassName(failure.kind));
    d.raw(" ");
    d.quoted(failure.message);
    d.raw(")");
    return std::move(d.out);
}

std::string interpretRun(const IrProgram& ir, const std::vector<std::string>& arguments) {
    BoundedRun ran = bounded([&](int written, int ended) {
        IrInterpreter interpreter;
        interpreter.programArgs = arguments;
        interpreter.outputSink = [written](const std::string& text) { writeAll(written, text); };
        try {
            interpreter.interpret(ir);
        } catch (...) {
            reportFailure(ended, std::current_exception());
        }
    });
    std::string out = "=== output\n" + ran.written + "\n" + ran.ended;
    if (!ir.tests().empty()) {
        BoundedRun tested = bounded([&](int written, int ended) {
            IrInterpreter interpreter;
            std::vector<TestResult> results;
            try {
                results = interpreter.runTests(ir);
            } catch (...) {
                reportFailure(ended, std::current_exception());
            }
            std::string text;
            for (const TestResult& result : results) {
                text += result.passed ? "pass " : "fail ";
                text += result.name;
                if (result.message) text += ": " + *result.message;
                text += "\n";
            }
            writeAll(written, text);
        });
        out += "=== tests\n" + tested.written + tested.ended;
    }
    return out;
}

namespace AnalysisText {

std::string protocol(const AnalysisSnapshot& snapshot) { return AnalysisProtocol(snapshot).line(0, "") + "\n"; }

std::string queries(const AnalysisSnapshot& snapshot, const SourceUnit& unit) {
    AnalysisProtocol protocol(snapshot);
    std::vector<Token> tokens;
    try {
        tokens = Lexer(unit.text).tokenize();
    } catch (const CompileFailure&) {
    }
    std::string out;
    StringLineIndex lines(unit.text);
    for (const Token& token : tokens) {
        if (token.type != TokenType::IDENTIFIER || token.line < 1 || token.column < 1) continue;
        std::optional<int32_t> offset = lines.offset(SourcePosition{token.line - 1, token.column - 1});
        if (!offset) continue;
        std::string hover = protocol.hover(unit.id, *offset);
        std::string definition = protocol.definition(unit.id, *offset);
        std::string complete = protocol.complete(unit.id, *offset, "");
        if (hover == "null" && definition == "null" && complete == "[]") continue;
        out += str(token.line) + ":" + str(token.column) + " {\"hover\":" + hover + ",\"definition\":" + definition + ",\"complete\":" + complete + "}\n";
    }
    return out;
}

std::string facts(const AnalysisSnapshot& snapshot) {
    AnalysisProtocol protocol(snapshot);
    auto json = [](const std::string& value) { return AnalysisProtocol::json(value); };
    std::string out;
    for (const auto& [id, symbol] : snapshot.semanticFacts.symbols) {
        out += "symbol " + json(id) + " " + json(symbol.name) + " " + json(symbol.kind) + " " + json(symbol.type) + " " +
               (symbol.declaration ? protocol.range(*symbol.declaration) : "null") + "\n";
    }
    for (const SemanticOccurrence& occurrence : snapshot.semanticFacts.occurrences) {
        std::string visible, members;
        for (const std::string& id : occurrence.visible) visible += (visible.empty() ? "" : ",") + json(id);
        for (const std::string& id : occurrence.members) members += (members.empty() ? "" : ",") + json(id);
        out += "occurrence " + protocol.range(occurrence.span) + " " + (occurrence.type ? json(*occurrence.type) : "null") + " " +
               (occurrence.symbol ? json(*occurrence.symbol) : "null") + " [" + visible + "] [" + members + "]\n";
    }
    return out;
}

}  // namespace AnalysisText
}  // namespace azora
