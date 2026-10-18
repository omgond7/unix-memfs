#pragma once
// Structured logging (MFS-070). One line per event on stderr:
//
//   2026-10-18T12:34:56.789Z INFO  checkpoint complete seq=1042 bytes=88213 ms=4
//
// i.e. UTC timestamp with milliseconds, level, message, then key=value fields
// (values containing spaces, quotes, '=' or control characters are quoted and
// escaped). Each line is written with a single write(2), so lines from different
// threads never interleave.
#include <atomic>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace minifs {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3, Off = 4 };

const char* log_level_name(LogLevel level);   // "DEBUG", "INFO", ...
// Accepts debug|info|warn|warning|error|off, case-insensitive.
bool parse_log_level(const std::string& text, LogLevel* out);

using LogFields = std::vector<std::pair<std::string, std::string>>;

class Logger {
public:
    // The process-wide logger. Defaults: level Warn, output stderr.
    static Logger& instance();

    void set_level(LogLevel level) { level_.store(static_cast<int>(level)); }
    LogLevel level() const { return static_cast<LogLevel>(level_.load()); }
    bool enabled(LogLevel level) const { return static_cast<int>(level) >= level_.load(); }
    // Output file descriptor (not owned). Tests point this at a pipe.
    void set_fd(int fd) { fd_.store(fd); }
    // Applies MINIFS_LOG_LEVEL if it is set and valid.
    void init_from_env();

    void log(LogLevel level, const std::string& message, const LogFields& fields = {});

    // The exact text log() would write (including the trailing newline).
    static std::string format(std::chrono::system_clock::time_point when, LogLevel level,
                              const std::string& message, const LogFields& fields);

private:
    std::atomic<int> level_{static_cast<int>(LogLevel::Warn)};
    std::atomic<int> fd_{2};
};

inline void log_debug(const std::string& m, const LogFields& f = {}) { Logger::instance().log(LogLevel::Debug, m, f); }
inline void log_info(const std::string& m, const LogFields& f = {}) { Logger::instance().log(LogLevel::Info, m, f); }
inline void log_warn(const std::string& m, const LogFields& f = {}) { Logger::instance().log(LogLevel::Warn, m, f); }
inline void log_error(const std::string& m, const LogFields& f = {}) { Logger::instance().log(LogLevel::Error, m, f); }

}  // namespace minifs
