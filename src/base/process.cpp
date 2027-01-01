// See process.h.
#include "base/process.h"

#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"

#ifdef _WIN32
#include "base/windows_process.inc"
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace azora {

namespace {

/**
 * Starts [command]; its output goes to [output] when that is a descriptor. The
 * child reports why it could not run over a pipe that a successful exec closes.
 */
pid_t start(const std::vector<std::string>& command, const std::optional<std::string>& directory, int output) {
    std::vector<char*> argv;
    for (const std::string& part : command) argv.push_back(const_cast<char*>(part.c_str()));
    argv.push_back(nullptr);
    int report[2];
    if (::pipe(report) != 0) fail("cannot open a pipe");
    ::fcntl(report[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(report[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = ::fork();
    if (pid == 0) {
        if (output >= 0) {
            ::dup2(output, 1);
            ::dup2(output, 2);
        }
        if (!directory || ::chdir(directory->c_str()) == 0) ::execvp(argv[0], argv.data());
        int reason = errno;
        ssize_t ignored = ::write(report[1], &reason, sizeof reason);
        (void)ignored;
        ::_exit(127);
    }
    int reason = pid < 0 ? errno : 0;
    ::close(report[1]);
    if (pid > 0) {
        ssize_t n;
        while ((n = ::read(report[0], &reason, sizeof reason)) < 0 && errno == EINTR) {
        }
        if (n != (ssize_t)sizeof reason) reason = 0;
    }
    ::close(report[0]);
    if (reason == 0) return pid;
    if (pid > 0) ::waitpid(pid, nullptr, 0);
    std::string where = directory ? " (in directory \"" + *directory + "\")" : "";
    fail("Cannot run program \"" + command.front() + "\"" + where + ": error=" + str(reason) + ", " + std::strerror(reason));
}

int exitStatus(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : status;
}

int await(pid_t pid) {
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return exitStatus(status);
}

}  // namespace

ProcessOutput captureProcess(const std::vector<std::string>& command, const std::optional<std::string>& directory, std::optional<int> seconds) {
    int out[2];
    if (::pipe(out) != 0) fail("cannot open a pipe");
    ::fcntl(out[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(out[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = -1;
    try {
        pid = start(command, directory, out[1]);
    } catch (const CompileFailure&) {
        ::close(out[0]);
        ::close(out[1]);
        throw;
    }
    ::close(out[1]);
    std::string bytes;
    char buffer[65536];
    while (true) {
        ssize_t n = ::read(out[0], buffer, sizeof buffer);
        if (n > 0) {
            bytes.append(buffer, (size_t)n);
        } else if (n == 0 || errno != EINTR) {
            break;
        }
    }
    ::close(out[0]);
    ProcessOutput result;
    result.output = encodeUtf8(decodeUtf8(bytes));
    if (!seconds) {
        result.status = await(pid);
        return result;
    }
    double deadline = nowSeconds() + *seconds;
    while (true) {
        int status = 0;
        pid_t ended = ::waitpid(pid, &status, WNOHANG);
        if (ended == pid) {
            result.status = exitStatus(status);
            return result;
        }
        if (ended < 0 && errno != EINTR) return result;
        if (nowSeconds() >= deadline) break;
        ::usleep(2000);
    }
    ::kill(pid, SIGKILL);
    result.status = await(pid);
    result.timedOut = true;
    return result;
}

int runProcessIn(const std::string& directory, const std::vector<std::string>& command) { return await(start(command, directory, -1)); }

}  // namespace azora

#endif
