#pragma once

// The write-ahead log's file format (docs/internals/storage.md, "The write-ahead log"): a header,
// then frames of one page each, each frame's checksum continuing from the one before. This class
// reads and writes frames and finds the committed ones after a crash; the page store
// (storage/page_store.h) decides what they mean. Not thread-safe.

#include "common/status.h"
#include "storage/file.h"
#include "storage/page.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace mapsql
{

inline constexpr std::size_t kWalHeaderSize = 48;
inline constexpr std::size_t kWalFrameHeaderSize = 24;
inline constexpr std::uint32_t kWalVersion = 1;

class Wal
{
public:
    // The log in `file` of the database whose pages have `page_size` bytes and whose file header
    // has `database_id`. Reads nothing: call Recover() for a log that may hold frames, or
    // Restart() to empty it.
    Wal(std::unique_ptr<File> file, std::uint32_t page_size, std::uint32_t database_id);

    // A frame recovery found committed: its page and its index in the log (from 0).
    struct Frame
    {
        PageId page;
        std::uint64_t index;
    };
    struct Recovered
    {
        std::vector<Frame> frames;    // every committed frame, in log order
        std::uint32_t page_count = 0; // the page count the last commit recorded (0: none)
    };
    // Reads the log from the start and returns its committed frames: the valid ones up to the
    // last commit mark. The next frame appended goes right after them. A log without a valid
    // header, or with another page size or database ID, has none.
    Result<Recovered> Recover();

    // Appends a frame holding `page` (PageSize() bytes, its checksum set) as page `id`. `commit`
    // is the database's page count in a transaction's last frame, 0 in the others. Returns the
    // frame's index. A frame that fails to be written may be written again at the same index.
    //
    // Frames go to the file several at a time, in one write: a transaction's frames wait (and
    // are read from memory) until its commit frame, until kMaxWaitingFrames wait, or until the
    // log is synced. A failed write drops only the frame being appended; those before it wait
    // for the next one. Call WriteWaiting first to keep a commit frame's write to itself.
    Result<std::uint64_t> Append(PageId id, std::span<const std::byte> page, std::uint32_t commit);
    // Reads the page in frame `index`, which holds page `id`, checking the page's checksum.
    Status Read(std::uint64_t index, PageId id, std::span<std::byte> out);
    // Writes the waiting frames, then syncs the file.
    Status Sync();
    // Syncs what is written so far without writing the waiting frames. Unlike everything else
    // here it may run on another thread while the writer appends (the page store's SyncLog):
    // it touches nothing but the file's sync.
    Status SyncWritten() { return file_->Sync(); }
    // Writes the waiting frames. Before a commit frame, this tells a failed earlier frame (the
    // transaction can go on) from a failed commit frame (which may have reached the disk).
    Status WriteWaiting();

    // How many frames may wait to be written together: 64 of 4 KB pages are 260 KB.
    static constexpr std::size_t kMaxWaitingFrames = 64;

    // The index the next frame gets, and the one after the last commit frame.
    std::uint64_t End() const noexcept { return end_; }
    std::uint64_t CommittedEnd() const noexcept { return committed_end_; }
    // Forgets the frames after the last commit frame (the waiting ones among them): the next one
    // appended writes over them.
    void Rewind() noexcept;
    // Empties the log: the next frame appended goes first, after a new header with a new random
    // salt, so no old frame can be taken for a new one. The file isn't truncated: a crash in the
    // middle of truncating could leave part of the old log looking valid.
    void Restart() noexcept;

    std::uint32_t PageSize() const noexcept { return page_size_; }
    File &GetFile() noexcept { return *file_; }

private:
    std::uint64_t FrameOffset(std::uint64_t index) const noexcept;
    std::size_t FrameSize() const noexcept { return kWalFrameHeaderSize + page_size_; }
    Status WriteHeader();

    std::unique_ptr<File> file_;
    std::uint32_t page_size_;
    std::uint32_t database_id_;
    std::uint64_t salt_ = 0;
    bool header_written_ = false; // whether the file starts with this generation's header
    std::uint32_t header_checksum_ = 0;
    std::uint64_t end_ = 0;
    std::uint32_t chain_ = 0; // the checksum the next frame continues from
    std::uint64_t committed_end_ = 0;
    std::uint32_t committed_chain_ = 0;
    std::vector<std::byte> buffer_; // one frame
    // The frames appended but not yet written: `waiting_count_` of them from `waiting_first_`.
    std::vector<std::byte> waiting_;
    std::uint64_t waiting_first_ = 0;
    std::size_t waiting_count_ = 0;
};

} // namespace mapsql
