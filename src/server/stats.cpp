#include "minifs/stats.h"

#include <sys/resource.h>

#include <algorithm>

namespace minifs {

int64_t ServerStats::steady_millis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

ServerStats::ServerStats(Clock clock) : clock_(std::move(clock)), start_ms_(clock_()) {}

void ServerStats::record_request(bool is_mutation, bool is_error) {
    total_.fetch_add(1);
    (is_mutation ? mutations_ : reads_).fetch_add(1);
    if (is_error) errors_.fetch_add(1);

    const int64_t second = clock_() / 1000;
    std::lock_guard<std::mutex> lock(mutex_);
    Bucket& b = buckets_[second % kWindowSeconds];
    if (b.second != second) {   // this slot last counted an older second: start fresh
        b.second = second;
        b.count = 0;
    }
    ++b.count;
}

void ServerStats::connection_opened() {
    accepted_.fetch_add(1);
    active_.fetch_add(1);
}

void ServerStats::connection_closed() {
    uint64_t cur = active_.load();
    while (cur > 0 && !active_.compare_exchange_weak(cur, cur - 1)) {}
}

double ServerStats::recent_rate() const {
    const int64_t now_ms = clock_();
    const int64_t now_sec = now_ms / 1000;
    uint64_t sum = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const Bucket& b : buckets_) {
            if (b.second >= 0 && b.second > now_sec - kWindowSeconds && b.second <= now_sec) sum += b.count;
        }
    }
    const double elapsed = std::max(1.0, std::min<double>(kWindowSeconds, (now_ms - start_ms_) / 1000.0));
    return static_cast<double>(sum) / elapsed;
}

double ServerStats::average_rate() const {
    const double elapsed = std::max(1.0, (clock_() - start_ms_) / 1000.0);
    return static_cast<double>(total_.load()) / elapsed;
}

uint64_t peak_rss_bytes() {
    struct rusage ru;
    if (::getrusage(RUSAGE_SELF, &ru) != 0) return 0;
#if defined(__APPLE__)
    return static_cast<uint64_t>(ru.ru_maxrss);          // bytes on macOS
#else
    return static_cast<uint64_t>(ru.ru_maxrss) * 1024;   // kilobytes on Linux
#endif
}

}  // namespace minifs
