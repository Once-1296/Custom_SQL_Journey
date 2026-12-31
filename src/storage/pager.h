#pragma once

#include "common/status.h"
#include "storage/buffer_pool.h"
#include "storage/file.h"
#include "storage/page.h"
#include "storage/page_file.h"
#include "storage/page_store.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

namespace mapsql
{

struct PagerOptions
{
    // The page size of a new database. An existing database keeps the one it was created with.
    std::uint32_t page_size = kDefaultPageSize;
    // How many pages the buffer pool keeps in memory.
    std::size_t cache_pages = 2048;
    // For a new store: the log size, in frames, at which a commit starts a checkpoint.
    std::uint64_t checkpoint_frames = PageStoreOptions{}.checkpoint_frames;
};

// One connection's view of a database as pages: it reads a snapshot of the committed pages from
// the page store (storage/page_store.h) through a buffer pool of its own, keeps its changes
// there until they commit, allocates and frees pages, and owns its copy of the file header (page
// 0). Freed pages go on a free list and are reused before the file grows. Not thread-safe.
//
// Transactions. Every page access happens in a transaction, which starts by itself at the first
// access if Begin() hasn't started one: a snapshot of the latest commit. The first change makes
// it a writing transaction (kBusy if another connection is writing, or if a commit came after
// the snapshot). Commit() makes the changes durable and visible to transactions that begin
// afterwards; Rollback() forgets them. Savepoints mark points inside a transaction to roll back
// to (docs/internals/storage.md, "Savepoints").
class Pager final : private PageIo
{
public:
    // Starts a new database in `file`, which must be empty, with its log in `wal` (or, without
    // one, in memory: what it holds is lost if this process stops before a checkpoint).
    static Result<std::unique_ptr<Pager>> Create(std::unique_ptr<File> file,
                                                 const PagerOptions &options = {});
    static Result<std::unique_ptr<Pager>>
    Create(std::unique_ptr<File> file, std::unique_ptr<File> wal, const PagerOptions &options = {});
    // Opens the database in `file` and its log, recovering what the log committed, and checks
    // the file header. `options.page_size` is ignored.
    static Result<std::unique_ptr<Pager>> Open(std::unique_ptr<File> file,
                                               const PagerOptions &options = {});
    static Result<std::unique_ptr<Pager>>
    Open(std::unique_ptr<File> file, std::unique_ptr<File> wal, const PagerOptions &options = {});
    // A connection to a store that is already open, such as another pager's.
    static Result<std::unique_ptr<Pager>> Connect(std::shared_ptr<PageStore> store,
                                                  const PagerOptions &options = {});

    // Rolls back a transaction in progress.
    ~Pager() override;
    Pager(const Pager &) = delete;
    Pager &operator=(const Pager &) = delete;

    std::uint32_t PageSize() const noexcept override { return store_->PageSize(); }
    // Pages in the database, page 0 and free pages included.
    std::uint32_t PageCount() const noexcept { return header_.page_count; }
    std::uint32_t FreePageCount() const noexcept { return header_.free_page_count; }

    // ----- Transactions -------------------------------------------------------------------
    // Starts a transaction reading the latest committed state, if none is in progress. True if
    // the database changed since this connection last read it (another connection committed),
    // so whatever was built from its pages must be built again.
    Result<bool> Begin();
    bool InTransaction() const noexcept { return snapshot_.has_value(); }
    bool Writing() const noexcept { return writing_; }
    // Ends the transaction, committing its changes, if any. If the commit fails before its last
    // frame is written, the transaction is still in progress (Commit can be tried again, or
    // Rollback called); a later failure stops the store (PageStore::Publish).
    Status Commit();
    // Ends the transaction, forgetting its changes. True if there were any.
    bool Rollback();
    // Marks the current state of the transaction (starting one if none is in progress),
    // returning the savepoint's number: savepoints nest, the latest one having the highest.
    Result<std::size_t> Savepoint();
    // Undoes every change made since savepoint `number`, which stays; later ones are dropped.
    // True if anything was undone. A failure (an I/O error restoring a page) rolls the whole
    // transaction back.
    Result<bool> RollbackTo(std::size_t number);
    // Drops savepoint `number` and those after it, keeping the changes. (Both do nothing to a
    // savepoint a failed RollbackTo took with the whole transaction; RollbackTo says so.)
    void Release(std::size_t number);
    std::size_t SavepointCount() const noexcept { return savepoints_.size(); }
    // The same as Commit(), for code written before transactions.
    Status Flush() { return Commit(); }
    // Group commit (PageStore's): commits leave the log unsynced until PageStore::SyncLog, and
    // snapshots may see such commits. Only for a caller that holds back everything it read or
    // committed until then, as the server does with its answers.
    void SetDeferSyncs(bool on) noexcept { defer_syncs_ = on; }

    // ----- Other connections' commits -----------------------------------------------------
    // This transaction changes the catalog: its commit raises the header's schema counter, which
    // tells other connections to load theirs again.
    void NoteCatalogChange() noexcept { catalog_changed_ = true; }
    std::uint64_t SchemaCounter() const noexcept { return header_.schema_counter; }
    // The pages other connections' commits changed since the last call (which Begin found when
    // it said so), or nothing when that isn't known (the whole cache was dropped instead).
    std::optional<std::vector<PageId>> TakeChangedPages();

    // ----- Pages --------------------------------------------------------------------------
    // A new page of type `type`, zeroed after its header. Reuses a free page if there is one.
    Result<WriteGuard> Allocate(PageType type);
    // Puts a page on the free list. Nothing may hold a guard on it.
    Status Free(PageId id);

    // ----- Compacting, for VACUUM ---------------------------------------------------------
    // Until EndCompacting, Allocate takes the lowest-numbered free page, so that whatever is
    // written again moves towards the front of the file. EndCompacting gives back the free pages
    // at the end of the file (it shrinks at the next checkpoint) and writes the free list again,
    // lowest page first. Rolling back ends compacting too, with everything else since; a commit
    // while compacting is refused.
    Status BeginCompacting();
    Status EndCompacting();
    bool Compacting() const noexcept { return compacting_.has_value(); }

    // A page in the file. IDs come from pages, so a bad one means a damaged file: kCorruption.
    Result<ReadGuard> Read(PageId id);
    Result<WriteGuard> Write(PageId id);
    // The same, also checking that the page has type `expected`.
    Result<ReadGuard> Read(PageId id, PageType expected);
    Result<WriteGuard> Write(PageId id, PageType expected);

    // The header's root slots, which the layers above use to find their data. SetRoot is a
    // change, so only a writing transaction may call it.
    PageId Root(std::size_t slot) const noexcept;
    void SetRoot(std::size_t slot, PageId id) noexcept;

    BufferPool &Cache() noexcept { return pool_; }
    // Starts the transaction's snapshot now if it hasn't started: before threads that only read
    // share the pool, so none of them starts it.
    Status StartReading() { return EnsureReading(); }
    const FileHeader &Header() const noexcept { return header_; }
    const std::shared_ptr<PageStore> &Store() const noexcept { return store_; }

private:
    Pager(std::shared_ptr<PageStore> store, std::size_t cache_pages);
    static Result<std::unique_ptr<Pager>> Opened(std::shared_ptr<PageStore> store,
                                                 const PagerOptions &options);

    // PageIo, for the buffer pool: pages come from this transaction's frames or the snapshot,
    // and evicted changes become frames.
    Status ReadPage(PageId id, std::span<std::byte> out) override;
    Status WritePage(PageId id, std::span<std::byte> page) override;

    Status EnsureReading();
    Status EnsureWriting();
    Status ReadHeader();
    // Records how to undo a change about to be made to page `id`, if a savepoint needs it.
    Status NoteChange(PageId id, bool is_new);
    void EndTransaction();
    Status CheckPageId(PageId id) const;
    Status CheckType(PageId id, std::span<const std::byte> page, PageType expected) const;

    std::shared_ptr<PageStore> store_;
    BufferPool pool_;
    FileHeader header_;          // as this connection sees it, changes included
    FileHeader snapshot_header_; // as the snapshot has it
    bool header_changed_ = false;
    std::optional<Snapshot> snapshot_;
    std::uint64_t seen_version_ = 0; // the version the cache's clean pages and header show
    bool header_read_ = false;
    bool changed_unseen_ = false; // a transaction began by itself found new commits
    bool catalog_changed_ = false;
    std::vector<PageId> changed_pages_; // TakeChangedPages's
    bool changed_pages_known_ = true;
    bool defer_syncs_ = false;
    bool writing_ = false;

    // This transaction's pages in the log: the frame holding each one's current version (0 when
    // that is the snapshot's), and the newest frame written for it.
    struct LoggedPage
    {
        std::uint64_t current = 0;
        std::uint64_t newest = 0;
    };
    std::unordered_map<PageId, LoggedPage> logged_;
    // Set while Commit writes its last frame through the pool: that frame's commit mark.
    std::uint32_t commit_mark_ = 0;

    // The undo list for savepoints: for each page changed after a savepoint, how to get back its
    // state at that savepoint.
    struct Undo
    {
        PageId page;
        std::uint64_t current = 0;      // logged_[page].current then
        std::vector<std::byte> image;   // its bytes, if it was changed in the cache then
        std::size_t previous = kNoUndo; // this page's earlier entry
    };
    static constexpr std::size_t kNoUndo = static_cast<std::size_t>(-1);
    std::vector<Undo> undo_;
    std::unordered_map<PageId, std::size_t> last_undo_; // each page's latest entry
    struct SavepointState
    {
        std::size_t undo_size;
        FileHeader header;
        bool header_changed;
    };
    std::vector<SavepointState> savepoints_;

    // While compacting, the free pages: the free list in the file isn't kept until it ends.
    std::optional<std::set<std::uint32_t>> compacting_;
};

} // namespace mapsql
