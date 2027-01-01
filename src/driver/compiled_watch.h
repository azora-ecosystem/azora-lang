#pragma once

#include "backend/hot_reload.h"
#include "driver/watch.h"

#include <sys/types.h>

namespace azora {

struct WasmLiveState;
class NativeWatch;

// One process per compatible sequence of builds. Only the compiler owns the
// writable end of the command socket. Programs keep stdin, stdout and stderr.
class CompiledWatch {
public:
    explicit CompiledWatch(const WatchRun& run);
    ~CompiledWatch();
    bool running();
    void apply(HotReload::Program program, const std::vector<std::string>& declarations,
               const std::function<bool()>& current);

private:
    const WatchRun& run;
    std::string work;
    uint64_t serial = 0;
#ifdef _WIN32
    void *child=nullptr,*control=nullptr;
#else
    pid_t pid = -1;
    int channel = -1;
#endif
    HotReload::Program initial;
    std::vector<std::string> tokens;
    std::vector<std::string> layout;
    std::string executable;
    std::unique_ptr<WasmLiveState> wasm;
    std::unique_ptr<NativeWatch> target;

    void stop();
    void launch(std::vector<std::string> command);
};

}  // namespace azora
