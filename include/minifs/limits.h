#pragma once
#include <cstddef>
#include <cstdint>

#include "minifs/path.h"

namespace minifs {

// Configurable resource limits enforced by Filesystem. Exceeding a limit
// returns ERR_RESOURCE_LIMIT, except path/name length which return the more
// specific ERR_PATH_TOO_LONG / ERR_NAME_TOO_LONG.
struct ResourceLimits {
    size_t max_path_length = MAX_PATH_LENGTH;
    size_t max_name_length = MAX_NAME_LENGTH;
    uint64_t max_file_size = 256ull * 1024 * 1024;        // 256 MiB
    uint64_t max_total_size = 1024ull * 1024 * 1024;      // 1 GiB of file content
    size_t max_children = 65536;                          // per directory
    uint64_t max_inodes = 1000000;                        // including root
};

}  // namespace minifs
