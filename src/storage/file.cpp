#include "storage/file.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mapsql
{
namespace
{

Status EndOfFile(std::uint64_t offset, std::size_t length)
{
    return Status(ErrorCode::kIoError, "can't read " + std::to_string(length) +
                                           " bytes at offset " + std::to_string(offset) +
                                           ": the file is too short");
}

} // namespace

// MemoryFile

Status MemoryFile::ReadAt(std::uint64_t offset, std::span<std::byte> out)
{
    const std::shared_lock lock(mutex_);
    if (offset > bytes_->size() || out.size() > bytes_->size() - offset)
    {
        return EndOfFile(offset, out.size());
    }
    std::copy_n(bytes_->begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
    return Status::Ok();
}

Status MemoryFile::WriteAt(std::uint64_t offset, std::span<const std::byte> data)
{
    if (offset > std::numeric_limits<std::size_t>::max() - data.size())
    {
        return Status(ErrorCode::kIoError, "write past the largest possible file size");
    }
    const std::size_t end = static_cast<std::size_t>(offset) + data.size();
    const std::lock_guard lock(mutex_);
    if (end > bytes_->size())
    {
        bytes_->resize(end);
    }
    std::copy(data.begin(), data.end(), bytes_->begin() + static_cast<std::ptrdiff_t>(offset));
    return Status::Ok();
}

Result<std::uint64_t> MemoryFile::Size()
{
    const std::shared_lock lock(mutex_);
    return static_cast<std::uint64_t>(bytes_->size());
}

Status MemoryFile::Truncate(std::uint64_t size)
{
    const std::lock_guard lock(mutex_);
    bytes_->resize(static_cast<std::size_t>(size));
    return Status::Ok();
}

Status MemoryFile::Sync()
{
    return Status::Ok();
}

#ifdef _WIN32

namespace
{

Status WindowsError(std::string_view what, const std::string &path)
{
    const DWORD code = GetLastError();
    ErrorCode error = ErrorCode::kIoError;
    if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS)
    {
        error = ErrorCode::kAlreadyExists;
    }
    else if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
    {
        error = ErrorCode::kNotFound;
    }
    else if (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION)
    {
        error = ErrorCode::kBusy;
    }
    return Status(error, std::string(what) + " " + path + ": " +
                             std::system_category().message(static_cast<int>(code)));
}

Result<std::wstring> WidePath(const std::string &path)
{
    if (path.empty())
    {
        return Status(ErrorCode::kInvalidArgument, "the file name is empty");
    }
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                                           static_cast<int>(path.size()), nullptr, 0);
    if (length <= 0)
    {
        return Status(ErrorCode::kInvalidArgument, "the file name is not valid UTF-8");
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()),
                        wide.data(), length);
    return wide;
}

OVERLAPPED OverlappedAt(std::uint64_t offset)
{
    OVERLAPPED overlapped{};
    overlapped.Offset = static_cast<DWORD>(offset & 0xFFFFFFFF);
    overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return overlapped;
}

constexpr std::size_t kMaxChunk = 1u << 30; // ReadFile and WriteFile take 32-bit lengths

class WindowsFile final : public File
{
public:
    WindowsFile(HANDLE handle, std::string path) : handle_(handle), path_(std::move(path)) {}
    ~WindowsFile() override { CloseHandle(handle_); }

    Status ReadAt(std::uint64_t offset, std::span<std::byte> out) override
    {
        std::size_t done = 0;
        while (done < out.size())
        {
            const DWORD chunk = static_cast<DWORD>(std::min(out.size() - done, kMaxChunk));
            OVERLAPPED overlapped = OverlappedAt(offset + done);
            DWORD read = 0;
            if (!ReadFile(handle_, out.data() + done, chunk, &read, &overlapped))
            {
                if (GetLastError() == ERROR_HANDLE_EOF)
                {
                    return EndOfFile(offset, out.size());
                }
                return WindowsError("can't read", path_);
            }
            if (read == 0)
            {
                return EndOfFile(offset, out.size());
            }
            done += read;
        }
        return Status::Ok();
    }

    Status WriteAt(std::uint64_t offset, std::span<const std::byte> data) override
    {
        std::size_t done = 0;
        while (done < data.size())
        {
            const DWORD chunk = static_cast<DWORD>(std::min(data.size() - done, kMaxChunk));
            OVERLAPPED overlapped = OverlappedAt(offset + done);
            DWORD written = 0;
            if (!WriteFile(handle_, data.data() + done, chunk, &written, &overlapped) ||
                written == 0)
            {
                return WindowsError("can't write", path_);
            }
            done += written;
        }
        return Status::Ok();
    }

    Result<std::uint64_t> Size() override
    {
        LARGE_INTEGER size;
        if (!GetFileSizeEx(handle_, &size))
        {
            return WindowsError("can't get the size of", path_);
        }
        return static_cast<std::uint64_t>(size.QuadPart);
    }

    Status Truncate(std::uint64_t size) override
    {
        FILE_END_OF_FILE_INFO info{};
        info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
        if (!SetFileInformationByHandle(handle_, FileEndOfFileInfo, &info, sizeof(info)))
        {
            return WindowsError("can't resize", path_);
        }
        return Status::Ok();
    }

    Status Sync() override
    {
        if (!FlushFileBuffers(handle_))
        {
            return WindowsError("can't sync", path_);
        }
        return Status::Ok();
    }

private:
    HANDLE handle_;
    std::string path_;
};

} // namespace

Result<std::unique_ptr<File>> OpenOsFile(const std::string &path, OpenMode mode)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::wstring wide, WidePath(path));
    DWORD disposition = OPEN_ALWAYS;
    switch (mode)
    {
    case OpenMode::kCreateNew:
        disposition = CREATE_NEW;
        break;
    case OpenMode::kOpenExisting:
        disposition = OPEN_EXISTING;
        break;
    case OpenMode::kOpenOrCreate:
        disposition = OPEN_ALWAYS;
        break;
    }
    const HANDLE handle = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                                      nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return WindowsError("can't open", path);
    }
    return std::unique_ptr<File>(std::make_unique<WindowsFile>(handle, path));
}

Status RemoveOsFile(const std::string &path)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::wstring wide, WidePath(path));
    if (!DeleteFileW(wide.c_str()))
    {
        return WindowsError("can't delete", path);
    }
    return Status::Ok();
}

#else // POSIX

namespace
{

Status PosixError(std::string_view what, const std::string &path, int error_number)
{
    ErrorCode code = ErrorCode::kIoError;
    if (error_number == EEXIST)
    {
        code = ErrorCode::kAlreadyExists;
    }
    else if (error_number == ENOENT)
    {
        code = ErrorCode::kNotFound;
    }
    return Status(code, std::string(what) + " " + path + ": " +
                            std::generic_category().message(error_number));
}

bool FitsOffset(std::uint64_t offset, std::size_t length)
{
    constexpr auto kMax = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    return offset <= kMax && length <= kMax - offset;
}

class PosixFile final : public File
{
public:
    PosixFile(int fd, std::string path) : fd_(fd), path_(std::move(path)) {}
    ~PosixFile() override { close(fd_); }

    Status ReadAt(std::uint64_t offset, std::span<std::byte> out) override
    {
        if (!FitsOffset(offset, out.size()))
        {
            return EndOfFile(offset, out.size());
        }
        std::size_t done = 0;
        while (done < out.size())
        {
            const ssize_t read =
                pread(fd_, out.data() + done, out.size() - done, static_cast<off_t>(offset + done));
            if (read < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return PosixError("can't read", path_, errno);
            }
            if (read == 0)
            {
                return EndOfFile(offset, out.size());
            }
            done += static_cast<std::size_t>(read);
        }
        return Status::Ok();
    }

    Status WriteAt(std::uint64_t offset, std::span<const std::byte> data) override
    {
        if (!FitsOffset(offset, data.size()))
        {
            return Status(ErrorCode::kIoError, "write past the largest possible file size");
        }
        std::size_t done = 0;
        while (done < data.size())
        {
            const ssize_t written = pwrite(fd_, data.data() + done, data.size() - done,
                                           static_cast<off_t>(offset + done));
            if (written < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return PosixError("can't write", path_, errno);
            }
            done += static_cast<std::size_t>(written);
        }
        return Status::Ok();
    }

    Result<std::uint64_t> Size() override
    {
        struct stat info;
        if (fstat(fd_, &info) != 0)
        {
            return PosixError("can't get the size of", path_, errno);
        }
        return static_cast<std::uint64_t>(info.st_size);
    }

    Status Truncate(std::uint64_t size) override
    {
        if (!FitsOffset(size, 0))
        {
            return Status(ErrorCode::kIoError, "file size too large");
        }
        while (ftruncate(fd_, static_cast<off_t>(size)) != 0)
        {
            if (errno != EINTR)
            {
                return PosixError("can't resize", path_, errno);
            }
        }
        return Status::Ok();
    }

    Status Sync() override
    {
#ifdef __APPLE__
        // On macOS fsync() only reaches the drive's cache; F_FULLFSYNC reaches stable storage.
        if (fcntl(fd_, F_FULLFSYNC) == 0)
        {
            return Status::Ok();
        }
#endif
#if defined(__linux__)
        // fdatasync: the data, and the metadata needed to read it back (the size), but not
        // timestamps, which fsync would also wait for. As durable, and what SQLite does.
        while (fdatasync(fd_) != 0)
#else
        while (fsync(fd_) != 0)
#endif
        {
            if (errno != EINTR)
            {
                return PosixError("can't sync", path_, errno);
            }
        }
        return Status::Ok();
    }

    Result<bool> TryLock() override
    {
        // flock locks belong to the open file, not the process (unlike fcntl's), so even a second
        // open in this process is refused, and closing another descriptor doesn't drop the lock.
        while (flock(fd_, LOCK_EX | LOCK_NB) != 0)
        {
            if (errno == EWOULDBLOCK)
            {
                return false;
            }
            if (errno != EINTR)
            {
                return PosixError("can't lock", path_, errno);
            }
        }
        return true;
    }

private:
    int fd_;
    std::string path_;
};

} // namespace

Result<std::unique_ptr<File>> OpenOsFile(const std::string &path, OpenMode mode)
{
    if (path.empty())
    {
        return Status(ErrorCode::kInvalidArgument, "the file name is empty");
    }
    int flags = O_RDWR | O_CLOEXEC;
    switch (mode)
    {
    case OpenMode::kCreateNew:
        flags |= O_CREAT | O_EXCL;
        break;
    case OpenMode::kOpenExisting:
        break;
    case OpenMode::kOpenOrCreate:
        flags |= O_CREAT;
        break;
    }
    int fd = -1;
    do
    {
        fd = open(path.c_str(), flags, 0600); // the owner only (see file.h)
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
        return PosixError("can't open", path, errno);
    }
    return std::unique_ptr<File>(std::make_unique<PosixFile>(fd, path));
}

Status RemoveOsFile(const std::string &path)
{
    if (unlink(path.c_str()) != 0)
    {
        return PosixError("can't delete", path, errno);
    }
    return Status::Ok();
}

#endif

Result<bool> OthersCanReachFile(const std::string &path)
{
#ifdef _WIN32
    static_cast<void>(path);
    return false;
#else
    struct stat info{};
    if (stat(path.c_str(), &info) != 0)
    {
        return PosixError("can't look at", path, errno);
    }
    return (info.st_mode & (S_IRWXG | S_IRWXO)) != 0;
#endif
}

} // namespace mapsql
