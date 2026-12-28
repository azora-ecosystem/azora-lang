#pragma once

#include "backend/llvm_units.h"
#include "driver/watch.h"

namespace azora {

// Only explicit cross targets use an external launcher. The launcher's
// standard input carries the watch protocol. Direct execution uses fd 3.
class NativeWatch {
public:
    explicit NativeWatch(const WatchRun& run);
    ~NativeWatch();
    bool windows() const { return format == Format::Coff; }
    static std::vector<std::string> windowsLinkFlags();
    bool usesStdin() const { return simulator || android || windows() || !runner.empty(); }
    std::string hostText(bool takesArguments) const;
    void link(const std::string& work, const std::string& path, const std::string& executable,
              const LlvmUnits::LiveModule& module, bool patch);
    std::vector<std::string> command(const std::string& executable, const std::string& work) const;

private:
    enum class Format { MachO, Elf, Coff };
    const WatchRun& run;
    Format format;
    bool simulator = false;
    bool android = false;
    std::string runner;
    std::string remote;
    std::vector<std::string> adb;
    std::vector<std::string> uploads;
    bool iosApp() const;
    std::string device(std::vector<std::string> args) const;
    std::string pathForTool(const std::string& path) const;
};

}  // namespace azora
