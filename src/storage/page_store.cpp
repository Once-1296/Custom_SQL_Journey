#include "storage/page_store.h"

#include "common/crypto.h"
#include "common/endian.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <map>
#include <system_error>
#include <utility>

namespace mapsql
{
namespace
{

// How many changed pages of old commits the store remembers for ChangedPages, beyond those a
// checkpoint still needs.
constexpr std::size_t kRememberedPages = std::size_t{1} << 20;

Result<std::uint32_t> NewDatabaseId()
{
    std::array<std::uint8_t, 4> bytes{};
    MAPSQL_RETURN_IF_ERROR(RandomBytes(bytes));
    std::uint32_t id = 0;
    std::memcpy(&id, bytes.data(), bytes.size());
    return id == 0 ? 1 : id;
}

// The stores OpenPath has opened in this process, by canonical path, so that a second open of a
// file shares the first one's store instead of being refused by the lock.
struct Registry
{
    // Recursive: a store that fails while being opened is destroyed with the lock held.
    std::recursive_mutex mutex;
    std::map<std::string, std::weak_ptr<PageStore>> stores;
};

Registry &Stores()
{
    static Registry registry;
    return registry;
}

std::string StoreKey(const std::string &path)
{
    // Absolute first: weakly_canonical leaves a relative path relative while none of it exists,
    // so a new file's first open and the next (once it exists) would get different keys.
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::absolute(path, error);
    if (error)
    {
        return path;
    }
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(absolute, error);
    return error ? absolute.string() : canonical.string();
}

} // namespace

PageStore::PageStore(std::unique_ptr<PageFile> file, std::unique_ptr<Wal> wal,
                     const PageStoreOptions &options)
    : file_(std::move(file)), wal_(std::move(wal)), options_(options), page_size_(file_->PageSize())
{
}

Result<std::shared_ptr<PageStore>> PageStore::Create(std::unique_ptr<File> file,
                                                     std::unique_ptr<File> wal, FileHeader header,
                                                     const PageStoreOptions &options)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, file->Size());
    if (size != 0)
    {
        return Status(ErrorCode::kAlreadyExists, "the file already holds data");
    }
    MAPSQL_ASSIGN_OR_RETURN(header.database_id, NewDatabaseId());
    auto page_file = std::make_unique<PageFile>(std::move(file), header.page_size);
    std::vector<std::byte> page(header.page_size);
    EncodeFileHeader(header, page);
    MAPSQL_RETURN_IF_ERROR(page_file->WritePage(PageId(0), page));
    MAPSQL_RETURN_IF_ERROR(page_file->Sync());
    auto log = std::make_unique<Wal>(std::move(wal), header.page_size, header.database_id);
    log->Restart(); // a leftover log beside an empty file isn't ours (its database ID differs)
    return std::shared_ptr<PageStore>(new PageStore(std::move(page_file), std::move(log), options));
}

Result<std::shared_ptr<PageStore>> PageStore::Open(std::unique_ptr<File> file,
                                                   std::unique_ptr<File> wal,
                                                   const PageStoreOptions &options)
{
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, file->Size());
    if (size < kMinPageSize)
    {
        return Status(ErrorCode::kCorruption,
                      size == 0 ? "the file is empty, not a MapSQL database"
                                : "the file is too small to be a MapSQL database");
    }
    std::vector<std::byte> prefix(kMinPageSize);
    MAPSQL_RETURN_IF_ERROR(file->ReadAt(0, prefix));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint32_t page_size, ReadPageSize(prefix));
    if (size < page_size)
    {
        return DamagedFile("it is truncated");
    }
    auto page_file = std::make_unique<PageFile>(std::move(file), page_size);
    auto log = std::make_unique<Wal>(std::move(wal), page_size, ReadDatabaseId(prefix));

    // Recovery: copy the committed frames into the database file, newest last, then empty the
    // log. A crash in the middle leaves the log as it was, to be copied again.
    MAPSQL_ASSIGN_OR_RETURN(const Wal::Recovered recovered, log->Recover());
    if (!recovered.frames.empty())
    {
        std::unordered_map<PageId, std::uint64_t> newest;
        for (const Wal::Frame &frame : recovered.frames)
        {
            newest[frame.page] = frame.index;
        }
        std::vector<std::pair<PageId, std::uint64_t>> copies(newest.begin(), newest.end());
        std::sort(copies.begin(), copies.end());
        std::vector<std::byte> copy(page_size);
        for (const auto &[id, index] : copies)
        {
            if (id.Value() >= recovered.page_count)
            {
                continue; // a page the committed database doesn't have
            }
            MAPSQL_RETURN_IF_ERROR(log->Read(index, id, copy));
            MAPSQL_RETURN_IF_ERROR(page_file->WritePage(id, copy));
        }
        MAPSQL_RETURN_IF_ERROR(page_file->Sync());
    }
    log->Restart();

    std::vector<std::byte> page(page_size);
    MAPSQL_RETURN_IF_ERROR(page_file->ReadPage(PageId(0), page));
    MAPSQL_ASSIGN_OR_RETURN(const FileHeader header, DecodeFileHeader(page));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t file_size, page_file->GetFile().Size());
    if (file_size < std::uint64_t{header.page_count} * page_size)
    {
        return DamagedFile("it is truncated");
    }
    if (!recovered.frames.empty())
    {
        MAPSQL_RETURN_IF_ERROR(ShrinkTo(*page_file, header.page_count));
    }
    return std::shared_ptr<PageStore>(new PageStore(std::move(page_file), std::move(log), options));
}

Result<std::shared_ptr<PageStore>> PageStore::OpenPath(const std::string &path,
                                                       std::uint32_t page_size,
                                                       const PageStoreOptions &options)
{
    Registry &registry = Stores();
    const std::lock_guard lock(registry.mutex);
    std::erase_if(registry.stores, [](const auto &entry) { return entry.second.expired(); });
    const std::string key = StoreKey(path);
    if (const auto it = registry.stores.find(key); it != registry.stores.end())
    {
        if (std::shared_ptr<PageStore> store = it->second.lock())
        {
            return store;
        }
    }
    const Status in_use(ErrorCode::kBusy,
                        "the database file " + path + " is in use by another process");
    Result<std::unique_ptr<File>> opened = OpenOsFile(path, OpenMode::kOpenOrCreate);
    if (opened.GetStatus().Code() == ErrorCode::kBusy)
    {
        return in_use; // Windows: another process has it open
    }
    MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<File> file, std::move(opened));
    MAPSQL_ASSIGN_OR_RETURN(const bool locked, file->TryLock());
    if (!locked)
    {
        return in_use;
    }
    const std::string wal_path = path + "-wal";
    MAPSQL_ASSIGN_OR_RETURN(std::unique_ptr<File> wal,
                            OpenOsFile(wal_path, OpenMode::kOpenOrCreate));
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, file->Size());
    std::shared_ptr<PageStore> store;
    if (size == 0)
    {
        FileHeader header;
        header.page_size = page_size;
        MAPSQL_ASSIGN_OR_RETURN(store, Create(std::move(file), std::move(wal), header, options));
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(store, Open(std::move(file), std::move(wal), options));
    }
    store->key_ = key;
    store->wal_path_ = wal_path;
    registry.stores[key] = store;
    return store;
}

PageStore::~PageStore()
{
    // A store OpenPath shares closes with the registry locked, so that an open of the same file
    // in this process waits until the file (and its lock) is closed, instead of finding it in
    // use by "another process".
    std::unique_lock<std::recursive_mutex> registry;
    if (!key_.empty())
    {
        registry = std::unique_lock(Stores().mutex);
    }
    const std::lock_guard lock(mutex_);
    assert(readers_.empty() && !writing_ && "a pager outlived its page store");
    if (!failure_.IsOk() || !CheckpointLocked().IsOk() || wal_->End() > 0)
    {
        // The log keeps what the database file may lack, for the next open. Close both now,
        // while the registry is locked (members would close after it is unlocked).
        wal_.reset();
        file_.reset();
        return;
    }
    // Everything is in the database file. Deleting the log is all or nothing; a log in memory
    // stays as it is, which an open copies in again harmlessly.
    wal_.reset();
    if (!wal_path_.empty())
    {
        static_cast<void>(RemoveOsFile(wal_path_));
    }
    file_.reset(); // releases the lock while the registry is still locked
}

// ----- Reading -----------------------------------------------------------------------------

Result<Snapshot> PageStore::BeginRead(bool deferring)
{
    const std::lock_guard lock(mutex_);
    MAPSQL_RETURN_IF_ERROR(failure_);
    if (!deferring)
    {
        MAPSQL_RETURN_IF_ERROR(SyncLocked(latest_));
    }
    const auto at = std::lower_bound(readers_.begin(), readers_.end(), latest_,
                                     [](const std::pair<std::uint64_t, std::size_t> &reader,
                                        std::uint64_t version) { return reader.first < version; });
    if (at == readers_.end() || at->first != latest_)
    {
        readers_.insert(at, {latest_, 1});
    }
    else
    {
        ++at->second;
    }
    return Snapshot{latest_};
}

void PageStore::EndRead(Snapshot snapshot)
{
    const std::lock_guard lock(mutex_);
    EndReadLocked(snapshot);
}

void PageStore::EndReadLocked(Snapshot snapshot)
{
    const auto it = std::lower_bound(readers_.begin(), readers_.end(), snapshot.version,
                                     [](const std::pair<std::uint64_t, std::size_t> &reader,
                                        std::uint64_t version) { return reader.first < version; });
    assert(it != readers_.end() && it->first == snapshot.version);
    if (--it->second == 0)
    {
        readers_.erase(it);
    }
}

std::uint64_t PageStore::FrameAt(PageId id, std::uint64_t version) const
{
    const auto it = index_.find(id);
    if (it == index_.end())
    {
        return 0;
    }
    const std::vector<std::uint64_t> &frames = it->second;
    const auto after = std::upper_bound(frames.begin(), frames.end(), version);
    return after == frames.begin() ? 0 : *std::prev(after);
}

Status PageStore::ReadPage(Snapshot snapshot, PageId id, std::span<std::byte> out)
{
    {
        const std::lock_guard lock(mutex_);
        MAPSQL_RETURN_IF_ERROR(failure_);
        if (const std::uint64_t frame = FrameAt(id, snapshot.version); frame != 0)
        {
            return wal_->Read(FrameIndex(frame), id, out);
        }
    }
    // From the database file, without the mutex, so that readers on several threads (a parallel
    // scan's, other connections') wait for each other's reads no more than the disk makes them.
    // No one changes this page there meanwhile: a checkpoint only writes pages committed at or
    // before the oldest snapshot in use, which isn't newer than this one, and the lookup above
    // would have found such a page in the log.
    return file_->ReadPage(id, out);
}

std::uint64_t PageStore::Latest() const
{
    const std::lock_guard lock(mutex_);
    return latest_;
}

std::optional<std::vector<PageId>> PageStore::ChangedPages(std::uint64_t from,
                                                           std::uint64_t to) const
{
    const std::lock_guard lock(mutex_);
    if (from < forgotten_)
    {
        return std::nullopt;
    }
    // The commits are in version order, and a connection usually asks for the last few of many.
    std::vector<PageId> pages;
    for (auto commit = std::upper_bound(commits_.begin(), commits_.end(), from,
                                        [](std::uint64_t version, const Commit &later)
                                        { return version < later.version; });
         commit != commits_.end() && commit->version <= to; ++commit)
    {
        pages.insert(pages.end(), commit->pages.begin(), commit->pages.end());
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    return pages;
}

// ----- Writing -----------------------------------------------------------------------------

Status PageStore::BeginWrite(Snapshot snapshot)
{
    const std::lock_guard lock(mutex_);
    MAPSQL_RETURN_IF_ERROR(failure_);
    if (writing_)
    {
        return Status(ErrorCode::kBusy,
                      "the database is locked: another connection is writing to it");
    }
    if (snapshot.version != latest_)
    {
        return Status(ErrorCode::kBusy, "the database changed since this transaction began; "
                                        "roll back and try again");
    }
    writing_ = true;
    return Status::Ok();
}

Result<std::uint64_t> PageStore::WriteFrame(PageId id, std::span<std::byte> page,
                                            std::uint32_t commit)
{
    const std::lock_guard lock(mutex_);
    MAPSQL_RETURN_IF_ERROR(failure_);
    assert(writing_ && page.size() == page_size_);
    StoreLe(page.data(), ComputePageChecksum(id, page));
    if (commit != 0)
    {
        // The frames before the commit mark go first, on their own: if one of them fails, the
        // commit mark is certainly not on disk, and the transaction can go on.
        MAPSQL_RETURN_IF_ERROR(wal_->WriteWaiting());
    }
    Result<std::uint64_t> index = wal_->Append(id, page, commit);
    if (!index.IsOk())
    {
        if (commit != 0)
        {
            // A commit mark that may have reached the file: whether the transaction committed
            // is now up to recovery.
            failure_ = Status(ErrorCode::kIoError,
                              "an I/O error left it unknown whether a commit reached the disk; "
                              "close the database and open it again (" +
                                  index.GetStatus().Message() + ")");
        }
        return index.GetStatus();
    }
    return FrameNumber(*index);
}

Status PageStore::ReadFrame(std::uint64_t frame, PageId id, std::span<std::byte> out)
{
    const std::lock_guard lock(mutex_);
    MAPSQL_RETURN_IF_ERROR(failure_);
    return wal_->Read(FrameIndex(frame), id, out);
}

Result<std::uint64_t> PageStore::Publish(Snapshot snapshot,
                                         std::span<const std::pair<PageId, std::uint64_t>> pages,
                                         bool sync)
{
    const std::lock_guard lock(mutex_);
    EndReadLocked(snapshot);
    MAPSQL_RETURN_IF_ERROR(failure_);
    assert(writing_ && wal_->CommittedEnd() == wal_->End() && wal_->End() > 0);
    const std::uint64_t version = FrameNumber(wal_->CommittedEnd() - 1);
    if (sync)
    {
        if (Status synced = SyncLocked(version); !synced.IsOk())
        {
            writing_ = false;
            return synced;
        }
    }
    std::vector<PageId> changed;
    changed.reserve(pages.size());
    for (const auto &[id, frame] : pages)
    {
        assert(frame > latest_ && frame <= version);
        index_[id].push_back(frame);
        changed.push_back(id);
    }
    latest_ = version;
    RememberCommit(version, std::move(changed));
    writing_ = false;
    if (wal_->End() >= options_.checkpoint_frames)
    {
        // The commit is durable already (or is synced first): a checkpoint that fails only
        // leaves the log longer.
        static_cast<void>(CheckpointLocked());
    }
    return version;
}

Result<std::uint64_t> PageStore::SyncLog()
{
    std::unique_lock lock(mutex_);
    const std::uint64_t target = latest_;
    if (target > durable_ && failure_.IsOk())
    {
        // Every frame of the commits up to `target` was written as its commit was (Wal::Append
        // writes a commit frame at once), so syncing the file covers them, also while the writer
        // appends more frames to it.
        lock.unlock();
        const Status synced = wal_->SyncWritten();
        lock.lock();
        if (synced.IsOk())
        {
            durable_ = std::max(durable_, target);
            ++log_syncs_;
        }
        else if (failure_.IsOk())
        {
            static_cast<void>(SyncFailed(synced));
        }
    }
    if (std::exchange(lost_unsynced_, false))
    {
        return failure_;
    }
    return durable_;
}

bool PageStore::HasUnsyncedCommits() const
{
    const std::lock_guard lock(mutex_);
    return durable_ < latest_;
}

std::uint64_t PageStore::Durable() const
{
    const std::lock_guard lock(mutex_);
    return durable_;
}

Status PageStore::SyncLocked(std::uint64_t through)
{
    if (through <= durable_)
    {
        return Status::Ok();
    }
    if (Status synced = wal_->Sync(); !synced.IsOk())
    {
        return SyncFailed(synced);
    }
    durable_ = through;
    ++log_syncs_;
    return Status::Ok();
}

Status PageStore::SyncFailed(const Status &synced)
{
    // The commits waiting for it are of unknown fate: the store stops.
    lost_unsynced_ = true;
    failure_ = Status(ErrorCode::kIoError,
                      "an I/O error left it unknown whether a commit reached the disk; "
                      "close the database and open it again (" +
                          synced.Message() + ")");
    return failure_;
}

void PageStore::EndWrite()
{
    const std::lock_guard lock(mutex_);
    if (writing_)
    {
        wal_->Rewind();
        writing_ = false;
    }
}

void PageStore::RememberCommit(std::uint64_t version, std::vector<PageId> pages)
{
    remembered_pages_ += pages.size();
    commits_.push_back({version, std::move(pages)});
    // Forget old commits once there are many, but never one a checkpoint still has to copy.
    while (remembered_pages_ > kRememberedPages && commits_.front().version <= checkpointed_)
    {
        forgotten_ = commits_.front().version;
        remembered_pages_ -= commits_.front().pages.size();
        commits_.pop_front();
    }
}

// ----- Checkpoints -------------------------------------------------------------------------

Status PageStore::Checkpoint()
{
    const std::lock_guard lock(mutex_);
    return CheckpointLocked();
}

Status PageStore::CheckpointLocked()
{
    MAPSQL_RETURN_IF_ERROR(failure_);
    // The database file mustn't get a commit the log doesn't yet hold for sure.
    MAPSQL_RETURN_IF_ERROR(SyncLocked(latest_));
    std::uint64_t target = latest_;
    if (!readers_.empty())
    {
        target = std::min(target, readers_.front().first);
    }
    if (target > checkpointed_)
    {
        std::vector<PageId> pages;
        for (const Commit &commit : commits_)
        {
            if (commit.version > checkpointed_ && commit.version <= target)
            {
                pages.insert(pages.end(), commit.pages.begin(), commit.pages.end());
            }
        }
        std::sort(pages.begin(), pages.end());
        pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
        // Runs of consecutive pages go to the file in one write each, as the log has them: their
        // checksums were checked as they were read.
        constexpr std::size_t kRunPages = 64;
        std::vector<std::byte> run(std::min(pages.size(), kRunPages) * page_size_);
        PageId run_first;
        std::size_t run_pages = 0;
        const auto write_run = [&]
        {
            const std::size_t count = std::exchange(run_pages, 0);
            return file_->WriteCheckedPages(run_first, std::span(run).first(count * page_size_));
        };
        std::optional<std::uint32_t> page_count; // the header's, if it changed
        for (const PageId id : pages)
        {
            if (run_pages == kRunPages ||
                (run_pages > 0 && id.Value() != run_first.Value() + run_pages))
            {
                MAPSQL_RETURN_IF_ERROR(write_run());
            }
            if (run_pages == 0)
            {
                run_first = id;
            }
            const std::span<std::byte> page =
                std::span(run).subspan(run_pages++ * page_size_, page_size_);
            const std::uint64_t frame = FrameAt(id, target);
            assert(frame != 0);
            MAPSQL_RETURN_IF_ERROR(wal_->Read(FrameIndex(frame), id, page));
            if (id.Value() == 0)
            {
                MAPSQL_ASSIGN_OR_RETURN(const FileHeader header, DecodeFileHeader(page));
                page_count = header.page_count;
            }
        }
        if (run_pages > 0)
        {
            MAPSQL_RETURN_IF_ERROR(write_run());
        }
        MAPSQL_RETURN_IF_ERROR(file_->Sync());
        if (page_count)
        {
            MAPSQL_RETURN_IF_ERROR(ShrinkTo(*file_, *page_count));
        }
        checkpointed_ = target;
    }
    // Everything is in the database file, and no snapshot needs an older version than the
    // latest (else target would be below it): the log can start over, unless a writer has
    // frames in it.
    if (checkpointed_ == latest_ && !writing_ && wal_->End() > 0)
    {
        MAPSQL_RETURN_IF_ERROR(RestartLog());
    }
    return Status::Ok();
}

Status PageStore::ShrinkTo(PageFile &file, std::uint32_t page_count)
{
    // After a VACUUM the file ends sooner. Its header is synced first, so a crash before the
    // truncation leaves a longer file than the header says, which opening accepts.
    const std::uint64_t end = std::uint64_t{page_count} * file.PageSize();
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t size, file.GetFile().Size());
    if (size <= end)
    {
        return Status::Ok();
    }
    MAPSQL_RETURN_IF_ERROR(file.GetFile().Truncate(end));
    return file.Sync();
}

Status PageStore::RestartLog()
{
    const std::uint64_t frames = wal_->End();
    wal_->Restart();
    base_ += frames;
    index_.clear();
    return Status::Ok();
}

std::uint64_t PageStore::LogFrames() const
{
    const std::lock_guard lock(mutex_);
    return wal_->End();
}

std::uint64_t PageStore::LogSyncs() const
{
    const std::lock_guard lock(mutex_);
    return log_syncs_;
}

Status PageStore::Failure() const
{
    const std::lock_guard lock(mutex_);
    return failure_;
}

} // namespace mapsql
