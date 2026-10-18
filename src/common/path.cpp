#include "minifs/path.h"

namespace minifs {

Result<ParsedPath> parse_path(const std::string& path) {
    return parse_path(path, MAX_PATH_LENGTH, MAX_NAME_LENGTH);
}

Result<ParsedPath> parse_path(const std::string& path, size_t max_path_length,
                              size_t max_name_length) {
    if (path.empty()) return Result<ParsedPath>::err(ErrorCode::ERR_INVALID_PATH);
    if (path.size() > max_path_length) return Result<ParsedPath>::err(ErrorCode::ERR_PATH_TOO_LONG);
    if (path.find('\0') != std::string::npos) {
        return Result<ParsedPath>::err(ErrorCode::ERR_INVALID_PATH);
    }

    ParsedPath out;
    out.is_absolute = (path[0] == '/');

    size_t pos = 0;
    while (pos <= path.size()) {
        size_t end = path.find('/', pos);
        if (end == std::string::npos) end = path.size();
        const std::string comp = path.substr(pos, end - pos);
        pos = end + 1;

        if (comp.empty() || comp == ".") continue;
        if (comp.size() > max_name_length) {
            return Result<ParsedPath>::err(ErrorCode::ERR_NAME_TOO_LONG);
        }
        if (comp == "..") {
            if (!out.components.empty() && out.components.back() != "..") {
                out.components.pop_back();
            } else if (!out.is_absolute) {
                out.components.push_back(comp);
            }
            // Absolute path at root: ".." stays at root.
            continue;
        }
        out.components.push_back(comp);
    }
    return Result<ParsedPath>::ok(std::move(out));
}

}  // namespace minifs
