#pragma once

#include "storage/file.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <utility>
#include <vector>

namespace mapsql::test
{

enum class FileOperation : std::uint8_t
{
    kRead,
    kWrite,
    kSize,
    kTruncate,
    kSync,
};

// Wraps a File to make chosen operations fail and to simulate crashes, for testing how MapSQL
// handles I/O errors and (from Part 9) how it recovers.
//
// The crash model works in 512-byte sectors: a disk writes a sector completely or not at all.
// Every sector changed since the last successful Sync() is "volatile"; SimulateCrash() decides,
// sector by sector, whether the change reached the disk.
class FaultInjectingFile final : public File
{
public:
    static constexpr std::uint64_t kForever = std::numeric_limits<std::uint64_t>::max();
    static constexpr std::uint64_t kSectorSize = 512;

    explicit FaultInjectingFile(std::unique_ptr<File> inner) : inner_(std::move(inner))
    {
        durable_size_ = inner_->Size().ValueOr(0);
    }

    // The next `skip` operations of kind `op` succeed, then `count` of them fail with kIoError.
    void FailOperations(FileOperation op, std::uint64_t skip, std::uint64_t count = kForever)
    {
        faults_[Index(op)] = {skip, count};
    }
    void ClearFaults()
    {
        faults_ = {};
        crash_after_ = kForever;
    }
    // Every operation fails from now on: the machine has lost power. Destroying a database
    // then changes nothing in the file, as a crash wouldn't; SimulateCrash() comes next.
    void FailEverything()
    {
        for (std::size_t op = 0; op < faults_.size(); ++op)
        {
            faults_[op] = {0, kForever};
        }
    }
    // After `operations` more operations of any kind succeed, every one fails (a crash at that
    // point: see FailEverything). Several files can share one countdown, so the crash point
    // counts the operations on all of them.
    void CrashAfter(std::shared_ptr<std::uint64_t> operations)
    {
        countdown_ = std::move(operations);
        crash_after_ = 0;
    }

    // Operations of kind `op` attempted so far, failed ones included.
    std::uint64_t OperationCount(FileOperation op) const { return counts_[Index(op)]; }
    std::uint64_t FailureCount() const { return failures_; }

    // Simulates a power failure and restart. Without `rng`, every change since the last Sync() is
    // lost. With it, each changed sector independently keeps or loses its change, and so does the
    // file's size.
    Status SimulateCrash(std::mt19937_64 *rng = nullptr)
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t current_size, inner_->Size());
        std::bernoulli_distribution coin(0.5);
        const auto lose = [&] { return rng == nullptr || coin(*rng); };
        const std::uint64_t final_size = lose() ? durable_size_ : current_size;
        const std::uint64_t extent = std::max(current_size, durable_size_);
        for (const auto &[sector, durable] : durable_)
        {
            if (!lose())
            {
                continue;
            }
            // Put back what the sector held; bytes past its old end read as zeros.
            const std::uint64_t start = sector * kSectorSize;
            std::vector<std::byte> bytes = durable;
            const std::uint64_t end = std::min(start + kSectorSize, extent);
            if (end > start + bytes.size())
            {
                bytes.resize(static_cast<std::size_t>(end - start), std::byte{0});
            }
            if (!bytes.empty())
            {
                MAPSQL_RETURN_IF_ERROR(inner_->WriteAt(start, bytes));
            }
        }
        MAPSQL_RETURN_IF_ERROR(inner_->Truncate(final_size));
        durable_.clear();
        durable_size_ = final_size;
        return Status::Ok();
    }

    Status ReadAt(std::uint64_t offset, std::span<std::byte> out) override
    {
        MAPSQL_RETURN_IF_ERROR(Attempt(FileOperation::kRead));
        return inner_->ReadAt(offset, out);
    }

    Status WriteAt(std::uint64_t offset, std::span<const std::byte> data) override
    {
        MAPSQL_RETURN_IF_ERROR(Attempt(FileOperation::kWrite));
        if (!data.empty())
        {
            MAPSQL_RETURN_IF_ERROR(SaveDurable(offset, offset + data.size()));
        }
        return inner_->WriteAt(offset, data);
    }

    Result<std::uint64_t> Size() override
    {
        MAPSQL_RETURN_IF_ERROR(Attempt(FileOperation::kSize));
        return inner_->Size();
    }

    Status Truncate(std::uint64_t size) override
    {
        MAPSQL_RETURN_IF_ERROR(Attempt(FileOperation::kTruncate));
        MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t current, inner_->Size());
        if (size < current)
        {
            MAPSQL_RETURN_IF_ERROR(SaveDurable(size, current));
        }
        return inner_->Truncate(size);
    }

    Result<bool> TryLock() override { return inner_->TryLock(); }

    Status Sync() override
    {
        MAPSQL_RETURN_IF_ERROR(Attempt(FileOperation::kSync));
        MAPSQL_RETURN_IF_ERROR(inner_->Sync());
        durable_.clear();
        MAPSQL_ASSIGN_OR_RETURN(durable_size_, inner_->Size());
        return Status::Ok();
    }

private:
    struct Fault
    {
        std::uint64_t skip = 0;
        std::uint64_t count = 0;
    };

    static std::size_t Index(FileOperation op) { return static_cast<std::size_t>(op); }

    Status Attempt(FileOperation op)
    {
        ++counts_[Index(op)];
        if (crash_after_ == 0 && countdown_ != nullptr)
        {
            if (*countdown_ == 0)
            {
                ++failures_;
                return Status(ErrorCode::kIoError, "injected crash");
            }
            --*countdown_;
        }
        Fault &fault = faults_[Index(op)];
        if (fault.skip > 0)
        {
            --fault.skip;
            return Status::Ok();
        }
        if (fault.count > 0)
        {
            if (fault.count != kForever)
            {
                --fault.count;
            }
            ++failures_;
            return Status(ErrorCode::kIoError, "injected I/O fault");
        }
        return Status::Ok();
    }

    // Remembers what the sectors overlapping [begin, end) held at the last Sync(), before they
    // change. A sector first changed since then still holds exactly that.
    Status SaveDurable(std::uint64_t begin, std::uint64_t end)
    {
        MAPSQL_ASSIGN_OR_RETURN(const std::uint64_t current, inner_->Size());
        for (std::uint64_t sector = begin / kSectorSize; sector * kSectorSize < end; ++sector)
        {
            if (durable_.contains(sector))
            {
                continue;
            }
            const std::uint64_t start = sector * kSectorSize;
            const std::uint64_t stop = std::min({start + kSectorSize, durable_size_, current});
            std::vector<std::byte> bytes(stop > start ? static_cast<std::size_t>(stop - start) : 0);
            if (!bytes.empty())
            {
                MAPSQL_RETURN_IF_ERROR(inner_->ReadAt(start, bytes));
            }
            durable_.emplace(sector, std::move(bytes));
        }
        return Status::Ok();
    }

    std::unique_ptr<File> inner_;
    std::array<Fault, 5> faults_{};
    std::array<std::uint64_t, 5> counts_{};
    std::uint64_t failures_ = 0;
    std::uint64_t crash_after_ = kForever; // 0 while a countdown runs
    std::shared_ptr<std::uint64_t> countdown_;
    std::map<std::uint64_t, std::vector<std::byte>> durable_;
    std::uint64_t durable_size_ = 0;
};

// A File that forwards to one the test keeps, so the test can still reach it (to simulate a
// crash, say) after the database that used it is gone, as a disk outlives a process.
class SharedFile final : public File
{
public:
    explicit SharedFile(std::shared_ptr<File> target) : target_(std::move(target)) {}

    Status ReadAt(std::uint64_t offset, std::span<std::byte> out) override
    {
        return target_->ReadAt(offset, out);
    }
    Status WriteAt(std::uint64_t offset, std::span<const std::byte> data) override
    {
        return target_->WriteAt(offset, data);
    }
    Result<std::uint64_t> Size() override { return target_->Size(); }
    Status Truncate(std::uint64_t size) override { return target_->Truncate(size); }
    Status Sync() override { return target_->Sync(); }
    Result<bool> TryLock() override { return target_->TryLock(); }

private:
    std::shared_ptr<File> target_;
};

} // namespace mapsql::test
