#include <gtest/gtest.h>

#include <numeric>

#include "minifs/chunked_buffer.h"

using minifs::ChunkedBuffer;
using Bytes = std::vector<uint8_t>;

namespace {
constexpr size_t C = ChunkedBuffer::CHUNK_SIZE;

Bytes pattern(size_t n, uint8_t seed = 0) {
    Bytes v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>((i * 31 + seed) & 0xFF);
    return v;
}
}  // namespace

TEST(ChunkedBuffer, ChunkedWriteRead) {
    ChunkedBuffer b;
    b.write(0, {1, 2, 3, 4});
    EXPECT_EQ(b.size(), 4u);
    EXPECT_EQ(b.chunk_count(), 1u);
    EXPECT_EQ(b.to_vector(), (Bytes{1, 2, 3, 4}));
}

TEST(ChunkedBuffer, ChunkedCrossChunkWrite) {
    ChunkedBuffer b;
    b.truncate(2 * C);
    Bytes data = pattern(100, 7);
    b.write(C - 50, data);  // spans the chunk boundary
    EXPECT_EQ(b.read(C - 50, 100), data);
    EXPECT_EQ(b.size(), 2 * C);
    EXPECT_EQ(b.read(C - 51, 1), Bytes{0});
    EXPECT_EQ(b.read(C + 50, 1), Bytes{0});
}

TEST(ChunkedBuffer, ChunkedAppend) {
    ChunkedBuffer b;
    Bytes first = pattern(C - 10), second = pattern(30, 5);
    b.append(first);
    EXPECT_EQ(b.chunk_count(), 1u);
    b.append(second);
    EXPECT_EQ(b.size(), C + 20);
    EXPECT_EQ(b.chunk_count(), 2u);
    Bytes all = first;
    all.insert(all.end(), second.begin(), second.end());
    EXPECT_EQ(b.to_vector(), all);
}

TEST(ChunkedBuffer, ChunkedTruncate) {
    ChunkedBuffer b;
    b.write(0, pattern(3 * C + 5));
    EXPECT_EQ(b.chunk_count(), 4u);
    b.truncate(C + 1);
    EXPECT_EQ(b.chunk_count(), 2u);
    EXPECT_EQ(b.size(), C + 1);
    EXPECT_EQ(b.to_vector(), pattern(C + 1));
    b.truncate(C);
    EXPECT_EQ(b.chunk_count(), 1u);
    b.truncate(0);
    EXPECT_EQ(b.chunk_count(), 0u);
    EXPECT_TRUE(b.empty());
}

TEST(ChunkedBuffer, TruncateGrowZeroFills) {
    ChunkedBuffer b;
    b.write(0, {9, 9});
    b.truncate(C + 3);
    EXPECT_EQ(b.size(), C + 3);
    Bytes v = b.to_vector();
    EXPECT_EQ(v[0], 9);
    EXPECT_EQ(std::accumulate(v.begin() + 2, v.end(), 0), 0);
}

TEST(ChunkedBuffer, ChunkedLargeFile) {
    ChunkedBuffer b;
    Bytes data = pattern(1024 * 1024 + 123);
    b.assign(data);
    EXPECT_EQ(b.size(), data.size());
    EXPECT_GE(b.chunk_count(), 16u);
    EXPECT_EQ(b.to_vector(), data);
}

TEST(ChunkedBuffer, OffsetReadPartial) {
    ChunkedBuffer b;
    Bytes data = pattern(2 * C);
    b.assign(data);
    Bytes expect(data.begin() + C - 10, data.begin() + C + 10);
    EXPECT_EQ(b.read(C - 10, 20), expect);
}

TEST(ChunkedBuffer, ReadClampsAndPastEnd) {
    ChunkedBuffer b;
    b.assign({1, 2, 3});
    EXPECT_EQ(b.read(1, 100), (Bytes{2, 3}));
    EXPECT_TRUE(b.read(3, 1).empty());
    EXPECT_TRUE(b.read(100, 1).empty());
    EXPECT_TRUE(b.read(0, 0).empty());
}

TEST(ChunkedBuffer, OffsetWriteMiddle) {
    ChunkedBuffer b;
    b.assign({1, 2, 3, 4, 5});
    b.write(1, {9, 9});
    EXPECT_EQ(b.to_vector(), (Bytes{1, 9, 9, 4, 5}));
}

TEST(ChunkedBuffer, OffsetWriteExtend) {
    ChunkedBuffer b;
    b.assign({1, 2});
    b.write(5, {7});
    EXPECT_EQ(b.to_vector(), (Bytes{1, 2, 0, 0, 0, 7}));
}

TEST(ChunkedBuffer, WriteEmptyIsNoop) {
    ChunkedBuffer b;
    b.write(1000, {});
    EXPECT_TRUE(b.empty());
}

TEST(ChunkedBuffer, BinarySafe) {
    ChunkedBuffer b;
    Bytes data{0, 255, 0, 0, 128, 10, 13, 0};
    b.assign(data);
    EXPECT_EQ(b.to_vector(), data);
}

TEST(ChunkedBuffer, ExactChunkMultiple) {
    ChunkedBuffer b;
    b.assign(pattern(2 * C));
    EXPECT_EQ(b.chunk_count(), 2u);
    b.append({1});
    EXPECT_EQ(b.chunk_count(), 3u);
}
