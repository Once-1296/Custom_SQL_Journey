#include "storage/pager.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace mapsql
{
namespace
{

Status CheckCacheSize(std::size_t cache_pages)
{
    if (cache_pages < 2)
    {
        return Status(ErrorCode::kInvalidArgument, "the cache needs at least 2 pages");
    }
    return Status::Ok();
}

std::unique_ptr<File> LogInMemory(std::unique_ptr<File> wal)
{
    return wal != nullptr ? std::move(wal) : std::make_unique<MemoryFile>();
}

// Empties a map of pages kept for one transaction or statement. `clear()` keeps the bucket array
// and zeroes every bucket, even in an empty map, so once a big transaction had grown one to a
// million buckets every later statement, reads included, zeroed them all again: a lookup after a
// million-row load ran at a fifth of its speed until the database was reopened. A map grown past
// a few pages' worth of buckets is replaced instead, which frees the array.
template <typename Map>
void ForgetPages(Map &map)
{
    constexpr std::size_t kKeptBuckets = 64;
    if (map.bucket_count() > kKeptBuckets)
    {
        Map().swap(map);
    }
    else if (!map.empty())
    {
        map.clear();
    }
}

} // namespace

Pager::Pager(std::shared_ptr<PageStore> store, std::size_t cache_pages)
    : store_(std::move(store)), pool_(*this, cache_pages)
{
}

Pager::~Pager()
{
    Rollback();
}

Result<std::unique_ptr<Pager>> Pager::Opened(std::shared_ptr<PageStore> store,
                                             const PagerOptions &options)
{
    std::unique_ptr<Pager> pager(new Pager(std::move(store), options.cache_pages));
    // Read the header once, so that the first transaction's Begin reports only later commits.
    MAPSQL_RETURN_IF_ERROR(pager->Begin().GetStatus());
    pager->Rollback();
    return pager;
}

Result<std::unique_ptr<Pager>> Pager::Create(std::unique_ptr<File> file,
                                             const PagerOptions &options)
{
    return Create(std::move(file), nullptr, options);
}

Result<std::unique_ptr<Pager>> Pager::Create(std::unique_ptr<File> file, std::unique_ptr<File> wal,
                                             const PagerOptions &options)
{
    if (!IsValidPageSize(options.page_size))
    {
        return Status(ErrorCode::kInvalidArgument,
                      "the page size must be a power of two from 512 to 65536, not " +
                          std::to_string(options.page_size));
    }
    MAPSQL_RETURN_IF_ERROR(CheckCacheSize(options.cache_pages));
    FileHeader header;
    header.page_size = options.page_size;
    MAPSQL_ASSIGN_OR_RETURN(std::shared_ptr<PageStore> store,
                            PageStore::Create(std::move(file), LogInMemory(std::move(wal)), header,
                                              {options.checkpoint_frames}));
    return Opened(std::move(store), options);
}

Result<std::unique_ptr<Pager>> Pager::Open(std::unique_ptr<File> file, const PagerOptions &options)
{
    return Open(std::move(file), nullptr, options);
}

Result<std::unique_ptr<Pager>> Pager::Open(std::unique_ptr<File> file, std::unique_ptr<File> wal,
                                           const PagerOptions &options)
{
    MAPSQL_RETURN_IF_ERROR(CheckCacheSize(options.cache_pages));
    MAPSQL_ASSIGN_OR_RETURN(
        std::shared_ptr<PageStore> store,
        PageStore::Open(std::move(file), LogInMemory(std::move(wal)), {options.checkpoint_frames}));
    return Opened(std::move(store), options);
}

Result<std::unique_ptr<Pager>> Pager::Connect(std::shared_ptr<PageStore> store,
                                              const PagerOptions &options)
{
    MAPSQL_RETURN_IF_ERROR(CheckCacheSize(options.cache_pages));
    return Opened(std::move(store), options);
}

// ----- Transactions ------------------------------------------------------------------------

Result<bool> Pager::Begin()
{
    if (snapshot_)
    {
        return std::exchange(changed_unseen_, false);
    }
    MAPSQL_ASSIGN_OR_RETURN(const Snapshot snapshot, store_->BeginRead(defer_syncs_));
    snapshot_ = snapshot;
    bool changed = std::exchange(changed_unseen_, false);
    if (snapshot.version != seen_version_ || !header_read_)
    {
        changed = true;
        // Pages another connection committed since: the cached copies are out of date. The
        // header too, if one of them changed it (most commits only change table pages).
        bool header_changed = true;
        if (const std::optional<std::vector<PageId>> pages =
                store_->ChangedPages(seen_version_, snapshot.version);
            pages && header_read_)
        {
            for (const PageId id : *pages)
            {
                pool_.Discard(id);
            }
            changed_pages_.insert(changed_pages_.end(), pages->begin(), pages->end());
            header_changed = !pages->empty() && pages->front() == PageId(0); // they are sorted
        }
        else
        {
            pool_.DiscardAll();
            changed_pages_known_ = false;
        }
        if (header_changed)
        {
            if (Status read = ReadHeader(); !read.IsOk())
            {
                EndTransaction();
                return read;
            }
        }
        seen_version_ = snapshot.version;
    }
    return changed;
}

Status Pager::ReadHeader()
{
    std::vector<std::byte> page(store_->PageSize());
    MAPSQL_RETURN_IF_ERROR(store_->ReadPage(*snapshot_, PageId(0), page));
    MAPSQL_ASSIGN_OR_RETURN(const FileHeader header, DecodeFileHeader(page));
    header_ = snapshot_header_ = header;
    header_changed_ = false;
    header_read_ = true;
    return Status::Ok();
}

Status Pager::EnsureReading()
{
    if (snapshot_)
    {
        return Status::Ok();
    }
    MAPSQL_ASSIGN_OR_RETURN(changed_unseen_, Begin());
    return Status::Ok();
}

Status Pager::EnsureWriting()
{
    MAPSQL_RETURN_IF_ERROR(EnsureReading());
    if (!writing_)
    {
        MAPSQL_RETURN_IF_ERROR(store_->BeginWrite(*snapshot_));
        writing_ = true;
    }
    return Status::Ok();
}

std::optional<std::vector<PageId>> Pager::TakeChangedPages()
{
    std::optional<std::vector<PageId>> pages;
    if (changed_pages_known_)
    {
        std::sort(changed_pages_.begin(), changed_pages_.end());
        pages = std::move(changed_pages_);
    }
    changed_pages_.clear();
    changed_pages_known_ = true;
    return pages;
}

void Pager::EndTransaction()
{
    compacting_.reset();
    catalog_changed_ = false;
    ForgetPages(logged_);
    undo_.clear();
    ForgetPages(last_undo_);
    savepoints_.clear();
    writing_ = false;
    if (snapshot_)
    {
        store_->EndRead(*snapshot_);
        snapshot_.reset();
    }
}

Status Pager::Commit()
{
    if (!snapshot_)
    {
        return Status::Ok();
    }
    if (!writing_)
    {
        EndTransaction();
        return Status::Ok();
    }
    assert(pool_.PinnedFrameCount() == 0 && "a page guard is held across a commit");
    if (compacting_)
    {
        // The header's free list is out of date until EndCompacting.
        return Status(ErrorCode::kInternal, "a commit while the file is being compacted");
    }
    const std::vector<PageId> dirty = pool_.DirtyPages();
    // Pages whose newest frame isn't their current version (a savepoint rolled back over it):
    // they are logged again, so that their last frame before the commit mark is right.
    std::vector<PageId> stale;
    bool logged_changes = false;
    for (const auto &[id, page] : logged_)
    {
        logged_changes = logged_changes || page.current != 0;
        if (page.newest != page.current && !pool_.IsDirty(id) && id.Value() < header_.page_count)
        {
            stale.push_back(id);
        }
    }
    std::sort(stale.begin(), stale.end());
    if (dirty.empty() && stale.empty() && !header_changed_ && !logged_changes && !catalog_changed_)
    {
        store_->EndWrite(); // nothing changed after all
        EndTransaction();
        return Status::Ok();
    }
    // The last frame carries the commit mark; the header carries it when nothing else is left.
    const bool header_frame =
        header_changed_ || catalog_changed_ || (dirty.empty() && stale.empty());
    FileHeader header = header_;
    std::vector<std::pair<PageId, std::uint64_t>> published;
    const Status written = [&]() -> Status
    {
        const std::size_t frames = dirty.size() + stale.size() + (header_frame ? 1 : 0);
        std::size_t count = 0;
        const auto mark = [&] { return ++count == frames ? header_.page_count : 0; };
        for (const PageId id : dirty)
        {
            commit_mark_ = mark();
            const Status flushed = pool_.Flush(id);
            commit_mark_ = 0;
            MAPSQL_RETURN_IF_ERROR(flushed);
        }
        std::vector<std::byte> page(store_->PageSize());
        for (const PageId id : stale)
        {
            LoggedPage &logged = logged_[id];
            MAPSQL_RETURN_IF_ERROR(logged.current != 0 ? store_->ReadFrame(logged.current, id, page)
                                                       : store_->ReadPage(*snapshot_, id, page));
            MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t frame,
                                    store_->WriteFrame(id, page, mark()));
            logged.current = logged.newest = frame;
        }
        if (header_frame)
        {
            ++header.change_counter;
            header.schema_counter += catalog_changed_ ? 1 : 0;
            EncodeFileHeader(header, page);
            MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t frame,
                                    store_->WriteFrame(PageId(0), page, mark()));
            published.emplace_back(PageId(0), frame);
        }
        assert(count == frames);
        return Status::Ok();
    }();
    if (!written.IsOk())
    {
        if (!store_->Failure().IsOk())
        {
            // The commit mark may be on disk: the store has stopped, and the transaction with it.
            store_->EndWrite();
            EndTransaction();
        }
        return written; // otherwise the transaction goes on, and Commit can be tried again
    }
    for (const auto &[id, logged] : logged_)
    {
        if (logged.current != 0 && id.Value() < header.page_count)
        {
            published.emplace_back(id, logged.current);
        }
    }
    Result<std::uint64_t> version = store_->Publish(*snapshot_, published, !defer_syncs_);
    snapshot_.reset(); // Publish ended it
    if (!version.IsOk())
    {
        // The store has stopped; nothing more can be done with this transaction.
        EndTransaction();
        return version.GetStatus();
    }
    header_ = snapshot_header_ = header;
    header_changed_ = false;
    seen_version_ = *version;
    EndTransaction();
    return Status::Ok();
}

bool Pager::Rollback()
{
    if (!snapshot_)
    {
        return false;
    }
    bool changed = false;
    if (writing_)
    {
        assert(pool_.PinnedFrameCount() == 0 && "a page guard is held across a rollback");
        const std::vector<PageId> dirty = pool_.DirtyPages();
        changed = header_changed_ || !dirty.empty() || !logged_.empty();
        for (const PageId id : dirty)
        {
            pool_.Discard(id);
        }
        for (const auto &[id, logged] : logged_)
        {
            pool_.Discard(id); // a copy of this transaction's frame
        }
        header_ = snapshot_header_;
        header_changed_ = false;
        store_->EndWrite();
    }
    EndTransaction();
    return changed;
}

Result<std::size_t> Pager::Savepoint()
{
    MAPSQL_RETURN_IF_ERROR(EnsureReading());
    savepoints_.push_back({undo_.size(), header_, header_changed_});
    return savepoints_.size() - 1;
}

Result<bool> Pager::RollbackTo(std::size_t number)
{
    if (number >= savepoints_.size())
    {
        // A failure rolled the whole transaction back, savepoints and all.
        return Status(ErrorCode::kInvalidArgument, "the transaction was rolled back");
    }
    assert(pool_.PinnedFrameCount() == 0 && "a page guard is held across a rollback");
    const SavepointState state = savepoints_[number];
    const bool changed = undo_.size() > state.undo_size || !(header_ == state.header);
    // Newest entry first, so that a page ends up as its oldest entry after the savepoint says.
    for (std::size_t i = undo_.size(); i-- > state.undo_size;)
    {
        Undo &entry = undo_[i];
        if (!entry.image.empty())
        {
            Result<WriteGuard> guard = pool_.FetchNew(entry.page);
            if (!guard.IsOk())
            {
                Rollback();
                return Status(guard.GetStatus().Code(),
                              guard.GetStatus().Message() + "; the transaction was rolled back");
            }
            std::copy(entry.image.begin(), entry.image.end(), guard->Data().begin());
        }
        else
        {
            pool_.Discard(entry.page);
        }
        if (const auto logged = logged_.find(entry.page); logged != logged_.end())
        {
            logged->second.current = entry.current;
        }
        if (entry.previous == kNoUndo)
        {
            last_undo_.erase(entry.page);
        }
        else
        {
            last_undo_[entry.page] = entry.previous;
        }
    }
    undo_.resize(state.undo_size);
    header_ = state.header;
    header_changed_ = state.header_changed;
    savepoints_.resize(number + 1);
    compacting_.reset(); // its free pages are the undone state's no more
    return changed;
}

void Pager::Release(std::size_t number)
{
    if (number >= savepoints_.size())
    {
        return; // gone already, with the transaction
    }
    savepoints_.resize(number);
    if (savepoints_.empty())
    {
        undo_.clear();
        ForgetPages(last_undo_);
    }
}

Status Pager::NoteChange(PageId id, bool is_new)
{
    if (savepoints_.empty())
    {
        return Status::Ok();
    }
    const auto last = last_undo_.find(id);
    if (last != last_undo_.end() && last->second >= savepoints_.back().undo_size)
    {
        return Status::Ok(); // noted since the latest savepoint already
    }
    Undo entry;
    entry.page = id;
    entry.previous = last != last_undo_.end() ? last->second : kNoUndo;
    if (const auto logged = logged_.find(id); logged != logged_.end())
    {
        entry.current = logged->second.current;
    }
    if (!is_new && pool_.IsDirty(id))
    {
        // Changed in the cache only: the bytes there are the one copy of this version.
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pool_.FetchRead(id));
        entry.image.assign(guard.Data().begin(), guard.Data().end());
    }
    last_undo_[id] = undo_.size();
    undo_.push_back(std::move(entry));
    return Status::Ok();
}

// ----- The buffer pool's I/O ---------------------------------------------------------------

Status Pager::ReadPage(PageId id, std::span<std::byte> out)
{
    assert(snapshot_);
    if (writing_)
    {
        if (const auto logged = logged_.find(id);
            logged != logged_.end() && logged->second.current != 0)
        {
            return store_->ReadFrame(logged->second.current, id, out);
        }
    }
    return store_->ReadPage(*snapshot_, id, out);
}

Status Pager::WritePage(PageId id, std::span<std::byte> page)
{
    assert(writing_ && "only a writing transaction changes pages");
    MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t frame, store_->WriteFrame(id, page, commit_mark_));
    LoggedPage &logged = logged_[id];
    logged.current = logged.newest = frame;
    return Status::Ok();
}

// ----- Pages -------------------------------------------------------------------------------

Result<WriteGuard> Pager::Allocate(PageType type)
{
    MAPSQL_RETURN_IF_ERROR(EnsureWriting());
    if (compacting_ && !compacting_->empty())
    {
        const PageId id(*compacting_->begin());
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, Write(id, PageType::kFree));
        compacting_->erase(compacting_->begin());
        --header_.free_page_count;
        header_changed_ = true;
        const std::span<std::byte> page = guard.Data();
        std::ranges::fill(page, std::byte{0});
        SetPageType(page, type);
        return guard;
    }
    if (!compacting_ && header_.free_list_head.IsValid())
    {
        const PageId id = header_.free_list_head;
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, Write(id, PageType::kFree));
        const std::span<std::byte> page = guard.Data();
        const PageId next = LoadPageId(page.data() + kPageHeaderSize);
        if (header_.free_page_count == 0 || next.IsValid() != (header_.free_page_count > 1) ||
            (next.IsValid() && (next.Value() == 0 || next.Value() >= header_.page_count)))
        {
            return Status(ErrorCode::kCorruption, "the database file is damaged: the free list "
                                                  "is inconsistent");
        }
        header_.free_list_head = next;
        --header_.free_page_count;
        header_changed_ = true;
        std::ranges::fill(page, std::byte{0});
        SetPageType(page, type);
        return guard;
    }
    if (header_.page_count == std::numeric_limits<std::uint32_t>::max())
    {
        return Status(ErrorCode::kResourceExhausted,
                      "the database file has the most pages it can address");
    }
    const PageId id(header_.page_count);
    MAPSQL_RETURN_IF_ERROR(NoteChange(id, true));
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pool_.FetchNew(id));
    ++header_.page_count;
    header_changed_ = true;
    SetPageType(guard.Data(), type);
    return guard;
}

Status Pager::Free(PageId id)
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, Write(id));
    const std::span<std::byte> page = guard.Data();
    if (GetPageType(page) == PageType::kFree)
    {
        return Status(ErrorCode::kCorruption, "the database file is damaged: page " +
                                                  std::to_string(id.Value()) + " is freed twice");
    }
    std::ranges::fill(page, std::byte{0});
    SetPageType(page, PageType::kFree);
    ++header_.free_page_count;
    header_changed_ = true;
    if (compacting_)
    {
        compacting_->insert(id.Value()); // linked into the list by EndCompacting
        return Status::Ok();
    }
    StorePageId(page.data() + kPageHeaderSize, header_.free_list_head);
    header_.free_list_head = id;
    return Status::Ok();
}

Status Pager::BeginCompacting()
{
    MAPSQL_RETURN_IF_ERROR(EnsureWriting());
    assert(!compacting_);
    std::set<std::uint32_t> free;
    for (PageId id = header_.free_list_head; id.IsValid();)
    {
        MAPSQL_RETURN_IF_ERROR(CheckPageId(id));
        if (free.size() >= header_.free_page_count || !free.insert(id.Value()).second)
        {
            return Status(ErrorCode::kCorruption, "the database file is damaged: the free list "
                                                  "is inconsistent");
        }
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, Read(id, PageType::kFree));
        id = LoadPageId(page.Data().data() + kPageHeaderSize);
    }
    if (free.size() != header_.free_page_count)
    {
        return Status(ErrorCode::kCorruption, "the database file is damaged: the free list "
                                              "is inconsistent");
    }
    compacting_ = std::move(free);
    return Status::Ok();
}

Status Pager::EndCompacting()
{
    if (!compacting_)
    {
        return Status(ErrorCode::kInternal, "the file isn't being compacted");
    }
    std::set<std::uint32_t> free = std::move(*compacting_);
    compacting_.reset();
    // The free pages at the end of the file go: the file ends after its last page in use. Their
    // changes in the cache are dropped, so that the commit doesn't log them.
    while (header_.page_count > 1 && free.contains(header_.page_count - 1))
    {
        --header_.page_count;
        free.erase(header_.page_count);
        pool_.Discard(PageId(header_.page_count));
    }
    header_.free_page_count = static_cast<std::uint32_t>(free.size());
    // The rest, linked lowest first: that is the order Allocate takes them in.
    PageId next = PageId::Invalid();
    for (auto page = free.rbegin(); page != free.rend(); ++page)
    {
        const PageId id(*page);
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, Write(id, PageType::kFree));
        StorePageId(guard.Data().data() + kPageHeaderSize, next);
        next = id;
    }
    header_.free_list_head = next;
    header_changed_ = true;
    return Status::Ok();
}

Status Pager::CheckPageId(PageId id) const
{
    if (!id.IsValid() || id.Value() == 0 || id.Value() >= header_.page_count)
    {
        return Status(ErrorCode::kCorruption,
                      "the database file is damaged: it refers to page " +
                          (id.IsValid() ? std::to_string(id.Value()) : std::string("0xFFFFFFFF")) +
                          ", but has " + std::to_string(header_.page_count) + " pages");
    }
    return Status::Ok();
}

Status Pager::CheckType(PageId id, std::span<const std::byte> page, PageType expected) const
{
    const PageType actual = GetPageType(page);
    if (actual != expected)
    {
        return Status(ErrorCode::kCorruption,
                      "the database file is damaged: page " + std::to_string(id.Value()) +
                          " should be a " + std::string(PageTypeName(expected)) +
                          " page, but is a " + std::string(PageTypeName(actual)) + " page");
    }
    return Status::Ok();
}

Result<ReadGuard> Pager::Read(PageId id)
{
    MAPSQL_RETURN_IF_ERROR(EnsureReading());
    MAPSQL_RETURN_IF_ERROR(CheckPageId(id));
    return pool_.FetchRead(id);
}

Result<WriteGuard> Pager::Write(PageId id)
{
    MAPSQL_RETURN_IF_ERROR(EnsureWriting());
    MAPSQL_RETURN_IF_ERROR(CheckPageId(id));
    MAPSQL_RETURN_IF_ERROR(NoteChange(id, false));
    return pool_.FetchWrite(id);
}

Result<ReadGuard> Pager::Read(PageId id, PageType expected)
{
    MAPSQL_ASSIGN_OR_RETURN(ReadGuard guard, Read(id));
    MAPSQL_RETURN_IF_ERROR(CheckType(id, guard.Data(), expected));
    return guard;
}

Result<WriteGuard> Pager::Write(PageId id, PageType expected)
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, Write(id));
    MAPSQL_RETURN_IF_ERROR(CheckType(id, guard.Data(), expected));
    return guard;
}

PageId Pager::Root(std::size_t slot) const noexcept
{
    assert(slot < kRootSlotCount);
    return header_.roots[slot];
}

void Pager::SetRoot(std::size_t slot, PageId id) noexcept
{
    assert(slot < kRootSlotCount);
    assert(writing_ && "only a writing transaction changes the header");
    assert(!id.IsValid() || (id.Value() > 0 && id.Value() < header_.page_count));
    header_.roots[slot] = id;
    header_changed_ = true;
}

} // namespace mapsql
