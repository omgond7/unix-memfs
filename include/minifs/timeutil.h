#pragma once
// Safe conversion of persisted microsecond timestamps to std::chrono time points.
// system_clock counts nanoseconds on Linux, so an arbitrary int64 of microseconds
// from a log or snapshot can overflow during conversion (undefined behaviour);
// values outside the representable range are rejected as corrupt instead.
#include <chrono>
#include <cstdint>

#include "minifs/inode.h"

namespace minifs {

// Largest |microseconds| accepted: what fits in Timestamp *and* in the int64
// nanoseconds of the wire format (about +-292,000 years), on every platform.
inline int64_t max_timestamp_us() {
    const int64_t fits_clock =
        std::chrono::duration_cast<std::chrono::microseconds>(Timestamp::duration::max()).count();
    const int64_t fits_ns = INT64_MAX / 1000;
    return fits_clock < fits_ns ? fits_clock : fits_ns;
}

// False (and *out untouched) if `us` cannot be represented.
inline bool timestamp_from_us(int64_t us, Timestamp* out) {
    const int64_t limit = max_timestamp_us();
    if (us > limit || us < -limit) return false;
    *out = Timestamp(std::chrono::duration_cast<Timestamp::duration>(std::chrono::microseconds(us)));
    return true;
}

inline int64_t timestamp_to_us(Timestamp t) {
    return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
}

}  // namespace minifs
