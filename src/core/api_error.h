#ifndef CTAR_API_ERROR_H
#define CTAR_API_ERROR_H

#include <cassert>
#include <cstdlib>
#include <expected>
#include <string>
#include <utility>

#include <ctar/error.h>

#include "src/utils/status.h"

namespace ctar::detail
{
    struct ApiError
    {
        [[nodiscard]] static std::unexpected<Error> NotFound(std::string message)
        {
            return std::unexpected<Error>(Error{ErrorCode::kNotFound, std::move(message)});
        }

        [[nodiscard]] static std::unexpected<Error> InvalidArgument(std::string message)
        {
            return std::unexpected<Error>(Error{ErrorCode::kInvalidArgument, std::move(message)});
        }

        [[nodiscard]] static std::unexpected<Error> Corruption(std::string message)
        {
            return std::unexpected<Error>(Error{ErrorCode::kCorruption, std::move(message)});
        }

        [[nodiscard]] static std::unexpected<Error> Io(std::string message)
        {
            return std::unexpected<Error>(Error{ErrorCode::kIo, std::move(message)});
        }

        [[nodiscard]] static std::unexpected<Error> TooLarge(std::string message)
        {
            return std::unexpected<Error>(Error{ErrorCode::kTooLarge, std::move(message)});
        }

        [[nodiscard]] static std::unexpected<Error> Unsupported(std::string message)
        {
            return std::unexpected<Error>(Error{ErrorCode::kUnsupported, std::move(message)});
        }

        [[nodiscard]] static std::unexpected<Error> Runtime(std::string message)
        {
            return std::unexpected<Error>(Error{ErrorCode::kRuntimeError, std::move(message)});
        }
    };

    [[nodiscard]] inline std::unexpected<Error> FromStatus(const ErrorStatus& status)
    {
        switch (status.type())
        {
        case ErrorType::kNotFound:
            return ApiError::NotFound(status.err_message);
        case ErrorType::kCorruption:
            return ApiError::Corruption(status.err_message);
        case ErrorType::kNotSupported:
            return ApiError::Unsupported(status.err_message);
        case ErrorType::kInvalidArgument:
            return ApiError::InvalidArgument(status.err_message);
        case ErrorType::kIoError:
            return ApiError::Io(status.err_message);
        case ErrorType::kRuntimeError:
            return ApiError::Runtime(status.err_message);
        case ErrorType::kSuccess:
            break;
        }
        // Successful statuses are represented by expected's value state, so
        // FromStatus must only receive a failed ErrorStatus.
        assert(false && "FromStatus called with a successful ErrorStatus");
        std::abort();
    }
} // namespace ctar::detail

#endif // CTAR_API_ERROR_H
