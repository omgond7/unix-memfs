# MiniFS Makefile (GNU Make; compatible with make 3.81 shipped on macOS)
#
# Targets:
#   all       build fsserver and fsclient
#   test      build and run unit + integration tests (tests/unit, tests/integration)
#   lint      run low-level I/O lint (scripts/lint_io.sh)
#   remote-test TLS/TCP end-to-end with the real binaries (scripts/test_remote.sh)
#   crash-test  kill -9 / restart tests with the real binaries (scripts/test_crash_recovery.sh)
#   asan      clean rebuild + tests with AddressSanitizer
#   ubsan     clean rebuild + tests with UndefinedBehaviorSanitizer
#   tsan      clean rebuild + tests with ThreadSanitizer (warns if unavailable)
#   sanitize  asan, ubsan, tsan in sequence
#   bench     benchmarks (not yet configured)
#   clean     remove build/ and binaries
#
# Options:
#   CXX=g++        override the compiler (default: clang++)
#   RELEASE=1      build with -O2 -DNDEBUG instead of -g -O0
#
# Adding sources: any .cpp in src/common/ is compiled into both executables and
# the test binary automatically. Server and client code (except main.cpp) is also
# linked into the test binary. Add server-only code to src/server/ and
# client-only code to src/client/ (main.cpp plus any other .cpp there).
# Adding tests: create tests/unit/test_<module>.cpp (or tests/integration/); it is picked up
# automatically. Tests use Google Test (EXPECT_*, ASSERT_*).

CXX ?= clang++
# Object/binary directory. Benchmarks build optimised code into build-release/.
BUILD ?= build

ifeq ($(RELEASE),1)
OPTFLAGS = -O2 -DNDEBUG
else
OPTFLAGS = -g -O0
endif

CXXFLAGS = -std=c++17 -Wall -Wextra -Wpedantic -Werror -Wno-unused-parameter $(OPTFLAGS)
CPPFLAGS = -Iinclude
LDFLAGS =
LDLIBS = -pthread

# --- Google Test discovery (Homebrew on macOS, pkg-config/system on Linux) ---
GTEST_PREFIX ?= $(shell brew --prefix googletest 2>/dev/null)
ifneq ($(wildcard $(GTEST_PREFIX)/include/gtest),)
GTEST_INC = -isystem $(GTEST_PREFIX)/include
GTEST_LIBS = -L$(GTEST_PREFIX)/lib -lgtest -lgtest_main
else
GTEST_INC = $(shell pkg-config --cflags gtest 2>/dev/null)
GTEST_LIBS = $(shell pkg-config --libs gtest gtest_main 2>/dev/null || echo "-lgtest -lgtest_main")
endif

# --- OpenSSL (TLS transport, MFS-072) ---
# macOS: Homebrew's openssl@3 (the system LibreSSL lacks headers). Linux: libssl-dev via pkg-config
# or the default include path. Override with OPENSSL_PREFIX=/path.
OPENSSL_PREFIX ?= $(shell brew --prefix openssl@3 2>/dev/null)
ifneq ($(wildcard $(OPENSSL_PREFIX)/include/openssl/ssl.h),)
OPENSSL_INC = -isystem $(OPENSSL_PREFIX)/include
OPENSSL_LIBS = -L$(OPENSSL_PREFIX)/lib -lssl -lcrypto
else
OPENSSL_INC = $(shell pkg-config --cflags openssl 2>/dev/null)
OPENSSL_LIBS = $(shell pkg-config --libs openssl 2>/dev/null || echo "-lssl -lcrypto")
endif
ifneq ($(MAKECMDGOALS),clean)
ifneq ($(shell echo '\#include <openssl/ssl.h>' | $(CXX) $(OPENSSL_INC) -E -x c++ - >/dev/null 2>&1 && echo ok),ok)
$(error OpenSSL development headers not found. Install them: 'brew install openssl@3' (macOS) or 'apt-get install libssl-dev' (Debian/Ubuntu), or set OPENSSL_PREFIX)
endif
endif
CPPFLAGS += $(OPENSSL_INC)
LDLIBS += $(OPENSSL_LIBS)

# --- Sources and objects ---
COMMON_SRCS = $(wildcard src/common/*.cpp)
SERVER_SRCS = $(wildcard src/server/*.cpp)
CLIENT_SRCS = $(wildcard src/client/*.cpp)
TEST_SRCS   = $(wildcard tests/unit/*.cpp) $(wildcard tests/integration/*.cpp)

COMMON_OBJS = $(patsubst %.cpp,$(BUILD)/%.o,$(COMMON_SRCS))
SERVER_OBJS = $(patsubst %.cpp,$(BUILD)/%.o,$(SERVER_SRCS))
CLIENT_OBJS = $(patsubst %.cpp,$(BUILD)/%.o,$(CLIENT_SRCS))
TEST_OBJS   = $(patsubst %.cpp,$(BUILD)/%.o,$(TEST_SRCS))
# Server code under test: everything except the executable's main()
SERVER_LIB_OBJS = $(filter-out $(BUILD)/src/server/main.o,$(SERVER_OBJS))
CLIENT_LIB_OBJS = $(filter-out $(BUILD)/src/client/main.o,$(CLIENT_OBJS))
TEST_BIN    = $(BUILD)/test_runner

ALL_OBJS = $(COMMON_OBJS) $(SERVER_OBJS) $(CLIENT_OBJS) $(TEST_OBJS)
DEPS = $(ALL_OBJS:.o=.d)

# --- Sanitizer flags ---
ASAN_FLAGS  = -fsanitize=address -fno-omit-frame-pointer -g
UBSAN_FLAGS = -fsanitize=undefined -fno-omit-frame-pointer -g
TSAN_FLAGS  = -fsanitize=thread -fno-omit-frame-pointer -g

.PHONY: all test clean lint bench bench-build sanitize asan ubsan tsan crash-test remote-test fuzz fuzz-smoke

all: fsserver fsclient

fsserver: $(SERVER_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

fsclient: $(CLIENT_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(TEST_OBJS): CPPFLAGS += $(GTEST_INC) -Itests/unit -Itests/integration -Itests/fuzz -Itests/bench

BENCH_SRCS = $(wildcard tests/bench/*.cpp)
BENCH_OBJS = $(patsubst %.cpp,$(BUILD)/%.o,$(BENCH_SRCS))
$(BENCH_OBJS): CPPFLAGS += -Itests/unit -Itests/integration

# The benchmark workloads (minus their main) are linked in so the suite can smoke-test them.
BENCH_LIB_OBJS = $(filter-out $(BUILD)/tests/bench/bench_main.o,$(BENCH_OBJS))

$(TEST_BIN): $(TEST_OBJS) $(BENCH_LIB_OBJS) $(SERVER_LIB_OBJS) $(CLIENT_LIB_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(GTEST_LIBS) $(LDLIBS) -o $@

# `all` is a prerequisite because some integration tests launch ./fsserver.
test: all $(TEST_BIN)
	./$(TEST_BIN)

lint:
	@./scripts/lint_io.sh

# Real kill -9 / restart tests against the actual binaries (slower).
crash-test: all
	@./scripts/test_crash_recovery.sh

remote-test: all
	@./scripts/test_remote.sh

# --- Fuzzing (MFS-067) ---
# fuzz-smoke: deterministic mutation fuzzer under ASan+UBSan; works with any compiler.
# fuzz:       libFuzzer (coverage-guided) when the compiler ships the runtime (Linux
#             clang does; Apple clang does not), else falls back to fuzz-smoke.
FUZZ_ITERATIONS ?= 100000
FUZZ_RUNS ?= 500000
FUZZ_SECONDS ?= 0
FUZZ_BUILD = build-fuzz
FUZZ_SAN = -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -O1 -g

$(BUILD)/fuzz_standalone: $(BUILD)/tests/fuzz/fuzz_standalone.o $(SERVER_LIB_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD)/fuzz_protocol: $(BUILD)/tests/fuzz/fuzz_protocol.o $(SERVER_LIB_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -fsanitize=fuzzer,address $^ $(LDLIBS) -o $@

fuzz-smoke:
	$(MAKE) BUILD=$(FUZZ_BUILD) CXXFLAGS="$(CXXFLAGS) $(FUZZ_SAN)" LDFLAGS="$(LDFLAGS) $(FUZZ_SAN)" $(FUZZ_BUILD)/fuzz_standalone
	./$(FUZZ_BUILD)/fuzz_standalone $(FUZZ_ITERATIONS) 1

fuzz:
	@if echo 'extern "C" int LLVMFuzzerTestOneInput(const unsigned char*, unsigned long){return 0;}' | \
	    $(CXX) -fsanitize=fuzzer,address -x c++ - -o /dev/null 2>/dev/null; then \
		set -e; \
		$(MAKE) BUILD=$(FUZZ_BUILD) CXXFLAGS="$(CXXFLAGS) -fsanitize=address,fuzzer-no-link -fno-omit-frame-pointer -O1 -g" \
		    LDFLAGS="$(LDFLAGS) -fsanitize=address" $(FUZZ_BUILD)/fuzz_protocol $(FUZZ_BUILD)/fuzz_standalone; \
		mkdir -p $(FUZZ_BUILD)/corpus; \
		./$(FUZZ_BUILD)/fuzz_standalone --dump-corpus $(FUZZ_BUILD)/corpus; \
		./$(FUZZ_BUILD)/fuzz_protocol -max_len=4096 -runs=$(FUZZ_RUNS) -max_total_time=$(FUZZ_SECONDS) $(FUZZ_BUILD)/corpus; \
	else \
		echo "libFuzzer is not available with $(CXX); running the standalone mutation fuzzer instead"; \
		$(MAKE) fuzz-smoke; \
	fi

# --- Benchmarks (MFS-068) ---
$(BUILD)/bench: $(BENCH_OBJS) $(SERVER_LIB_OBJS) $(CLIENT_LIB_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

# Builds an optimised benchmark binary (never benchmark a debug build).
bench-build:
	$(MAKE) RELEASE=1 BUILD=build-release build-release/bench

# Runs the benchmark matrix (scripts/run_benchmarks.py) and records the results in
# benchmarks/results/. REPEATS=3 runs of each workload by default.
bench: bench-build
	python3 scripts/run_benchmarks.py --binary build-release/bench


clean:
	rm -rf build build-release build-fuzz fsserver fsclient

# Sanitizer builds: each is a clean rebuild with the flags applied to both
# compilation and linking. ASan and TSan conflict, so they are separate builds.
# detect_container_overflow=0: the prebuilt gtest is not ASan-instrumented, and mixing
# instrumented/uninstrumented std::vector code trips a libc++ false positive inside gtest.
asan: clean
	ASAN_OPTIONS=detect_container_overflow=0 $(MAKE) all test CXXFLAGS="$(CXXFLAGS) $(ASAN_FLAGS)" LDFLAGS="$(LDFLAGS) $(ASAN_FLAGS)"

ubsan: clean
	$(MAKE) all test CXXFLAGS="$(CXXFLAGS) $(UBSAN_FLAGS)" LDFLAGS="$(LDFLAGS) $(UBSAN_FLAGS)"

tsan: clean
	@if echo 'int main(){}' | $(CXX) -fsanitize=thread -x c++ - -o /dev/null 2>/dev/null; then \
		$(MAKE) all test CXXFLAGS="$(CXXFLAGS) $(TSAN_FLAGS)" LDFLAGS="$(LDFLAGS) $(TSAN_FLAGS)"; \
	else \
		echo "WARNING: ThreadSanitizer not available on this platform"; \
	fi

sanitize: asan ubsan tsan

ALL_OBJS += $(BENCH_OBJS)
-include $(DEPS)
