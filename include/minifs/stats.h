#pragma once
// Server runtime statistics (MFS-070). All methods are thread-safe.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace minifs {

using StatList = std::vector<std::pair<std::string, std::string>>;

// Counters plus a sliding-window request rate. The clock is injectable (milliseconds,
// monotonic) so the rate logic can be tested deterministically.
class ServerStats {
public:
    using Clock = std::function<int64_t()>;
    static constexpr int kWindowSeconds = 10;

    explicit ServerStats(Clock clock = steady_millis);

    void record_request(bool is_mutation, bool is_error);
    void connection_opened();
    void connection_closed();
    void connection_rejected() { rejected_.fetch_add(1); }
    void handshake_failed() { handshake_failures_.fetch_add(1); }
    void idle_timed_out() { idle_timeouts_.fetch_add(1); }

    uint64_t total_requests() const { return total_.load(); }
    uint64_t read_requests() const { return reads_.load(); }
    uint64_t mutation_requests() const { return mutations_.load(); }
    uint64_t error_responses() const { return errors_.load(); }
    uint64_t connections_accepted() const { return accepted_.load(); }
    uint64_t active_connections() const { return active_.load(); }
    uint64_t connections_rejected() const { return rejected_.load(); }
    uint64_t handshake_failures() const { return handshake_failures_.load(); }
    uint64_t idle_timeouts() const { return idle_timeouts_.load(); }
    int64_t uptime_ms() const { return clock_() - start_ms_; }

    // Requests per second averaged over the last kWindowSeconds (or the whole uptime
    // if shorter), and over the whole uptime.
    double recent_rate() const;
    double average_rate() const;

    static int64_t steady_millis();

private:
    struct Bucket {
        int64_t second = -1;   // which second this bucket currently counts
        uint64_t count = 0;
    };

    Clock clock_;
    int64_t start_ms_;
    std::atomic<uint64_t> total_{0}, reads_{0}, mutations_{0}, errors_{0}, accepted_{0}, active_{0};
    std::atomic<uint64_t> rejected_{0}, handshake_failures_{0}, idle_timeouts_{0};
    mutable std::mutex mutex_;
    Bucket buckets_[kWindowSeconds];
};

// Peak resident set size of this process in bytes (0 if unavailable).
uint64_t peak_rss_bytes();

}  // namespace minifs
