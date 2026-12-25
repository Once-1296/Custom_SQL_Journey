#include "common/status.h"

#include <ostream>
#include <utility>

namespace mapsql
{

Status DamagedFile(const std::string &what)
{
    return Status(ErrorCode::kCorruption, "the database file is damaged: " + what);
}

std::string_view ErrorCodeName(ErrorCode code) noexcept
{
    switch (code)
    {
    case ErrorCode::kOk:
        return "OK";
    case ErrorCode::kSyntaxError:
        return "SyntaxError";
    case ErrorCode::kNotFound:
        return "NotFound";
    case ErrorCode::kAlreadyExists:
        return "AlreadyExists";
    case ErrorCode::kTypeError:
        return "TypeError";
    case ErrorCode::kDataError:
        return "DataError";
    case ErrorCode::kConstraintViolation:
        return "ConstraintViolation";
    case ErrorCode::kIoError:
        return "IoError";
    case ErrorCode::kCorruption:
        return "Corruption";
    case ErrorCode::kBusy:
        return "Busy";
    case ErrorCode::kPermissionDenied:
        return "PermissionDenied";
    case ErrorCode::kInvalidArgument:
        return "InvalidArgument";
    case ErrorCode::kNotSupported:
        return "NotSupported";
    case ErrorCode::kInternal:
        return "Internal";
    case ErrorCode::kRaised:
        return "Raised";
    case ErrorCode::kResourceExhausted:
        return "ResourceExhausted";
    }
    return "Unknown"; // a value cast from an integer outside the enum
}

std::ostream &operator<<(std::ostream &out, ErrorCode code)
{
    return out << ErrorCodeName(code);
}

Status::Status(ErrorCode code, std::string message) : code_(code), message_(std::move(message))
{
    assert(code != ErrorCode::kOk && "use Status() for success; an error needs an error code");
}

Status Status::WithSpan(SourceSpan span) const &
{
    return Status(*this).WithSpan(span);
}

Status Status::WithSpan(SourceSpan span) &&
{
    if (!IsOk() && !span_)
    {
        span_ = span;
    }
    return std::move(*this);
}

std::string Status::ToString() const
{
    if (IsOk())
    {
        return "OK";
    }
    std::string text(ErrorCodeName(code_));
    text += ": ";
    text += message_;
    return text;
}

std::ostream &operator<<(std::ostream &out, const Status &status)
{
    return out << status.ToString();
}

namespace internal
{

const Status &OkStatus() noexcept
{
    static const Status ok;
    return ok;
}

} // namespace internal

} // namespace mapsql
