#pragma once
// Shared helpers for storage tests.
#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "minifs/io_env.h"
#include "minifs/log.h"

namespace minifs_test {

// Keep test output readable: the server logs warnings/errors for the failures these
// tests inject on purpose. (Inline variable: initialised once per program.)
inline const bool kQuietLogging = (minifs::Logger::instance().set_level(minifs::LogLevel::Off), true);

// A private temporary directory removed on destruction.
class TempDir {
public:
    TempDir() {
        char tmpl[] = "/tmp/mfsdXXXXXX";
        const char* d = ::mkdtemp(tmpl);
        path_ = d ? d : "";
    }
    ~TempDir() {
        std::error_code ec;
        if (!path_.empty()) std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const std::string& path() const { return path_; }
    std::string file(const std::string& name) const { return path_ + "/" + name; }

private:
    std::string path_;
};


// Routes the global logger into a pipe for the lifetime of the object.
class LogCapture {
public:
    explicit LogCapture(minifs::LogLevel level) {
        int fds[2];
        EXPECT_EQ(::pipe(fds), 0);
        rd_ = fds[0];
        wr_ = fds[1];
        ::fcntl(rd_, F_SETFL, ::fcntl(rd_, F_GETFL) | O_NONBLOCK);
        old_level_ = minifs::Logger::instance().level();
        minifs::Logger::instance().set_fd(wr_);
        minifs::Logger::instance().set_level(level);
    }
    ~LogCapture() {
        minifs::Logger::instance().set_fd(2);
        minifs::Logger::instance().set_level(old_level_);
        ::close(rd_);
        ::close(wr_);
    }
    std::string text() {
        std::string out;
        char buf[4096];
        ssize_t n;
        while ((n = ::read(rd_, buf, sizeof(buf))) > 0) out.append(buf, static_cast<size_t>(n));
        return out;
    }
private:
    int rd_, wr_;
    minifs::LogLevel old_level_;
};

inline std::vector<uint8_t> bytes_of(const std::string& s) { return {s.begin(), s.end()}; }

// Reads a whole file with plain POSIX calls (independent of IoEnv).
inline std::vector<uint8_t> slurp(const std::string& path) {
    std::vector<uint8_t> out;
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return out;
    uint8_t buf[4096];
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) out.insert(out.end(), buf, buf + n);
    ::close(fd);
    return out;
}

inline void spit(const std::string& path, const std::vector<uint8_t>& data) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    size_t done = 0;
    while (done < data.size()) {
        ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }
    ::close(fd);
}

}  // namespace minifs_test
