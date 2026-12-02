#pragma once

/**
 * @file webrtc_error.h
 * @brief Strongly typed SDK Error and Result<T> types (no exceptions across API boundary).
 */

#include "rocc/webrtc/webrtc_export.h"

#include <optional>
#include <string>
#include <utility>

namespace rocc::webrtc {

/**
 * @brief Error classification codes returned across the SDK public boundary.
 */
enum class ErrorCode {
    Ok = 0,
    InvalidArgument,
    InvalidState,
    NotInitialized,
    AlreadyInitialized,
    SdpParseFailed,
    OperationFailed,
    Unsupported,
    InternalError
};

/**
 * @brief Returns a static human-readable name for an ErrorCode.
 */
ROCC_WEBRTC_API const char* ToString(ErrorCode code) noexcept;

/**
 * @brief Lightweight error value carrying a typed code and diagnostic message.
 */
struct ROCC_WEBRTC_API Error {
    ErrorCode code{ErrorCode::Ok};
    std::string message;

    [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::Ok; }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    static Error Ok() { return Error{ErrorCode::Ok, {}}; }
    static Error Make(ErrorCode c, std::string msg) {
        return Error{c, std::move(msg)};
    }
};

/**
 * @brief Value-or-error return wrapper for synchronous and asynchronous SDK operations.
 */
template <typename T>
class Result {
public:
    static Result Ok(T val) {
        return Result(std::move(val));
    }

    static Result Err(Error err) {
        if (err.ok()) {
            err.code = ErrorCode::InternalError;
        }
        return Result(std::move(err));
    }

    static Result Err(ErrorCode code, std::string message) {
        return Err(Error::Make(code, std::move(message)));
    }

    [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    [[nodiscard]] const T& value() const& { return *value_; }
    [[nodiscard]] T& value() & { return *value_; }
    [[nodiscard]] T&& value() && { return std::move(*value_); }

    [[nodiscard]] const Error& error() const noexcept { return error_; }

private:
    explicit Result(T val) : value_(std::move(val)), error_(Error::Ok()) {}
    explicit Result(Error err) : value_(std::nullopt), error_(std::move(err)) {}

    std::optional<T> value_;
    Error error_;
};

}  // namespace rocc::webrtc
