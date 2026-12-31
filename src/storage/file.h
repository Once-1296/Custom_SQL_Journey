#pragma once

#include "common/status.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <span>
#include <string>
#include <vector>

namespace mapsql
{

// A file of bytes, read and written at any offset: a file on disk, or one in memory for tests.
// Every failure is reported as a Status, usually kIoError. ReadAt may be called from several
// threads at once, also while one thread writes elsewhere in the file (the page store reads the
// database file without its mutex), and Sync while another thread writes or reads (the page
// store syncs its log without its mutex); nothing else is thread-safe.
class File
{
public:
    virtual ~File() = default;
    File(const File &) = delete;
    File &operator=(const File &) = delete;

    // Reads exactly `out.size()` bytes starting at `offset`. Reading past the end is an error.
    virtual Status ReadAt(std::uint64_t offset, std::span<std::byte> out) = 0;
    // Writes all of `data` at `offset`, growing the file if needed. Skipped bytes read as zeros.
    virtual Status WriteAt(std::uint64_t offset, std::span<const std::byte> data) = 0;
    virtual Result<std::uint64_t> Size() = 0;
    // Shrinks or grows the file to `size` bytes. Added bytes read as zeros.
    virtual Status Truncate(std::uint64_t size) = 0;
    // Returns once everything written so far is on stable storage.
    virtual Status Sync() = 0;
    // Takes an exclusive lock on the file, held while this object stays open, so that no other
    // process can lock it too: false if another process holds one. Advisory: only other MapSQL
    // processes look. Files in memory always get it; on Windows, OpenOsFile's sharing mode
    // already keeps other processes from opening the file to write.
    virtual Result<bool> TryLock() { return true; }

protected:
    File() = default;
};

enum class OpenMode : std::uint8_t
{
    kCreateNew,    // the file must not exist yet (kAlreadyExists if it does)
    kOpenExisting, // the file must exist (kNotFound if it doesn't)
    kOpenOrCreate,
};

// Opens a file in the operating system's file system for reading and writing. `path` is UTF-8.
// A new file can be read and written by its owner only (0600 on POSIX), since a database holds
// its users' password keys and the server's key; on Windows it gets its folder's permissions.
// On Windows a file another process has open fails with kBusy.
Result<std::unique_ptr<File>> OpenOsFile(const std::string &path, OpenMode mode);

// Deletes a file from the operating system's file system.
Status RemoveOsFile(const std::string &path);

// Whether users other than the file's owner may read or write it (POSIX permissions; always
// false on Windows, whose access lists this doesn't look at).
Result<bool> OthersCanReachFile(const std::string &path);

// A file held in memory. Several MemoryFiles can share the same bytes, which lets a test close a
// database and open it again:
//
//     auto bytes = std::make_shared<std::vector<std::byte>>();
//     ... Pager::Create(std::make_unique<MemoryFile>(bytes)) ...
//     ... Pager::Open(std::make_unique<MemoryFile>(bytes)) ...
class MemoryFile final : public File
{
public:
    using Bytes = std::vector<std::byte>;

    MemoryFile() : bytes_(std::make_shared<Bytes>()) {}
    explicit MemoryFile(std::shared_ptr<Bytes> bytes) : bytes_(std::move(bytes)) {}

    Status ReadAt(std::uint64_t offset, std::span<std::byte> out) override;
    Status WriteAt(std::uint64_t offset, std::span<const std::byte> data) override;
    Result<std::uint64_t> Size() override;
    Status Truncate(std::uint64_t size) override;
    Status Sync() override;

    const std::shared_ptr<Bytes> &SharedBytes() const noexcept { return bytes_; }

private:
    std::shared_ptr<Bytes> bytes_;
    std::shared_mutex mutex_; // a write may move the bytes
};

} // namespace mapsql
