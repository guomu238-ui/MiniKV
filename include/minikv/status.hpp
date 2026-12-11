#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace minikv {

enum class StatusCode : std::uint8_t {
    kOk = 0,
    kNotFound,
    kCorruption,
    kIOError,
    kInvalidArgument,
};

class Status {
public:
    Status() = default;
    static Status OK() { return {}; }
    static Status NotFound(std::string_view msg = "") { return {StatusCode::kNotFound, msg}; }
    static Status Corruption(std::string_view msg = "") { return {StatusCode::kCorruption, msg}; }
    static Status IOError(std::string_view msg = "") { return {StatusCode::kIOError, msg}; }
    static Status InvalidArgument(std::string_view msg = "") {
        return {StatusCode::kInvalidArgument, msg};
    }

    bool ok() const { return code_ == StatusCode::kOk; }
    bool is_not_found() const { return code_ == StatusCode::kNotFound; }
    bool is_corruption() const { return code_ == StatusCode::kCorruption; }
    bool is_io_error() const { return code_ == StatusCode::kIOError; }
    bool is_invalid_argument() const { return code_ == StatusCode::kInvalidArgument; }
    StatusCode code() const { return code_; }
    const std::string& message() const { return message_; }

    std::string ToString() const {
        std::string label;
        switch (code_) {
        case StatusCode::kOk: label = "OK"; break;
        case StatusCode::kNotFound: label = "NotFound"; break;
        case StatusCode::kCorruption: label = "Corruption"; break;
        case StatusCode::kIOError: label = "IOError"; break;
        case StatusCode::kInvalidArgument: label = "InvalidArgument"; break;
        }
        if (!message_.empty()) {
            label += ": ";
            label += message_;
        }
        return label;
    }

private:
    Status(StatusCode code, std::string_view msg) : code_(code), message_(msg) {}
    StatusCode code_ = StatusCode::kOk;
    std::string message_;
};

}  // namespace minikv
