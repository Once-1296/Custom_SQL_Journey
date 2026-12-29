#include "storage/wal.h"

#include "common/crc32c.h"
#include "common/crypto.h"
#include "common/endian.h"

#include <array>
#include <cassert>
#include <cstring>
#include <string>
#include <utility>

namespace mapsql
{
namespace
{

constexpr std::array<char, 16> kWalMagic = {'M', 'a', 'p',  'S',  'Q',  'L',  ' ',  'l',
                                            'o', 'g', '\0', '\0', '\0', '\0', '\0', '\0'};

// The log header's fields.
constexpr std::size_t kWalVersionOffset = 16;
constexpr std::size_t kWalPageSizeOffset = 20;
constexpr std::size_t kWalDatabaseIdOffset = 24;
constexpr std::size_t kWalSaltOffset = 32;
constexpr std::size_t kWalChecksumOffset = 40;

// A frame header's fields.
constexpr std::size_t kFramePageOffset = 0;
constexpr std::size_t kFrameCommitOffset = 4;
constexpr std::size_t kFrameSaltOffset = 8;
constexpr std::size_t kFrameChecksumOffset = 16;

std::array<std::byte, kWalHeaderSize> EncodeWalHeader(std::uint32_t page_size,
                                                      std::uint32_t database_id, std::uint64_t salt)
{
    std::array<std::byte, kWalHeaderSize> header{};
    std::memcpy(header.data(), kWalMagic.data(), kWalMagic.size());
    StoreLe(header.data() + kWalVersionOffset, kWalVersion);
    StoreLe(header.data() + kWalPageSizeOffset, page_size);
    StoreLe(header.data() + kWalDatabaseIdOffset, database_id);
    StoreLe(header.data() + kWalSaltOffset, salt);
    StoreLe(header.data() + kWalChecksumOffset,
            Crc32c(std::span<const std::byte>(header).first(kWalChecksumOffset)));
    return header;
}

// The checksum of a frame whose header (its first 16 bytes) and page are in `frame`.
std::uint32_t FrameChecksum(std::span<const std::byte> frame, std::uint32_t chain) noexcept
{
    const std::uint32_t crc = Crc32c(frame.first(kFrameChecksumOffset), chain);
    return Crc32c(frame.subspan(kWalFrameHeaderSize), crc);
}

Result<std::uint64_t> NewWalSalt()
{
    std::array<std::uint8_t, 8> bytes{};
    MAPSQL_RETURN_IF_ERROR(RandomBytes(bytes));
    std::uint64_t salt = 0;
    std::memcpy(&salt, bytes.data(), bytes.size());
    return salt;
}

} // namespace

Wal::Wal(std::unique_ptr<File> file, std::uint32_t page_size, std::uint32_t database_id)
    : file_(std::move(file)), page_size_(page_size), database_id_(database_id),
      buffer_(kWalFrameHeaderSize + page_size)
{
    assert(IsValidPageSize(page_size));
}

std::uint64_t Wal::FrameOffset(std::uint64_t index) const noexcept
{
    return kWalHeaderSize + index * (kWalFrameHeaderSize + std::uint64_t{page_size_});
}

Result<Wal::Recovered> Wal::Recover()
{
    end_ = committed_end_ = 0;
    waiting_count_ = 0;
    header_written_ = false;
    Recovered recovered;
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, file_->Size());
    if (size < kWalHeaderSize)
    {
        return recovered;
    }
    std::array<std::byte, kWalHeaderSize> header{};
    MAPSQL_RETURN_IF_ERROR(file_->ReadAt(0, header));
    const std::uint64_t salt = LoadLe<std::uint64_t>(header.data() + kWalSaltOffset);
    if (header != EncodeWalHeader(page_size_, database_id_, salt))
    {
        return recovered; // damaged, or another database's: ignored
    }
    salt_ = salt;
    header_written_ = true;
    header_checksum_ = chain_ = committed_chain_ =
        LoadLe<std::uint32_t>(header.data() + kWalChecksumOffset);
    std::vector<Frame> pending;
    for (std::uint64_t index = 0; FrameOffset(index + 1) <= size; ++index)
    {
        MAPSQL_RETURN_IF_ERROR(file_->ReadAt(FrameOffset(index), buffer_));
        const PageId page = LoadPageId(buffer_.data() + kFramePageOffset);
        const std::uint32_t checksum = FrameChecksum(buffer_, chain_);
        if (LoadLe<std::uint64_t>(buffer_.data() + kFrameSaltOffset) != salt_ ||
            LoadLe<std::uint32_t>(buffer_.data() + kFrameChecksumOffset) != checksum ||
            !page.IsValid())
        {
            break; // a torn frame, or one left from before: the log ends here
        }
        chain_ = checksum;
        end_ = index + 1;
        pending.push_back({page, index});
        if (const std::uint32_t commit = LoadLe<std::uint32_t>(buffer_.data() + kFrameCommitOffset);
            commit != 0)
        {
            recovered.frames.insert(recovered.frames.end(), pending.begin(), pending.end());
            pending.clear();
            recovered.page_count = commit;
            committed_end_ = end_;
            committed_chain_ = chain_;
        }
    }
    Rewind();
    return recovered;
}

Status Wal::WriteHeader()
{
    MAPSQL_ASSIGN_OR_RETURN(salt_, NewWalSalt());
    const std::array<std::byte, kWalHeaderSize> header =
        EncodeWalHeader(page_size_, database_id_, salt_);
    MAPSQL_RETURN_IF_ERROR(file_->WriteAt(0, header));
    header_written_ = true;
    header_checksum_ = LoadLe<std::uint32_t>(header.data() + kWalChecksumOffset);
    chain_ = committed_chain_ = header_checksum_;
    return Status::Ok();
}

Result<std::uint64_t> Wal::Append(PageId id, std::span<const std::byte> page, std::uint32_t commit)
{
    assert(id.IsValid() && page.size() == page_size_);
    if (!header_written_)
    {
        // The new header is synced before any frame goes after it. Until then the old header
        // and all of the old frames are still there; once it is on disk, the old frames' salt
        // is wrong. Either way recovery never sees part of an old log, which could copy older
        // versions over pages a checkpoint already put in the database file.
        assert(end_ == 0);
        MAPSQL_RETURN_IF_ERROR(WriteHeader());
        if (Status synced = file_->Sync(); !synced.IsOk())
        {
            header_written_ = false;
            return synced;
        }
    }
    assert(waiting_count_ == 0 || waiting_first_ + waiting_count_ == end_);
    if (waiting_count_ == 0)
    {
        waiting_first_ = end_;
    }
    if (const std::size_t size = (waiting_count_ + 1) * FrameSize(); waiting_.size() < size)
    {
        waiting_.resize(size); // never shrinks, so frames aren't zeroed again for each batch
    }
    const std::span<std::byte> frame =
        std::span(waiting_).subspan(waiting_count_ * FrameSize(), FrameSize());
    StorePageId(frame.data() + kFramePageOffset, id);
    StoreLe(frame.data() + kFrameCommitOffset, commit);
    StoreLe(frame.data() + kFrameSaltOffset, salt_);
    StoreLe(frame.data() + 20, std::uint32_t{0});
    std::memcpy(frame.data() + kWalFrameHeaderSize, page.data(), page.size());
    const std::uint32_t checksum = FrameChecksum(frame, chain_);
    StoreLe(frame.data() + kFrameChecksumOffset, checksum);
    ++waiting_count_;
    if (commit != 0 || waiting_count_ == kMaxWaitingFrames)
    {
        // With a commit frame, the frames before it are normally written already (see
        // WriteWaiting), so a failure here is the commit frame's own.
        if (Status written = WriteWaiting(); !written.IsOk())
        {
            --waiting_count_; // this frame may be appended again; the ones before it still wait
            return written;
        }
    }
    chain_ = checksum;
    const std::uint64_t index = end_++;
    if (commit != 0)
    {
        committed_end_ = end_;
        committed_chain_ = chain_;
    }
    return index;
}

Status Wal::WriteWaiting()
{
    if (waiting_count_ == 0)
    {
        return Status::Ok();
    }
    MAPSQL_RETURN_IF_ERROR(file_->WriteAt(FrameOffset(waiting_first_),
                                          std::span(waiting_).first(waiting_count_ * FrameSize())));
    waiting_count_ = 0;
    return Status::Ok();
}

Status Wal::Read(std::uint64_t index, PageId id, std::span<std::byte> out)
{
    assert(index < end_ && out.size() == page_size_);
    if (waiting_count_ > 0 && index >= waiting_first_ && index < waiting_first_ + waiting_count_)
    {
        // Not written yet: from memory.
        std::memcpy(out.data(),
                    waiting_.data() + (index - waiting_first_) * FrameSize() + kWalFrameHeaderSize,
                    page_size_);
    }
    else
    {
        MAPSQL_RETURN_IF_ERROR(file_->ReadAt(FrameOffset(index) + kWalFrameHeaderSize, out));
    }
    if (LoadLe<std::uint32_t>(out.data()) != ComputePageChecksum(id, out))
    {
        return DamagedFile("the write-ahead log's copy of page " + std::to_string(id.Value()) +
                           " has a wrong checksum");
    }
    return Status::Ok();
}

Status Wal::Sync()
{
    MAPSQL_RETURN_IF_ERROR(WriteWaiting());
    return file_->Sync();
}

void Wal::Rewind() noexcept
{
    end_ = committed_end_;
    chain_ = committed_chain_;
    waiting_count_ = 0; // a commit frame writes every frame before it: these were all after it
}

void Wal::Restart() noexcept
{
    header_written_ = false;
    end_ = committed_end_ = 0;
    waiting_count_ = 0;
}

} // namespace mapsql
