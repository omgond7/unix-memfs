# MiniFS Makefile (GNU Make; compatible with make 3.81 shipped on macOS)
#
# Targets:
#   all       build fsserver and fsclient
#   test      build and run unit + integration tests (tests/unit, tests/integration)
#   lint      run low-level I/O lint (scripts/lint_io.sh)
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

# --- Sources and objects ---
COMMON_SRCS = $(wildcard src/common/*.cpp)
SERVER_SRCS = $(wildcard src/server/*.cpp)
CLIENT_SRCS = $(wildcard src/client/*.cpp)
TEST_SRCS   = $(wildcard tests/unit/*.cpp) $(wildcard tests/integration/*.cpp)

COMMON_OBJS = $(patsubst %.cpp,build/%.o,$(COMMON_SRCS))
SERVER_OBJS = $(patsubst %.cpp,build/%.o,$(SERVER_SRCS))
CLIENT_OBJS = $(patsubst %.cpp,build/%.o,$(CLIENT_SRCS))
TEST_OBJS   = $(patsubst %.cpp,build/%.o,$(TEST_SRCS))
# Server code under test: everything except the executable's main()
SERVER_LIB_OBJS = $(filter-out build/src/server/main.o,$(SERVER_OBJS))
CLIENT_LIB_OBJS = $(filter-out build/src/client/main.o,$(CLIENT_OBJS))
TEST_BIN    = build/test_runner

ALL_OBJS = $(COMMON_OBJS) $(SERVER_OBJS) $(CLIENT_OBJS) $(TEST_OBJS)
DEPS = $(ALL_OBJS:.o=.d)

# --- Sanitizer flags ---
ASAN_FLAGS  = -fsanitize=address -fno-omit-frame-pointer -g
UBSAN_FLAGS = -fsanitize=undefined -fno-omit-frame-pointer -g
TSAN_FLAGS  = -fsanitize=thread -fno-omit-frame-pointer -g

.PHONY: all test clean lint bench sanitize asan ubsan tsan crash-test

all: fsserver fsclient

fsserver: $(SERVER_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

fsclient: $(CLIENT_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

build/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(TEST_OBJS): CPPFLAGS += $(GTEST_INC) -Itests/unit -Itests/integration

$(TEST_BIN): $(TEST_OBJS) $(SERVER_LIB_OBJS) $(CLIENT_LIB_OBJS) $(COMMON_OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(GTEST_LIBS) $(LDLIBS) -o $@

# `all` is a prerequisite because some integration tests launch ./fsserver.
test: all $(TEST_BIN)
	./$(TEST_BIN)

lint:
	@./scripts/lint_io.sh

# Real kill -9 / restart tests against the actual binaries (slower).
crash-test: all
	@./scripts/test_crash_recovery.sh

bench:
	@echo "bench: not yet configured (Gate 6)"

clean:
	rm -rf build fsserver fsclient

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

-include $(DEPS)
