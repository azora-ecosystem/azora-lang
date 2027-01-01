#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
compiler=clang++
if [[ ${MSYSTEM:-} != CLANG64 ]]; then
    compiler=build/windows/cxx
    mkdir -p build/windows
    cat > "$compiler" <<'WRAPPER'
#!/usr/bin/env bash
exec zig c++ -target x86_64-windows-gnu "$@"
WRAPPER
    chmod +x "$compiler"
fi
make -j"${JOBS:-6}" BUILD=windows CXX="$compiler" BINARY=build/windows/azora.exe \
    CXXFLAGS="-std=c++20 -O1 -fno-rtti -fwrapv -Isrc -MMD -MP -DNOMINMAX" \
    LDFLAGS="-Wl,--stack,67108864 -lws2_32" build/windows/azora.exe
