#include "driver/native_watch.h"

#include "base/failure.h"
#include "base/fs.h"
#include "base/process.h"
#include "base/text.h"
#include "driver/toolchain.h"
#include "driver/ios_watch.h"
#include "driver/watch_hosts.h"
#include "driver/windows_watch.h"

#include <algorithm>
#include <cstdio>

namespace azora {
namespace {

using Command = std::vector<std::string>;

std::string checked(const Command& command, const std::string& directory) {
    auto output = captureProcess(command, directory);
    if (output.status) {
        if (!output.output.empty()) std::fprintf(stderr, "%s\n", trimEnd(output.output).c_str());
        fail(command.front() + " failed (status " + std::to_string(output.status) + ")");
    }
    return trimEnd(output.output);
}

// adb shell accepts a single remote command, even when given multiple argv
// entries. Quote *every* data argument, including forwarded program args.
std::string quoted(const std::string& value) {
    return "'" + replaceAll(value, "'", "'\\''") + "'";
}

}  // namespace

NativeWatch::NativeWatch(const WatchRun& run) : run(run) {
    const auto& target = run.target;
    if (target.empty()) {
#ifdef _WIN32
        format = Format::Coff;
#elif defined(__APPLE__)
        format = Format::MachO;
#elif defined(__linux__)
        format = Format::Elf;
#else
        fail("LLVM watch requires a supported native host or an explicit target");
#endif
        return;
    }
    runner = envVar("AZORA_LLVM_RUNNER").value_or("");
    if (target == "arm64-apple-macosx" || target == "x86_64-apple-macosx") {
        format = Format::MachO;
    } else if (target == "arm64-apple-ios-simulator" || target == "x86_64-apple-ios-simulator") {
        format = Format::MachO;
        simulator = true;
    } else if (target == "arm64-apple-ios") {
        format = Format::MachO;
        if (runner.empty() || !envVar("AZORA_CODESIGN_IDENTITY"))
            fail("iOS device watch requires a development-signed app runner (AZORA_LLVM_RUNNER and AZORA_CODESIGN_IDENTITY)");
    } else if (target == "x86_64-pc-windows-msvc" || target == "aarch64-pc-windows-msvc") {
        format = Format::Coff;
    } else if (target == "x86_64-unknown-linux-gnu" || target == "aarch64-unknown-linux-gnu") {
        format = Format::Elf;
#if !defined(__linux__)
        if (runner.empty()) fail("a Linux target on this host requires AZORA_LLVM_RUNNER");
#endif
    } else if (target == "aarch64-linux-android") {
        format = Format::Elf;
        android = true;
        if (runner.empty()) {
            auto sdk = envVar("ANDROID_HOME").value_or(envVar("ANDROID_SDK_ROOT").value_or(""));
            adb = {envVar("AZORA_ADB").value_or(sdk.empty() ? "adb" : sdk + "/platform-tools/adb")};
            auto serial = envVar("ANDROID_SERIAL");
            if (!serial || serial->empty()) fail("set ANDROID_SERIAL to the development device or emulator");
            adb.insert(adb.end(), {"-s", *serial});
        }
    } else {
        fail("unsupported LLVM watch target: " + target);
    }
}

std::string NativeWatch::device(Command args) const {
    args.insert(args.begin(), adb.begin(), adb.end());
    return checked(args, run.directory);
}

NativeWatch::~NativeWatch() {
    if (remote.empty()) return;
    try {
        for (const auto& file : uploads) device({"shell", "rm -f " + quoted(file)});
        device({"shell", "rmdir " + quoted(remote)});
    } catch (const CompileFailure& e) {
        std::fprintf(stderr, "[watch] device cleanup failed for %s: %s\n", remote.c_str(), e.message.c_str());
    }
}

std::string NativeWatch::pathForTool(const std::string& path) const {
    if (!windows() || !runner.empty()) return path;
    return checked({"wslpath", "-w", path}, run.directory);
}

std::string NativeWatch::hostText(bool takesArguments) const {
    std::string host = "#define _GNU_SOURCE\n#define AZORA_CHANNEL " + std::to_string(usesStdin() ? 0 : 3) + "\n";
    host += takesArguments
        ? "extern int __az_user_main(int, char**);\n#define AZORA_ENTRY __az_user_main(argc-1, argv+1)\n"
        : "extern int __az_user_main(void);\n#define AZORA_ENTRY __az_user_main()\n";
    if (iosApp()) return host + "#define AZORA_UIKIT\n" + WatchHosts::native + WatchHosts::ios;
    return host + WatchHosts::channel + (windows() ? WatchHosts::windows : WatchHosts::native);
}

bool NativeWatch::iosApp() const {
    return !runner.empty() && (simulator || run.target == "arm64-apple-ios") && envVar("AZORA_IOS_BUNDLE_ID").has_value();
}

Command NativeWatch::windowsLinkFlags() {
    // LLVM input bypasses Clang's C frontend, so an IR-only DLL has no
    // /DEFAULTLIB directive from -fms-runtime-lib. Both images must use
    // the same CRT for allocations and file handles passed across reloads.
    return {"-fms-runtime-lib=dll", "-fuse-ld=lld",
            "-Xlinker", "/nodefaultlib:libcmt", "-Xlinker", "/defaultlib:msvcrt"};
}

void NativeWatch::link(const std::string& work, const std::string& path, const std::string& executable,
                       const LlvmUnits::LiveModule& module, bool patch) {
    Command tool;
    std::string target = run.target;
    if (android) {
        // Native ELF TLS is available from API 29. Both images must use the
        // same TLS model for the allocator and the program's thread locals.
        target += "29";
        auto ndk = envVar("ANDROID_NDK_HOME").value_or(envVar("ANDROID_NDK_ROOT").value_or(""));
        if (!ndk.empty()) {
#ifdef __APPLE__
            const char* host = "darwin-x86_64";
#else
            const char* host = "linux-x86_64";
#endif
            tool = {ndk + "/toolchains/llvm/prebuilt/" + host + "/bin/clang"};
        } else if (!envVar("AZORA_CLANG")) fail("Android watch needs ANDROID_NDK_HOME or AZORA_CLANG");
    }
    if (simulator || target == "arm64-apple-ios")
        tool = {"xcrun", "--sdk", simulator ? "iphonesimulator" : "iphoneos", "clang"};
    if (windows() && runner.empty()) tool = {envVar("AZORA_CLANG").value_or("clang.exe")};
    if (tool.empty()) {
        auto clang = findClang();
        if (!clang) fail("LLVM watch requires clang (set AZORA_CLANG)");
        tool = {*clang};
    }
    if (target == "arm64-apple-ios" || simulator) {
        // Unversioned arm64-apple-ios defaults to iOS 7, before native TLS.
        // CoreDevice (devicectl) supports iOS 17 and later.
        target.insert(target.find("-ios") + 4, envVar("IPHONEOS_DEPLOYMENT_TARGET").value_or("17.0"));
    }
    if (!target.empty()) tool.push_back("--target=" + target);
    // Drop unused internal runtime helpers before linking. For example
    // Android has pthread_join but no pthread_cancel. Public trampolines
    // remain externally visible and their dispatch loads are atomic.
    tool.push_back("-O1");
    auto ir = work + "/current.ll";
    writeFile(ir, patch ? module.text : withRenamedMain(module.text));
    tool.insert(tool.end(), {pathForTool(ir), "-o", pathForTool(path)});
    if (windows()) {
        auto flags = windowsLinkFlags();
        tool.insert(tool.end(), flags.begin(), flags.end());
        if (patch) tool.insert(tool.end(), {"-shared", pathForTool(executable + ".lib")});
        else tool.insert(tool.end(), {"-Xlinker", "/implib:" + pathForTool(path + ".lib")});
    } else {
        tool.insert(tool.end(), {"-fPIC", "-pthread"});
        if (format == Format::MachO) {
            if (patch) tool.insert(tool.end(), {"-bundle", "-Xlinker", "-bundle_loader", "-Xlinker", executable});
            else tool.push_back("-Wl,-export_dynamic");
        } else {
            tool.insert(tool.end(), {patch ? "-shared" : "-rdynamic", "-ldl", "-lm"});
        }
    }
    if (!patch) {
        auto host = work + (iosApp() ? "/host.m" : "/host.c");
        writeFile(host, hostText(module.takesArguments));
        tool.push_back(pathForTool(host));
        if (iosApp()) tool.insert(tool.end(), {"-fobjc-arc", "-framework", "UIKit", "-framework", "Foundation"});
        for (const auto& arg : run.linkArguments) {
            tool.push_back(startsWith(arg, "/") ? pathForTool(arg) : arg);
        }
    }
    checked(tool, run.directory);
    if (run.target == "arm64-apple-ios")
        checked({"codesign", "--force", "--sign", *envVar("AZORA_CODESIGN_IDENTITY"), path}, run.directory);
    if (android && runner.empty()) {
        if (remote.empty()) {
            const std::string prefix = "/data/local/tmp/azora-watch-";
            auto dir = device({"shell", "mktemp -d " + prefix + "XXXXXX"});
            if (!startsWith(dir, prefix) || dir.size() != prefix.size() + 6 || contains(dir, "..") ||
                dir.find('/', prefix.size()) != std::string::npos) fail("cannot create Android watch directory");
            remote = dir;
        }
        auto file = remote + "/" + substringAfterLast(path, "/");
        device({"push", path, file});
        uploads.push_back(file);
        device({"shell", "chmod " + std::string(patch ? "400 " : "500 ") + quoted(file)});
    }
}

Command NativeWatch::command(const std::string& executable, const std::string& work) const {
    Command result;
    if (!runner.empty()) {
        result = {runner, executable, work};
    } else if (android) {
        result = adb;
        std::string cmd = "exec " + quoted(remote + "/" + substringAfterLast(executable, "/")) + " " + quoted(remote);
        for (const auto& arg : run.arguments) cmd += " " + quoted(arg);
        result.insert(result.end(), {"shell", "-T", cmd});
        return result;
    } else {
        if (simulator) {
            auto id = envVar("AZORA_SIMULATOR").value_or("booted");
            result = {"xcrun", "simctl", "spawn"};
            if (id != "booted") result.push_back("--standalone");
            result.push_back(id);
        }
        result.insert(result.end(), {executable, pathForTool(work)});
    }
    result.insert(result.end(), run.arguments.begin(), run.arguments.end());
    return result;
}

}  // namespace azora
