// Runtime entry points built only for watched programs. Commands name a
// completed artifact by generation number in the session's private directory.
#pragma once

namespace azora::WatchHosts {

// Blocking in fscanf while another thread exits can deadlock libc's stream
// cleanup. Only the loader reads this descriptor, without any FILE locks.
inline constexpr const char* channel = R"C(
#include <stdio.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <errno.h>
#include <unistd.h>
#endif
static int next_generation(unsigned long long* id) {
    char line[64];
    for (unsigned i = 0; i < sizeof(line); ++i) {
#ifdef _WIN32
        DWORD n;
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), &line[i], 1, &n, NULL) || !n) return 0;
#else
        ssize_t n;
        do n = read(AZORA_CHANNEL, &line[i], 1); while (n < 0 && errno == EINTR);
        if (n != 1) return 0;
#endif
        if (line[i] == '\n') {
            line[i] = 0;
            unsigned slots;
            return sscanf(line, "%llu %u", id, &slots) == 2;
        }
    }
    return 0;
}
)C";

inline constexpr const char* native = R"C(
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

extern _Atomic(void*) __azora_live;
static atomic_bool stopping;
_Bool __azora_watch_stopping(void) { return atomic_load(&stopping); }

#ifdef AZORA_UIKIT
static char* next_patch(const char* directory);
#else
static char* next_patch(const char* directory) {
    unsigned long long id;
    char* path = NULL;
    if (!next_generation(&id)) return NULL;
    if (asprintf(&path, "%s/%llu.patch", directory, id) < 0) return NULL;
    return path;
}
#endif

static void* listen_for_code(void* directory) {
    char* path;
    while ((path = next_patch(directory))) {
        void* image = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        unlink(path);
        free(path);
        void* table = image ? dlsym(image, "__azora_patch") : NULL;
        if (!table) {
            fprintf(stderr, "[watch] load failed: %s, keeping running program\n", dlerror());
            if (image) dlclose(image);
            continue;
        }
        // Old frames, function pointers and constant strings can still
        // refer to every previously published image. Keep them mapped.
        atomic_store_explicit(&__azora_live, table, memory_order_release);
        fprintf(stderr, "[watch] hot reload applied\n");
    }
    atomic_store(&stopping, 1);
    sleep(2);
    _exit(0);
}

#ifdef AZORA_UIKIT
static int run_program(int argc, char** argv) {
#else
int main(int argc, char** argv) {
    fcntl(AZORA_CHANNEL, F_SETFD, FD_CLOEXEC);
#endif
    setvbuf(stdout, NULL, _IONBF, 0);
    pthread_t loader;
    if (pthread_create(&loader, NULL, listen_for_code, argv[1])) {
        fprintf(stderr, "[watch] unable to start native loader\n");
        return 1;
    }
    argv[1] = argv[0];
    return AZORA_ENTRY;
}
)C";

inline constexpr const char* wasm = R"JS(
const fs = require('node:fs')
const { performance } = require('node:perf_hooks')
let stopping = false
const byte = Buffer.alloc(1)
function output(fd, text) {
    const bytes = Buffer.from(text)
    for (let offset = 0; offset < bytes.length;) {
        const n = fs.writeSync(fd, bytes, offset, bytes.length - offset)
        if (!n) throw new Error('short stream write')
        offset += n
    }
}
const host = azoraHost(text => output(1, text), {
    readByte() {
        try { return fs.readSync(0, byte, 0, 1, null) ? byte[0] : -1 } catch { return -2 }
    },
    writeByte(channel, value) {
        if (channel !== 1 && channel !== 2) return 0
        byte[0] = value
        try { return +(fs.writeSync(channel, byte) === 1) } catch { return 0 }
    },
    writeError: text => output(2, text),
    __azora_watch_stopping() { poll(); return stopping }
}, process.argv.slice(3))
const dir = process.argv[2]
const buffer = Buffer.alloc(4096)
const sleeper = new Int32Array(new SharedArrayBuffer(4))
let next = 0, pending = ''
function load(path) {
    const bytes = fs.readFileSync(path)
    fs.unlinkSync(path)
    const module = new WebAssembly.Module(bytes)
    return new WebAssembly.Instance(module, host.imports)
}
function poll() {
    const now = performance.now()
    if (now < next) return
    next = now + 15
    let size
    try {
        size = fs.readSync(3, buffer, 0, buffer.length, null)
    } catch (e) {
        if (e.code === 'EAGAIN' || e.code === 'EINTR') return
        throw e
    }
    if (!size) {
        stopping = true
        return
    }
    pending += buffer.toString('ascii', 0, size)
    const commands = pending.split('\n')
    pending = commands.pop()
    for (const command of commands) {
        const [id, slots] = command.split(' ')
        try {
            const table = host.imports.state.__live_table
            if (slots > table.length) table.grow(slots - table.length)
            // There is no start function. Instantiation checks imports and
            // segment bounds, then installs all entries before Wasm resumes.
            const path = dir + '/' + id + '.patch'
            load(path)
            fs.writeSync(2, '[watch] hot reload applied\n')
        } catch (error) {
            fs.writeSync(2, '[watch] load failed: ' + error + ', keeping running program\n')
        }
    }
}
host.imports.live = {
    poll,
    delay(ms) {
        const end = performance.now() + ms
        while (ms > 0 && !stopping) {
            Atomics.wait(sleeper, 0, 0, Math.min(ms, 50))
            poll()
            ms = end - performance.now()
        }
    }
}
const initial = load(__filename + '.wasm')
host.attach(initial)
host.imports.state = initial.exports
initial.exports.__live_init?.()
initial.exports.main()
)JS";

}  // namespace azora::WatchHosts
