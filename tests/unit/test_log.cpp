#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

#include "minifs/log.h"
#include "test_support.h"

using namespace minifs;
using clk = std::chrono::system_clock;

using minifs_test::LogCapture;

namespace {
clk::time_point at(int64_t ms) { return clk::time_point(std::chrono::milliseconds(ms)); }
}  // namespace

TEST(Logging, FormatLayout) {
    // 2023-11-14T22:13:20.123Z
    auto line = Logger::format(at(1700000000123), LogLevel::Info, "checkpoint complete",
                               {{"seq", "42"}, {"ms", "4"}});
    EXPECT_EQ(line, "2023-11-14T22:13:20.123Z INFO  checkpoint complete seq=42 ms=4\n");
    EXPECT_EQ(Logger::format(at(0), LogLevel::Error, "boom", {}), "1970-01-01T00:00:00.000Z ERROR boom\n");
    EXPECT_EQ(Logger::format(at(5), LogLevel::Debug, "x", {}).substr(0, 31), "1970-01-01T00:00:00.005Z DEBUG ");
    EXPECT_EQ(Logger::format(at(1), LogLevel::Warn, "w", {}), "1970-01-01T00:00:00.001Z WARN  w\n");
}

TEST(Logging, ValuesAreQuotedAndEscapedWhenNeeded) {
    auto line = Logger::format(at(0), LogLevel::Info, "m",
                               {{"plain", "abc/def-1.2"}, {"spaced", "two words"}, {"empty", ""},
                                {"quote", "say \"hi\""}, {"eq", "a=b"}, {"nl", "l1\nl2"}, {"bs", "c:\\x"},
                                {"ctl", std::string("a\x01" "b", 3)}});
    EXPECT_NE(line.find(" plain=abc/def-1.2"), std::string::npos);
    EXPECT_NE(line.find(" spaced=\"two words\""), std::string::npos);
    EXPECT_NE(line.find(" empty=\"\""), std::string::npos);
    EXPECT_NE(line.find(" quote=\"say \\\"hi\\\"\""), std::string::npos);
    EXPECT_NE(line.find(" eq=\"a=b\""), std::string::npos);
    EXPECT_NE(line.find(" nl=\"l1\\nl2\""), std::string::npos);
    EXPECT_NE(line.find(" bs=\"c:\\\\x\""), std::string::npos);
    EXPECT_NE(line.find(" ctl=\"a\\x01b\""), std::string::npos);
    // Still exactly one line.
    EXPECT_EQ(std::count(line.begin(), line.end(), '\n'), 1);
}

TEST(Logging, MessageNewlinesCannotForgeLogLines) {
    auto line = Logger::format(at(0), LogLevel::Info, "evil\n2099-01-01T00:00:00.000Z ERROR fake", {});
    EXPECT_EQ(std::count(line.begin(), line.end(), '\n'), 1);
}

TEST(Logging, LevelFiltering) {
    LogCapture cap(LogLevel::Warn);
    log_debug("d");
    log_info("i");
    log_warn("w");
    log_error("e");
    std::string out = cap.text();
    EXPECT_EQ(out.find("DEBUG"), std::string::npos);
    EXPECT_EQ(out.find("INFO"), std::string::npos);
    EXPECT_NE(out.find("WARN  w"), std::string::npos);
    EXPECT_NE(out.find("ERROR e"), std::string::npos);
}

TEST(Logging, AllLevelsAndOff) {
    {
        LogCapture cap(LogLevel::Debug);
        log_debug("d"); log_info("i"); log_warn("w"); log_error("e");
        std::string t = cap.text();
        EXPECT_EQ(std::count(t.begin(), t.end(), '\n'), 4);
        EXPECT_NE(t.find("DEBUG d"), std::string::npos);
        EXPECT_NE(t.find("INFO  i"), std::string::npos);
    }
    {
        LogCapture cap(LogLevel::Off);
        log_error("silenced");
        EXPECT_EQ(cap.text(), "");
    }
}

TEST(Logging, ParseLevels) {
    LogLevel l;
    EXPECT_TRUE(parse_log_level("DEBUG", &l)); EXPECT_EQ(l, LogLevel::Debug);
    EXPECT_TRUE(parse_log_level("info", &l)); EXPECT_EQ(l, LogLevel::Info);
    EXPECT_TRUE(parse_log_level("Warn", &l)); EXPECT_EQ(l, LogLevel::Warn);
    EXPECT_TRUE(parse_log_level("warning", &l)); EXPECT_EQ(l, LogLevel::Warn);
    EXPECT_TRUE(parse_log_level("error", &l)); EXPECT_EQ(l, LogLevel::Error);
    EXPECT_TRUE(parse_log_level("off", &l)); EXPECT_EQ(l, LogLevel::Off);
    EXPECT_FALSE(parse_log_level("loud", &l));
    EXPECT_FALSE(parse_log_level("", &l));
    EXPECT_STREQ(log_level_name(LogLevel::Warn), "WARN");
}

TEST(Logging, EnvironmentSetsLevel) {
    LogCapture cap(LogLevel::Warn);
    ::setenv("MINIFS_LOG_LEVEL", "debug", 1);
    Logger::instance().init_from_env();
    EXPECT_EQ(Logger::instance().level(), LogLevel::Debug);
    ::setenv("MINIFS_LOG_LEVEL", "nonsense", 1);
    Logger::instance().init_from_env();
    EXPECT_EQ(Logger::instance().level(), LogLevel::Debug);    // invalid value ignored
    ::unsetenv("MINIFS_LOG_LEVEL");
}

TEST(Logging, RealTimestampIsCurrent) {
    LogCapture cap(LogLevel::Info);
    const auto before = clk::now();
    log_info("now");
    const auto after = clk::now();
    std::string out = cap.text();
    std::smatch m;
    ASSERT_TRUE(std::regex_search(out, m, std::regex(R"(^(\d{4})-(\d\d)-(\d\d)T(\d\d):(\d\d):(\d\d)\.(\d{3})Z INFO  now\n$)")));
    std::tm tm{};
    tm.tm_year = std::stoi(m[1]) - 1900; tm.tm_mon = std::stoi(m[2]) - 1; tm.tm_mday = std::stoi(m[3]);
    tm.tm_hour = std::stoi(m[4]); tm.tm_min = std::stoi(m[5]); tm.tm_sec = std::stoi(m[6]);
    const auto logged = clk::from_time_t(timegm(&tm)) + std::chrono::milliseconds(std::stoi(m[7]));
    EXPECT_GE(logged, std::chrono::time_point_cast<std::chrono::milliseconds>(before));
    EXPECT_LE(logged, after);
}

TEST(Logging, ConcurrentLinesNeverInterleave) {
    LogCapture cap(LogLevel::Info);
    // A pipe holds 64 KiB; drain concurrently so writers never block.
    std::string collected;
    std::atomic<bool> done{false};
    std::thread reader([&] {
        while (!done.load()) { collected += cap.text(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        collected += cap.text();
    });
    constexpr int T = 8, N = 400;
    std::vector<std::thread> ts;
    for (int t = 0; t < T; ++t) {
        ts.emplace_back([t] {
            for (int i = 0; i < N; ++i) {
                log_info("thread message", {{"t", std::to_string(t)}, {"i", std::to_string(i)},
                                            {"pad", std::string(60, static_cast<char>('a' + t))}});
            }
        });
    }
    for (auto& th : ts) th.join();
    done = true;
    reader.join();

    std::set<std::string> seen;
    std::istringstream in(collected);
    std::string line;
    std::regex shape(R"(^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z INFO  thread message t=(\d) i=(\d+) pad=([a-h]{60})$)");
    int lines = 0;
    while (std::getline(in, line)) {
        std::smatch m;
        ASSERT_TRUE(std::regex_match(line, m, shape)) << "damaged line: " << line;
        EXPECT_EQ(m[3].str(), std::string(60, static_cast<char>('a' + std::stoi(m[1]))));   // pad matches its thread
        seen.insert(m[1].str() + ":" + m[2].str());
        ++lines;
    }
    EXPECT_EQ(lines, T * N);
    EXPECT_EQ(seen.size(), static_cast<size_t>(T * N));
}

TEST(Logging, WritingToAClosedDescriptorDoesNotThrowOrCrash) {
    Logger::instance().set_level(LogLevel::Info);
    Logger::instance().set_fd(999);
    log_error("goes nowhere");
    Logger::instance().set_fd(2);
    Logger::instance().set_level(LogLevel::Off);
    SUCCEED();
}
