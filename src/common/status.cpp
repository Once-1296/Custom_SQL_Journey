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
    case ErrorCode::kInterrupted:
        return "Interrupted";
    case ErrorCode::kResourceExhausted:
        return "ResourceExhausted";
    }
    return "Unknown"; // a value cast from an integer outside the enum
}

std::ostream &operator<<(std::ostream &out, ErrorCode code)
{
    return out << ErrorCodeName(code);
}

Status::Status(ErrorCode code, std::string message)
{
    assert(code != ErrorCode::kOk && "use Status() for success; an error needs an error code");
    if (code != ErrorCode::kOk)
    {
        error_ = new Error{code, std::move(message), std::nullopt};
    }
}

Status::Error *Status::Copy(const Error &error)
{
    return new Error(error);
}

void Status::Free(Error *error) noexcept
{
    delete error;
}

const std::string &Status::NoMessage() noexcept
{
    static const std::string empty;
    return empty;
}

const std::optional<SourceSpan> &Status::NoSpan() noexcept
{
    static const std::optional<SourceSpan> none;
    return none;
}

Status Status::WithSpan(SourceSpan span) const &
{
    return Status(*this).WithSpan(span);
}

Status Status::WithSpan(SourceSpan span) &&
{
    if (error_ && !error_->span)
    {
        error_->span = span;
    }
    return std::move(*this);
}

std::string Status::ToString() const
{
    if (IsOk())
    {
        return "OK";
    }
    std::string text(ErrorCodeName(error_->code));
    text += ": ";
    text += error_->message;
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
