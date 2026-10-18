#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace minifs {

// Binary-safe byte storage split into fixed-size chunks (DR-014). Invariant:
// every chunk except the last holds exactly CHUNK_SIZE bytes, and the last
// chunk is never empty. Regions created by growing are zero-filled.
class ChunkedBuffer {
public:
    static constexpr size_t CHUNK_SIZE = 64 * 1024;

    ChunkedBuffer() = default;

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    size_t chunk_count() const { return chunks_.size(); }

    // Returns up to `length` bytes starting at `offset` (clamped to the end).
    std::vector<uint8_t> read(size_t offset, size_t length) const;
    std::vector<uint8_t> to_vector() const { return read(0, size_); }

    // Overwrites bytes at `offset`, extending (zero-filling any gap) if needed.
    void write(size_t offset, const std::vector<uint8_t>& data);
    void append(const std::vector<uint8_t>& data) { write(size_, data); }
    // Replaces the whole contents.
    void assign(const std::vector<uint8_t>& data);
    // Shrinks (freeing chunks) or grows (zero-filling) to exactly new_size.
    void truncate(size_t new_size);
    void clear() { truncate(0); }

private:
    std::vector<std::vector<uint8_t>> chunks_;
    size_t size_ = 0;
};

}  // namespace minifs
