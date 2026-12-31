#pragma once

// The committed pages of a database, shared by every connection to it: the database file, the
// write-ahead log (storage/wal.h), and which version of each page each snapshot sees. Each
// connection has a Pager (storage/pager.h) of its own over the store; docs/internals/storage.md
// describes the design ("The write-ahead log").
//
// A connection reads a snapshot: the version of the database a commit left, named by the number
// of that commit's last frame (0 for the database file as the store found it). One connection at
// a time writes. Its frames go to the log as it evicts changed pages and when it commits, and
// become visible to snapshots taken after Publish().
//
// Group commit: a commit published without its sync (Publish's `sync` false) is visible at once
// but may not survive a crash until SyncLog() syncs the log, once for every such commit. Whoever
// defers syncs must let nothing that saw such a commit leave the process before SyncLog succeeds
// (the server holds its answers until then: server/server.h). Everyone else is kept from seeing
// one early: a snapshot taken without deferring syncs the log first, as a checkpoint does.
// SyncLog syncs without the store's lock, so a writer can commit while it runs (the server
// executes the next requests meanwhile); Durable() says how far the syncs have reached.
//
// Thread-safe: every method takes the store's lock.

#include "common/status.h"
#include "storage/file.h"
#include "storage/page.h"
#include "storage/page_file.h"
#include "storage/wal.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mapsql
{

struct PageStoreOptions
{
    // A commit that leaves this many frames or more in the log starts a checkpoint.
    std::uint64_t checkpoint_frames = 1000;
};

// The state of the database one transaction reads.
struct Snapshot
{
    std::uint64_t version = 0;
};

class PageStore
{
public:
    // Starts a new database in `file`, which must be empty, with page 0 holding `header` (its
    // database ID made here), and its log in `wal`.
    static Result<std::shared_ptr<PageStore>> Create(std::unique_ptr<File> file,
                                                     std::unique_ptr<File> wal, FileHeader header,
                                                     const PageStoreOptions &options = {});
    // Opens the database in `file`, recovering the committed transactions its log holds, and
    // checks its file header.
    static Result<std::shared_ptr<PageStore>> Open(std::unique_ptr<File> file,
                                                   std::unique_ptr<File> wal,
                                                   const PageStoreOptions &options = {});
    // Opens the database file at `path` (creating it, with `page_size` pages, if it is missing or
    // empty) with its log at `path` + "-wal", locking the file against other processes: kBusy if
    // one has it. A second open of the same path in this process shares the first one's store.
    static Result<std::shared_ptr<PageStore>> OpenPath(const std::string &path,
                                                       std::uint32_t page_size,
                                                       const PageStoreOptions &options = {});

    // Copies everything into the database file and empties the log (deleting its file for
    // OpenPath's stores), ignoring errors.
    ~PageStore();
    PageStore(const PageStore &) = delete;
    PageStore &operator=(const PageStore &) = delete;

    std::uint32_t PageSize() const noexcept { return page_size_; }

    // ----- Reading ------------------------------------------------------------------------
    // A snapshot of the latest committed state, kept until EndRead. Unless `deferring` (the
    // caller holds back what it reads until SyncLog), commits not yet synced are synced first.
    Result<Snapshot> BeginRead(bool deferring = false);
    void EndRead(Snapshot snapshot);
    Status ReadPage(Snapshot snapshot, PageId id, std::span<std::byte> out);
    std::uint64_t Latest() const;
    // The pages the commits after version `from` up to `to` changed, or nullopt when the store no
    // longer remembers that far back (the caller then forgets every cached page).
    std::optional<std::vector<PageId>> ChangedPages(std::uint64_t from, std::uint64_t to) const;

    // ----- Writing ------------------------------------------------------------------------
    // Makes the caller, which reads `snapshot`, the one writer. kBusy if another connection is
    // writing, or if a commit came after the snapshot.
    Status BeginWrite(Snapshot snapshot);
    // Appends `page` to the log as page `id`, setting its checksum; `commit` marks a transaction's
    // last frame with the page count. Returns the frame's number. Only the writer calls these.
    Result<std::uint64_t> WriteFrame(PageId id, std::span<std::byte> page, std::uint32_t commit);
    // Reads a frame the writer wrote.
    Status ReadFrame(std::uint64_t frame, PageId id, std::span<std::byte> out);
    // Finishes a commit whose last frame (with its commit mark) has been written: syncs the log,
    // makes `pages` (each page and the frame holding its new version) visible to new snapshots,
    // ends the writing and the writer's `snapshot` (so a checkpoint can go past it), and may run
    // a checkpoint; returns the new version. A failure leaves it unknown whether the commit
    // reached the disk, so every later call fails until the store is opened again; the snapshot
    // ends either way. Without `sync`, the log isn't synced: see SyncLog.
    Result<std::uint64_t> Publish(Snapshot snapshot,
                                  std::span<const std::pair<PageId, std::uint64_t>> pages,
                                  bool sync = true);
    // Syncs the log if commits were published without their syncs since it last was: one sync
    // for all of them, made without the store's lock, so other threads go on reading, writing
    // and committing meanwhile (commits published during it may wait for the next). Returns the
    // version every commit up to which is now on the disk (Durable()). Fails if that sync, or any
    // since the last SyncLog (a checkpoint's, say), failed with such commits waiting: their fate
    // is unknown, and the store has stopped, as a failed Publish stops it.
    Result<std::uint64_t> SyncLog();
    bool HasUnsyncedCommits() const;
    // The version up to which every commit is on the disk: Latest() unless commits published
    // without their syncs wait for one.
    std::uint64_t Durable() const;
    // Ends the writing without committing: the frames written since BeginWrite are forgotten.
    void EndWrite();

    // ----- Checkpoints --------------------------------------------------------------------
    // Copies committed pages from the log into the database file, up to the oldest snapshot in
    // use, and empties the log if that was everything. Publish calls it once the log holds
    // options.checkpoint_frames frames.
    Status Checkpoint();
    // Frames in the log, committed or not, and the syncs of the log that commits have waited
    // for (for tests and diagnostics).
    std::uint64_t LogFrames() const;
    std::uint64_t LogSyncs() const;
    // The error that stopped the store, or Ok.
    Status Failure() const;

private:
    PageStore(std::unique_ptr<PageFile> file, std::unique_ptr<Wal> wal,
              const PageStoreOptions &options);

    // Everything below expects mutex_ held.
    std::uint64_t FrameNumber(std::uint64_t index) const noexcept { return base_ + index + 1; }
    std::uint64_t FrameIndex(std::uint64_t frame) const noexcept { return frame - base_ - 1; }
    // The frame holding page `id` at version `version`, or 0 for the database file's.
    std::uint64_t FrameAt(PageId id, std::uint64_t version) const;
    Status CheckpointLocked();
    // Syncs the log if commits up to version `through` aren't durable yet; a failure stops the
    // store.
    Status SyncLocked(std::uint64_t through);
    // A failed sync with commits of unknown fate: the store stops.
    Status SyncFailed(const Status &synced);
    void EndReadLocked(Snapshot snapshot);
    // Truncates `file` to `page_count` pages if it is longer.
    static Status ShrinkTo(PageFile &file, std::uint32_t page_count);
    Status RestartLog();
    void RememberCommit(std::uint64_t version, std::vector<PageId> pages);

    mutable std::mutex mutex_;
    std::unique_ptr<PageFile> file_;
    std::unique_ptr<Wal> wal_;
    PageStoreOptions options_;
    std::uint32_t page_size_;
    Status failure_;
    std::uint64_t durable_ = 0;  // commits up to this version are synced (see Durable)
    bool lost_unsynced_ = false; // a sync failed with commits waiting, since SyncLog
    std::uint64_t log_syncs_ = 0;

    // Frame numbers count from 1 and never repeat: the log's frame `index` is number
    // base_ + index + 1, and base_ grows each time the log starts over.
    std::uint64_t base_ = 0;
    std::uint64_t latest_ = 0;       // the version of the last commit
    std::uint64_t checkpointed_ = 0; // versions up to this one are in the database file
    // Each logged page's committed frames, oldest first.
    std::unordered_map<PageId, std::vector<std::uint64_t>> index_;
    // Version → snapshots open at it, in version order: a few, so a sorted vector, which keeps
    // its memory where a map would allocate a node for each read transaction.
    std::vector<std::pair<std::uint64_t, std::size_t>> readers_;
    bool writing_ = false;

    // The pages each recent commit changed, for ChangedPages and checkpoints.
    struct Commit
    {
        std::uint64_t version;
        std::vector<PageId> pages;
    };
    std::deque<Commit> commits_;
    std::size_t remembered_pages_ = 0;
    std::uint64_t forgotten_ = 0; // the newest commit no longer in commits_

    // For OpenPath's stores: the path that names this store in the process, and the log's file.
    std::string key_;
    std::string wal_path_;
};

} // namespace mapsql
