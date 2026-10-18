#include "minifs/chunked_buffer.h"

#include <algorithm>

namespace minifs {

std::vector<uint8_t> ChunkedBuffer::read(size_t offset, size_t length) const {
    std::vector<uint8_t> out;
    if (offset >= size_) return out;
    length = std::min(length, size_ - offset);
    out.reserve(length);

    while (length > 0) {
        const size_t ci = offset / CHUNK_SIZE;
        const size_t co = offset % CHUNK_SIZE;
        const size_t n = std::min(length, chunks_[ci].size() - co);
        out.insert(out.end(), chunks_[ci].begin() + co, chunks_[ci].begin() + co + n);
        offset += n;
        length -= n;
    }
    return out;
}

void ChunkedBuffer::truncate(size_t new_size) {
    if (new_size < size_) {
        const size_t keep_chunks = (new_size + CHUNK_SIZE - 1) / CHUNK_SIZE;
        chunks_.resize(keep_chunks);
        if (keep_chunks > 0) {
            const size_t last_len = new_size - (keep_chunks - 1) * CHUNK_SIZE;
            chunks_.back().resize(last_len);
            chunks_.back().shrink_to_fit();
        }
    } else if (new_size > size_) {
        size_t remaining = new_size - size_;
        if (!chunks_.empty() && chunks_.back().size() < CHUNK_SIZE) {
            const size_t n = std::min(remaining, CHUNK_SIZE - chunks_.back().size());
            chunks_.back().resize(chunks_.back().size() + n, 0);
            remaining -= n;
        }
        while (remaining > 0) {
            const size_t n = std::min(remaining, CHUNK_SIZE);
            chunks_.emplace_back(n, 0);
            remaining -= n;
        }
    }
    size_ = new_size;
}

void ChunkedBuffer::write(size_t offset, const std::vector<uint8_t>& data) {
    if (data.empty()) return;
    const size_t end = offset + data.size();
    if (end > size_) truncate(end);  // zero-fills any gap before `offset`

    size_t written = 0;
    while (written < data.size()) {
        const size_t pos = offset + written;
        const size_t ci = pos / CHUNK_SIZE;
        const size_t co = pos % CHUNK_SIZE;
        const size_t n = std::min(data.size() - written, chunks_[ci].size() - co);
        std::copy(data.begin() + written, data.begin() + written + n, chunks_[ci].begin() + co);
        written += n;
    }
}

void ChunkedBuffer::assign(const std::vector<uint8_t>& data) {
    clear();
    write(0, data);
}

}  // namespace minifs
