#include "minifs/error_codes.h"

namespace minifs {

const char* error_to_string(ErrorCode code) {
    switch (code) {
        case ErrorCode::OK:                  return "OK";
        case ErrorCode::ERR_NOT_FOUND:       return "not found";
        case ErrorCode::ERR_ALREADY_EXISTS:  return "already exists";
        case ErrorCode::ERR_NOT_A_DIRECTORY: return "not a directory";
        case ErrorCode::ERR_IS_A_DIRECTORY:  return "is a directory";
        case ErrorCode::ERR_NOT_EMPTY:       return "directory not empty";
        case ErrorCode::ERR_INVALID_PATH:    return "invalid path";
        case ErrorCode::ERR_ROOT_PROTECTED:  return "cannot modify root";
        case ErrorCode::ERR_CWD_DELETED:     return "current directory deleted";
        case ErrorCode::ERR_NAME_TOO_LONG:   return "name too long";
        case ErrorCode::ERR_PATH_TOO_LONG:   return "path too long";
        case ErrorCode::ERR_IO_ERROR:        return "I/O error";
        case ErrorCode::ERR_PROTOCOL_ERROR:  return "protocol error";
        case ErrorCode::ERR_VERSION_MISMATCH: return "protocol version mismatch";
        case ErrorCode::ERR_FRAME_TOO_LARGE: return "frame too large";
        case ErrorCode::ERR_RESOURCE_LIMIT:  return "resource limit exceeded";
        case ErrorCode::ERR_PERMISSION:      return "permission denied";
        case ErrorCode::ERR_AUTH_REQUIRED:   return "authentication required";
        case ErrorCode::ERR_DATA_CORRUPT:    return "stored data is corrupt";
        case ErrorCode::ERR_TIMEOUT:         return "timed out";
        case ErrorCode::ERR_INTERNAL:        return "internal error";
    }
    return "unknown error";
}

}  // namespace minifs
