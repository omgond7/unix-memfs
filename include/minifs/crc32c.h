#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace minifs {

// CRC-32C (Castagnoli, polynomial 0x1EDC6F41, reflected). crc32c("123456789")
// == 0xE3069283.
uint32_t crc32c(const uint8_t* data, size_t len);
inline uint32_t crc32c(const std::vector<uint8_t>& v) { return crc32c(v.data(), v.size()); }
// Continues a checksum: crc32c_extend(crc32c(a), b) == crc32c(a || b).
uint32_t crc32c_extend(uint32_t crc, const uint8_t* data, size_t len);

}  // namespace minifs
