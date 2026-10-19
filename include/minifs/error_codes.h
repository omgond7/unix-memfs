#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <variant>

namespace minifs {

// Stable error codes. Numeric values are part of the wire protocol and must
// never be reassigned. Add new codes only with new, unused values.
enum class ErrorCode : uint16_t {
    OK                   = 0,
    ERR_NOT_FOUND        = 1,
    ERR_ALREADY_EXISTS   = 2,
    ERR_NOT_A_DIRECTORY  = 3,
    ERR_IS_A_DIRECTORY   = 4,
    ERR_NOT_EMPTY        = 5,
    ERR_INVALID_PATH     = 6,
    ERR_ROOT_PROTECTED   = 7,
    ERR_CWD_DELETED      = 8,
    ERR_NAME_TOO_LONG    = 9,
    ERR_PATH_TOO_LONG    = 10,
    ERR_IO_ERROR         = 11,
    ERR_PROTOCOL_ERROR   = 12,
    ERR_VERSION_MISMATCH = 13,
    ERR_FRAME_TOO_LARGE  = 14,
    ERR_RESOURCE_LIMIT   = 15,
    ERR_PERMISSION       = 16,
    ERR_AUTH_REQUIRED    = 17,
    ERR_DATA_CORRUPT     = 18,  // stored data (WAL/snapshot) failed validation
    ERR_TIMEOUT          = 19,  // an I/O deadline expired (idle connection, slow peer)
    ERR_INTERNAL         = 255,
};

// Convert an error code to a human-readable string.
const char* error_to_string(ErrorCode code);

// Result type: holds either a value of type T or an ErrorCode.
// Accessing value() on an error result (or error() on an ok result) throws
// std::bad_variant_access.
template <typename T>
class Result {
public:
    static Result ok(T value) {
        Result r;
        r.data_.template emplace<T>(std::move(value));
        return r;
    }

    static Result err(ErrorCode code) {
        Result r;
        r.data_.template emplace<ErrorCode>(code);
        return r;
    }

    bool is_ok() const { return std::holds_alternative<T>(data_); }
    bool is_err() const { return std::holds_alternative<ErrorCode>(data_); }

    const T& value() const { return std::get<T>(data_); }
    T& value() { return std::get<T>(data_); }
    T take_value() { return std::move(std::get<T>(data_)); }

    ErrorCode error() const { return std::get<ErrorCode>(data_); }

private:
    Result() = default;
    std::variant<T, ErrorCode> data_;
};

// Specialisation for operations with no value, only success or error.
template <>
class Result<void> {
public:
    static Result ok() { return Result(ErrorCode::OK); }
    static Result err(ErrorCode code) { return Result(code); }

    bool is_ok() const { return code_ == ErrorCode::OK; }
    bool is_err() const { return code_ != ErrorCode::OK; }
    ErrorCode error() const { return code_; }

private:
    explicit Result(ErrorCode code) : code_(code) {}
    ErrorCode code_ = ErrorCode::OK;
};

}  // namespace minifs
