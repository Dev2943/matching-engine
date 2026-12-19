#!/usr/bin/env bash
# Build the browser engine: the unmodified headers in include/md/ plus the thin
# C interface in wasm/engine_api.cpp, compiled to WebAssembly (WASI reactor).
#
# Needs clang/lld 18 with wasm32 support and a WASI sysroot with libc++.
# Ubuntu 24.04:  apt install clang lld wasi-libc libc++-18-dev-wasm32 \
#                            libc++abi-18-dev-wasm32 libclang-rt-18-dev-wasm32
set -euo pipefail
cd "$(dirname "$0")/.."
# -fwasm-exceptions only so huge_alloc.hpp's `throw std::bad_alloc()` compiles
# unchanged; wasm/cxa_stubs.cpp turns any throw into an abort.
clang++ --target=wasm32-wasi -std=c++20 -O3 -fwasm-exceptions \
  -Iinclude -mexec-model=reactor \
  -Wl,--strip-all -Wl,--initial-memory=33554432 -Wl,--max-memory=268435456 \
  -o site/engine.wasm wasm/engine_api.cpp wasm/cxa_stubs.cpp
ls -l site/engine.wasm
