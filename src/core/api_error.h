#ifndef CTAR_API_ERROR_H
#define CTAR_API_ERROR_H

#include <string>
#include <utility>

#include <ctar/error.h>

#include "src/utils/status.h"

namespace ctar::detail
{
    inline Error MakeError(const ErrorCode code, std::string message) { return {code, std::move(message)}; }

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

    inline Error FromStatus(const ErrorStatus& status)
    {
        return {MapErrorType(status.type()), status.err_message};
    }
} // namespace ctar::detail

#endif // CTAR_API_ERROR_H
