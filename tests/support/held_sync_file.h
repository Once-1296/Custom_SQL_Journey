#pragma once

#include "storage/file.h"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>

namespace mapsql::test
{

// A file in memory whose syncs, once held, wait until the test lets them go: a slow disk, to
// see what goes on while a sync is in flight.
class HeldSyncFile final : public File
{
public:
    HeldSyncFile() : inner_(std::make_shared<MemoryFile::Bytes>()) {}

    Status ReadAt(std::uint64_t offset, std::span<std::byte> out) override
    {
        return inner_.ReadAt(offset, out);
    }
    Status WriteAt(std::uint64_t offset, std::span<const std::byte> data) override
    {
        return inner_.WriteAt(offset, data);
    }
    Result<std::uint64_t> Size() override { return inner_.Size(); }
    Status Truncate(std::uint64_t size) override { return inner_.Truncate(size); }
    Status Sync() override
    {
        std::unique_lock lock(mutex_);
        held_ = holding_;
        changed_.notify_all();
        changed_.wait(lock, [&] { return !holding_; });
        held_ = false;
        return Status::Ok();
    }

    void Hold()
    {
        const std::lock_guard lock(mutex_);
        holding_ = true;
    }
    // Returns once a sync waits.
    void WaitForASync()
    {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return held_; });
    }
    void Release()
    {
        const std::lock_guard lock(mutex_);
        holding_ = false;
        changed_.notify_all();
    }

private:
    MemoryFile inner_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool holding_ = false;
    bool held_ = false;
};

} // namespace mapsql::test
