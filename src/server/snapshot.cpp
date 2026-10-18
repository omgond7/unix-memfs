#include "minifs/snapshot.h"

#include <fcntl.h>

#include <algorithm>
#include <cstdio>

#include "minifs/crc32c.h"
#include "minifs/protocol.h"

namespace minifs {

namespace {
using Err = ErrorCode;
constexpr uint8_t kMagic[4] = {'M', 'F', 'S', 0x01};
constexpr size_t kHeaderSize = 4 + 4 + 8 + 8 + 8;
constexpr size_t kMinEntrySize = 8 + 1 + 2 + 8 + 8 + 8 + 8 + 4;

int64_t to_us(Timestamp t) {
    return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
}
Timestamp from_us(int64_t us) {
    return Timestamp(std::chrono::duration_cast<Timestamp::duration>(std::chrono::microseconds(us)));
}
}  // namespace

Result<std::vector<uint8_t>> serialise_filesystem(const Filesystem& fs, uint64_t seq) {
    using R = Result<std::vector<uint8_t>>;
    const InodeTable& table = fs.inode_table();

    std::vector<InodeNumber> order;
    order.reserve(table.count());
    for (const auto& kv : table.all()) order.push_back(kv.first);
    std::sort(order.begin(), order.end());

    ByteWriter w;
    for (uint8_t b : kMagic) w.put_u8(b);
    w.put_u32(SNAPSHOT_FORMAT_VERSION);
    w.put_u64(seq);
    w.put_u64(order.size());
    w.put_u64(table.next_ino());

    for (InodeNumber ino : order) {
        const Inode& n = *table.get(ino);
        w.put_u64(ino);
        w.put_u8(static_cast<uint8_t>(n.metadata.type));
        w.put_string(n.metadata.name);
        w.put_u64(n.metadata.parent_ino);
        w.put_u64(n.metadata.size);
        w.put_i64(to_us(n.metadata.created_at));
        w.put_i64(to_us(n.metadata.modified_at));
        if (n.metadata.type == InodeType::Directory) {
            std::vector<std::pair<std::string, InodeNumber>> kids(n.children.begin(), n.children.end());
            std::sort(kids.begin(), kids.end());
            w.put_u32(static_cast<uint32_t>(kids.size()));
            for (const auto& k : kids) {
                w.put_string(k.first);
                w.put_u64(k.second);
            }
        } else {
            w.put_bytes(n.content.to_vector());
        }
    }
    if (!w.ok()) return R::err(Err::ERR_RESOURCE_LIMIT);

    std::vector<uint8_t> out = w.finish();
    const uint32_t crc = crc32c(out);
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((crc >> (8 * i)) & 0xFF));
    return R::ok(std::move(out));
}

Result<uint64_t> verify_snapshot(const uint8_t* data, size_t len) {
    using R = Result<uint64_t>;
    if (len < kHeaderSize + 4) return R::err(Err::ERR_DATA_CORRUPT);
    if (!std::equal(kMagic, kMagic + 4, data)) return R::err(Err::ERR_DATA_CORRUPT);
    ByteReader hdr(data + 4, kHeaderSize - 4);
    const uint32_t version = hdr.read_u32().value();
    const uint64_t seq = hdr.read_u64().value();

    const uint32_t stored = static_cast<uint32_t>(data[len - 4]) | (static_cast<uint32_t>(data[len - 3]) << 8) |
                            (static_cast<uint32_t>(data[len - 2]) << 16) | (static_cast<uint32_t>(data[len - 1]) << 24);
    if (crc32c(data, len - 4) != stored) return R::err(Err::ERR_DATA_CORRUPT);
    if (version != SNAPSHOT_FORMAT_VERSION) return R::err(Err::ERR_VERSION_MISMATCH);
    return R::ok(seq);
}

Result<SnapshotContents> deserialise_filesystem(const uint8_t* data, size_t len,
                                                const ResourceLimits& limits) {
    using R = Result<SnapshotContents>;
    auto verified = verify_snapshot(data, len);
    if (verified.is_err()) return R::err(verified.error());

    ByteReader r(data + 4 + 4 + 8, len - 4 - 4 - 8 - 4);   // after magic/version/seq, before CRC
    auto count = r.read_u64();
    auto next_ino = r.read_u64();
    if (count.is_err() || next_ino.is_err()) return R::err(Err::ERR_DATA_CORRUPT);
    if (count.value() > r.remaining() / kMinEntrySize) return R::err(Err::ERR_DATA_CORRUPT);

    InodeTable table;
    for (uint64_t i = 0; i < count.value(); ++i) {
        Inode n;
        auto ino = r.read_u64();
        auto type = r.read_u8();
        auto name = r.read_string();
        auto parent = r.read_u64();
        auto size = r.read_u64();
        auto created = r.read_i64();
        auto modified = r.read_i64();
        if (ino.is_err() || type.is_err() || name.is_err() || parent.is_err() || size.is_err() ||
            created.is_err() || modified.is_err()) {
            return R::err(Err::ERR_DATA_CORRUPT);
        }
        n.metadata.ino = ino.value();
        n.metadata.name = name.take_value();
        n.metadata.parent_ino = parent.value();
        n.metadata.size = size.value();
        n.metadata.created_at = from_us(created.value());
        n.metadata.modified_at = from_us(modified.value());

        if (type.value() == static_cast<uint8_t>(InodeType::Directory)) {
            n.metadata.type = InodeType::Directory;
            auto kids = r.read_u32();
            if (kids.is_err() || kids.value() > r.remaining() / 10) return R::err(Err::ERR_DATA_CORRUPT);
            for (uint32_t k = 0; k < kids.value(); ++k) {
                auto kname = r.read_string();
                auto kino = r.read_u64();
                if (kname.is_err() || kino.is_err()) return R::err(Err::ERR_DATA_CORRUPT);
                if (!n.children.emplace(kname.take_value(), kino.value()).second) {
                    return R::err(Err::ERR_DATA_CORRUPT);  // duplicate name
                }
            }
        } else if (type.value() == static_cast<uint8_t>(InodeType::File)) {
            n.metadata.type = InodeType::File;
            auto content = r.read_bytes();
            if (content.is_err()) return R::err(Err::ERR_DATA_CORRUPT);
            n.content.assign(content.value());
        } else {
            return R::err(Err::ERR_DATA_CORRUPT);
        }
        if (table.exists(n.metadata.ino)) return R::err(Err::ERR_DATA_CORRUPT);  // duplicate inode
        table.insert(std::move(n));
    }
    if (r.has_remaining()) return R::err(Err::ERR_DATA_CORRUPT);  // trailing bytes
    table.set_next_ino(next_ino.value());

    SnapshotContents out;
    out.seq = verified.value();
    out.fs = Filesystem(limits);
    auto restored = out.fs.restore(std::move(table));
    if (restored.is_err()) return R::err(restored.error());
    return R::ok(std::move(out));
}

std::string snapshot_file_name(uint64_t seq) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "snapshot_%020llu.dat", static_cast<unsigned long long>(seq));
    return buf;
}

bool parse_snapshot_file_name(const std::string& name, uint64_t* seq) {
    // snapshot_ + 20 digits + .dat
    if (name.size() != 9 + 20 + 4 || name.compare(0, 9, "snapshot_") != 0 ||
        name.compare(29, 4, ".dat") != 0) {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 9; i < 29; ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(name[i] - '0');
        if (v > (UINT64_MAX - digit) / 10) return false;
        v = v * 10 + digit;
    }
    if (seq) *seq = v;
    return true;
}

Result<void> write_snapshot_atomic(IoEnv& io, const std::string& dir, uint64_t seq,
                                   const std::vector<uint8_t>& bytes) {
    const std::string tmp = dir + "/" + SNAPSHOT_TMP_NAME;
    const std::string final_path = dir + "/" + snapshot_file_name(seq);

    auto fd = io.open_file(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd.is_err()) return Result<void>::err(fd.error());

    ErrorCode failure = Err::OK;
    auto w = io.write_all(fd.value(), bytes.data(), bytes.size());
    if (w.is_err()) failure = w.error();
    if (failure == Err::OK) {
        auto s = io.sync_file(fd.value());   // contents durable before the rename can expose them
        if (s.is_err()) failure = s.error();
    }
    io.close_file(fd.value());
    if (failure == Err::OK) {
        auto rn = io.rename_file(tmp, final_path);
        if (rn.is_err()) failure = rn.error();
    }
    if (failure == Err::OK) {
        auto ds = io.sync_dir(dir);          // make the rename itself durable
        if (ds.is_err()) failure = ds.error();
    }
    if (failure != Err::OK) {
        io.unlink_file(tmp);                 // best effort; recovery ignores stale temp files anyway
        return Result<void>::err(failure);
    }
    return Result<void>::ok();
}

}  // namespace minifs
