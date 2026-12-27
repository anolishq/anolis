#pragma once

/**
 * @file status.hpp
 * @brief The result of a provider exchange, in the runtime's own type (kernel RFC, D3; #1098).
 */

#include <string>

namespace anolis {
namespace values {

/**
 * @brief A provider exchange's result code.
 *
 * Numbered as the provider protocol numbers them, so provider/value_codec
 * converts by number and a code the protocol does not name keeps it.
 */
enum class Status {
    Unspecified = 0,
    Ok = 1,
    InvalidArgument = 10,
    NotFound = 11,
    FailedPrecondition = 12,
    OutOfRange = 13,
    Unimplemented = 14,
    DeadlineExceeded = 20,
    Unavailable = 21,
    ResourceExhausted = 22,
    Internal = 30,
    DataLoss = 31,
};

/** @brief The code's name as the provider protocol prints it, e.g. "CODE_OK"; empty if it has none. */
inline std::string status_name(Status status) {
    switch (status) {
        case Status::Unspecified:
            return "CODE_UNSPECIFIED";
        case Status::Ok:
            return "CODE_OK";
        case Status::InvalidArgument:
            return "CODE_INVALID_ARGUMENT";
        case Status::NotFound:
            return "CODE_NOT_FOUND";
        case Status::FailedPrecondition:
            return "CODE_FAILED_PRECONDITION";
        case Status::OutOfRange:
            return "CODE_OUT_OF_RANGE";
        case Status::Unimplemented:
            return "CODE_UNIMPLEMENTED";
        case Status::DeadlineExceeded:
            return "CODE_DEADLINE_EXCEEDED";
        case Status::Unavailable:
            return "CODE_UNAVAILABLE";
        case Status::ResourceExhausted:
            return "CODE_RESOURCE_EXHAUSTED";
        case Status::Internal:
            return "CODE_INTERNAL";
        case Status::DataLoss:
            return "CODE_DATA_LOSS";
    }
    return {};
}

}  // namespace values
}  // namespace anolis
