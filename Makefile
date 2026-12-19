CXX ?= c++

UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

# Probe a flag rather than assuming it. -march=native is a hard error on Apple
# clang for arm64, and -mcpu=native only works on newer clang, so guessing from
# the platform name isn't enough.
probe = $(shell $(CXX) $(1) -x c++ -c /dev/null -o /dev/null 2>/dev/null && echo $(1))

ifeq ($(UNAME_S)-$(UNAME_M),Darwin-arm64)
  ARCHFLAGS := $(or $(call probe,-mcpu=native),$(call probe,-mcpu=apple-m1))
else
  ARCHFLAGS := $(call probe,-march=native)
endif

CXXFLAGS ?= -std=c++20 -O3 $(ARCHFLAGS) -DNDEBUG -Wall -Wextra -Iinclude
LDFLAGS  ?= -pthread

BIN := build
.PHONY: all test run bench stream venue terminal clean asan tsan profile info bench-match bench-pipeline wasm

all: $(BIN)/bench $(BIN)/tests $(BIN)/tests_matching $(BIN)/tests_gateway $(BIN)/tests_md $(BIN)/bench_match $(BIN)/bench_pipeline $(BIN)/venue $(BIN)/stream

info:
	@echo "platform : $(UNAME_S) $(UNAME_M)"
	@echo "compiler : $(shell $(CXX) --version | head -1)"
	@echo "archflags: $(if $(ARCHFLAGS),$(ARCHFLAGS),none detected)"

$(BIN):
	@mkdir -p $(BIN)

$(BIN)/bench: src/bench_main.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

# Long-running streaming server for the dashboard. Emits NDJSON on stdout.
$(BIN)/stream: src/stream_main.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

# Tests build at -O2 without -DNDEBUG: -O3 plus arch tuning can hide UB that a
# lower level exposes, and we want the checks, not the speed.
$(BIN)/tests: tests/test_book.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Iinclude $< -o $@ $(LDFLAGS)

# Matching engine: separate binary, separate suite. The feed-handler tests must
# keep passing unchanged -- that is the evidence the new layer was added rather
# than grafted into the existing one.
$(BIN)/tests_matching: tests/test_matching.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Iinclude $< -o $@ $(LDFLAGS)

$(BIN)/tests_gateway: tests/test_gateway.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Iinclude $< -o $@ $(LDFLAGS)

$(BIN)/tests_md: tests/test_market_data.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Iinclude $< -o $@ $(LDFLAGS)

$(BIN)/bench_match: src/bench_match.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

$(BIN)/bench_pipeline: src/bench_pipeline.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

# The venue: engine + gateway + feed + simulator as a long-running process.
$(BIN)/venue: src/venue_main.cpp $(wildcard include/md/*.hpp) | $(BIN)
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

test: $(BIN)/tests $(BIN)/tests_matching $(BIN)/tests_gateway $(BIN)/tests_md
	@echo "--- feed handler ---"
	./$(BIN)/tests
	@echo
	@echo "--- matching engine ---"
	./$(BIN)/tests_matching
	@echo
	@echo "--- order gateway ---"
	./$(BIN)/tests_gateway
	@echo
	@echo "--- market data feed ---"
	./$(BIN)/tests_md

bench-match: $(BIN)/bench_match
	./$(BIN)/bench_match

bench-pipeline: $(BIN)/bench_pipeline
	./$(BIN)/bench_pipeline

run: $(BIN)/bench
	./$(BIN)/bench --messages 2000000 --symbols 4

# Feed handler vs the std::map baseline. Named to match bench-match and
# bench-pipeline, so the three benchmarks are discoverable together.
bench: $(BIN)/bench
	./$(BIN)/bench --messages 2000000 --symbols 4

stream: $(BIN)/stream
	./$(BIN)/stream --symbols 4 --rate 12 --fps 30

# Trading terminal: venue process behind a WebSocket bridge.
terminal: $(BIN)/venue
	cd web && node venue_bridge.js

# Both sanitizers work with Apple clang. Hand-rolled lock-free code is exactly
# the category where "it passed a thousand runs" proves nothing, so run tsan
# before believing the ring or the seqlock.
tsan: | $(BIN)
	$(CXX) -std=c++20 -O1 -g -fsanitize=thread -Iinclude tests/test_book.cpp \
	  -o $(BIN)/tests_tsan $(LDFLAGS)
	./$(BIN)/tests_tsan

asan: | $(BIN)
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -Iinclude \
	  tests/test_book.cpp -o $(BIN)/tests_asan $(LDFLAGS)
	./$(BIN)/tests_asan

ifeq ($(UNAME_S),Darwin)
# No perf on macOS. xctrace drives the same Time Profiler that Instruments.app
# uses; open the resulting .trace bundle to get the flamegraph equivalent.
profile: $(BIN)/bench
	xctrace record --template 'Time Profiler' --output bench.trace \
	  --launch -- ./$(BIN)/bench --messages 1000000 --no-naive --no-cdf
	@echo "open bench.trace"
else
profile: $(BIN)/bench
	perf record -F 2000 -g --call-graph dwarf -- \
	  ./$(BIN)/bench --messages 1000000 --no-naive --no-cdf
	perf script | stackcollapse-perf.pl | flamegraph.pl > flamegraph.svg
	@echo "wrote flamegraph.svg"
endif

# Browser build of the engine for site/ (needs clang with a wasm32-wasi sysroot; see wasm/build.sh)
wasm:
	./wasm/build.sh

clean:
	rm -rf $(BIN) perf.data perf.data.old flamegraph.svg bench.trace
