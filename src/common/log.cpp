#include "minifs/log.h"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>

namespace minifs {

const char* log_level_name(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info: return "INFO";
        case LogLevel::Warn: return "WARN";
        case LogLevel::Error: return "ERROR";
        case LogLevel::Off: return "OFF";
    }
    return "?";
}

bool parse_log_level(const std::string& text, LogLevel* out) {
    std::string t = text;
    std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return std::tolower(c); });
    if (t == "debug") *out = LogLevel::Debug;
    else if (t == "info") *out = LogLevel::Info;
    else if (t == "warn" || t == "warning") *out = LogLevel::Warn;
    else if (t == "error") *out = LogLevel::Error;
    else if (t == "off" || t == "none") *out = LogLevel::Off;
    else return false;
    return true;
}

Logger& Logger::instance() {
    static Logger logger;
    return logger;
}

void Logger::init_from_env() {
    if (const char* env = std::getenv("MINIFS_LOG_LEVEL")) {
        LogLevel l;
        if (parse_log_level(env, &l)) set_level(l);
    }
}

namespace {
bool needs_quoting(const std::string& v) {
    if (v.empty()) return true;
    for (unsigned char c : v) {
        if (c <= ' ' || c == '"' || c == '=' || c == '\\' || c == 0x7F) return true;
    }
    return false;
}

void append_value(std::string& out, const std::string& v) {
    if (!needs_quoting(v)) { out += v; return; }
    out += '"';
    for (unsigned char c : v) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c == 0x7F) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\x%02x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}
}  // namespace

std::string Logger::format(std::chrono::system_clock::time_point when, LogLevel level,
                           const std::string& message, const LogFields& fields) {
    const auto ms_total = std::chrono::duration_cast<std::chrono::milliseconds>(when.time_since_epoch()).count();
    std::time_t secs = static_cast<std::time_t>(ms_total / 1000);
    int ms = static_cast<int>(ms_total % 1000);
    if (ms < 0) { ms += 1000; --secs; }
    std::tm tm;
    gmtime_r(&secs, &tm);
    char head[128];   // generous: GCC cannot prove the date fields are small
    std::snprintf(head, sizeof(head), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ %-5s ", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ms, log_level_name(level));

    std::string line = head;
    // The message is a single line; flatten any newlines so one event is one line.
    for (char c : message) line += (c == '\n' || c == '\r') ? ' ' : c;
    for (const auto& f : fields) {
        line += ' ';
        line += f.first;
        line += '=';
        append_value(line, f.second);
    }
    line += '\n';
    return line;
}

void Logger::log(LogLevel level, const std::string& message, const LogFields& fields) {
    if (!enabled(level)) return;
    const std::string line = format(std::chrono::system_clock::now(), level, message, fields);
    const int fd = fd_.load();
    // A single write keeps the line intact among threads; loop for short writes.
    size_t done = 0;
    while (done < line.size()) {
        ssize_t n = ::write(fd, line.data() + done, line.size() - done);
        if (n > 0) done += static_cast<size_t>(n);
        else if (n < 0 && errno == EINTR) continue;
        else break;   // logging must never fail the caller
    }
}

}  // namespace minifs
