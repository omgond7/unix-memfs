#pragma once
#include <cstddef>
#include <string>
#include <vector>

#include "minifs/error_codes.h"

namespace minifs {

constexpr size_t MAX_PATH_LENGTH = 4096;
constexpr size_t MAX_NAME_LENGTH = 255;

struct ParsedPath {
    bool is_absolute = false;             // Starts with '/'
    std::vector<std::string> components;  // Normalised components
};

// Splits and statically normalises a path. Pure string processing; never
// touches the filesystem.
//   - repeated and trailing '/' are ignored; "." components are dropped
//   - ".." removes the previous component; at the root of an absolute path it
//     is dropped; in a relative path, leading ".." components are kept
// Errors: ERR_INVALID_PATH (empty or contains NUL), ERR_PATH_TOO_LONG,
// ERR_NAME_TOO_LONG.
Result<ParsedPath> parse_path(const std::string& path);

// Same, with explicit length limits.
Result<ParsedPath> parse_path(const std::string& path, size_t max_path_length,
                              size_t max_name_length);

}  // namespace minifs
