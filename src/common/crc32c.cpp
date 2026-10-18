#include "minifs/crc32c.h"

#include <array>

namespace minifs {

namespace {
std::array<uint32_t, 256> make_table() {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : (c >> 1);
        t[i] = c;
    }
    return t;
}

const std::array<uint32_t, 256>& table() {
    static const std::array<uint32_t, 256> t = make_table();
    return t;
}
}  // namespace

uint32_t crc32c_extend(uint32_t crc, const uint8_t* data, size_t len) {
    const auto& t = table();
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i) c = t[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

uint32_t crc32c(const uint8_t* data, size_t len) {
    return crc32c_extend(0, data, len);
}

}  // namespace minifs
