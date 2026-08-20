#!/usr/bin/env bash
# setup-macos.sh — build and sanity-check on Apple Silicon.
#
# Run from the project root:   bash setup-macos.sh

set -euo pipefail

say() { printf '\n\033[1m%s\033[0m\n' "$*"; }
warn() { printf '  \033[33m! %s\033[0m\n' "$*"; }
ok()  { printf '  \033[32mok\033[0m %s\n' "$*"; }

say "1. Toolchain"
if ! xcode-select -p >/dev/null 2>&1; then
  warn "Xcode Command Line Tools not installed."
  echo "     Run: xcode-select --install"
  echo "     Then re-run this script."
  exit 1
fi
ok "$(c++ --version | head -1)"

# Apple clang has shipped adequate C++20 since Xcode 13. Anything older will
# fail on the designated initializers and concepts-adjacent bits in the headers.
CLANG_MAJOR=$(c++ --version | head -1 | sed -n 's/.*version \([0-9]*\).*/\1/p')
if [ -n "$CLANG_MAJOR" ] && [ "$CLANG_MAJOR" -lt 13 ]; then
  warn "Apple clang $CLANG_MAJOR is old; C++20 support may be incomplete."
  echo "     Consider: brew install llvm  (then CXX=\$(brew --prefix llvm)/bin/clang++)"
fi

say "2. Hardware"
CHIP=$(sysctl -n machdep.cpu.brand_string 2>/dev/null || echo unknown)
PCORES=$(sysctl -n hw.perflevel0.logicalcpu 2>/dev/null || echo '?')
ECORES=$(sysctl -n hw.perflevel1.logicalcpu 2>/dev/null || echo '?')
PAGESIZE=$(sysctl -n hw.pagesize 2>/dev/null || echo '?')
ok "$CHIP"
ok "performance cores: $PCORES   efficiency cores: $ECORES"
ok "page size: $PAGESIZE bytes"

if [ "$PCORES" != "?" ] && [ "$PCORES" -lt 3 ]; then
  warn "Only $PCORES performance cores. The pipeline needs 3 threads; expect"
  echo "     queueing delay to reflect scheduling rather than the engine."
fi

# Low power mode parks the P-cores and makes every latency number meaningless.
LPM=$(pmset -g 2>/dev/null | awk '/lowpowermode/ {print $2}' || echo 0)
if [ "${LPM:-0}" = "1" ]; then
  warn "Low Power Mode is ON. Turn it off before benchmarking:"
  echo "     System Settings > Battery > Low Power Mode: Never"
fi

if pmset -g batt 2>/dev/null | grep -q "Battery Power"; then
  warn "Running on battery. Plug in before benchmarking — the SoC clocks down."
fi

say "3. Build"
make clean >/dev/null 2>&1 || true
make info
make -j"$(sysctl -n hw.ncpu)" 2>&1 | grep -Ei 'error|warning' && {
  warn "build produced diagnostics (above)"
} || ok "compiled clean"

say "4. Correctness"
./build/tests | tail -3

say "5. Quick benchmark"
./build/bench --messages 1000000 --symbols 4 --no-cdf --no-pipeline

say "Done."
cat <<'EOF'
  Full run (includes the threaded pipeline and CDF plots):
      make run

  Race detector over the ring and seqlock:
      make tsan

  Time Profiler trace, opens in Instruments:
      make profile
EOF
