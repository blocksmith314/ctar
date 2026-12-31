#ifndef CTAR_API_ERROR_H
#define CTAR_API_ERROR_H

#include <expected>
#include <string>
#include <utility>

#include <ctar/error.h>

#include "src/utils/status.h"

namespace ctar::detail
{
    inline ErrorCode MapErrorType(const ErrorType type) noexcept
    {
        switch (type)
        {
        case ErrorType::kNotFound:
            return ErrorCode::kNotFound;
        case ErrorType::kCorruption:
            return ErrorCode::kCorruption;
        case ErrorType::kNotSupported:
            return ErrorCode::kUnsupported;
        case ErrorType::kInvalidArgument:
            return ErrorCode::kInvalidArgument;
        case ErrorType::kIoError:
            return ErrorCode::kIo;
        case ErrorType::kRuntimeError:
            return ErrorCode::kRuntimeError;
        case ErrorType::kSuccess:
            break;
        }
        return ErrorCode::kRuntimeError;
    }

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
        return std::unexpected<Error>(Error{MapErrorType(status.type()), status.err_message});
    }
} // namespace ctar::detail

#endif // CTAR_API_ERROR_H
