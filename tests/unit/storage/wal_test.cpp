#include "storage/wal.h"

#include "common/endian.h"
#include "support/fault_injecting_file.h"

#include <gtest/gtest.h>

#include <memory>
#include <vector>

namespace mapsql
{
namespace
{

using test::FaultInjectingFile;
using test::FileOperation;

constexpr std::uint32_t kPageSize = 1024;
constexpr std::uint32_t kDatabaseId = 7;

// A file over `bytes`, as a File. Not inlined: GCC 16 otherwise warns (-Warray-bounds) of a
// FaultInjectingFile call it imagines on the MemoryFile.
#if defined(__GNUC__)
#define WAL_TEST_NOINLINE __attribute__((noinline))
#else
#define WAL_TEST_NOINLINE
#endif
WAL_TEST_NOINLINE std::unique_ptr<File> MemoryOver(std::shared_ptr<MemoryFile::Bytes> bytes)
{
    return std::make_unique<MemoryFile>(std::move(bytes));
}

// A log over a file whose bytes outlive it, so another Wal can recover them.
struct Log
{
    std::shared_ptr<MemoryFile::Bytes> bytes = std::make_shared<MemoryFile::Bytes>();
    std::shared_ptr<FaultInjectingFile> file;
    FaultInjectingFile *faults = nullptr;

    std::unique_ptr<Wal> Open()
    {
        file = std::make_shared<FaultInjectingFile>(MemoryOver(bytes));
        faults = file.get();
        return std::make_unique<Wal>(std::make_unique<test::SharedFile>(file), kPageSize,
                                     kDatabaseId);
    }
};

// A page marked with `marker`, its checksum set as Append expects.
std::vector<std::byte> Page(PageId id, std::uint8_t marker)
{
    std::vector<std::byte> page(kPageSize);
    page[100] = static_cast<std::byte>(marker);
    StoreLe(page.data(), ComputePageChecksum(id, page));
    return page;
}

std::vector<std::uint64_t> PagesRecovered(Log &log)
{
    const std::unique_ptr<Wal> wal = log.Open();
    Result<Wal::Recovered> recovered = wal->Recover();
    EXPECT_TRUE(recovered.IsOk()) << recovered.GetStatus();
    std::vector<std::uint64_t> pages;
    for (const Wal::Frame &frame : recovered.IsOk() ? recovered->frames : std::vector<Wal::Frame>{})
    {
        pages.push_back(frame.page.Value());
    }
    return pages;
}

TEST(WalTest, FramesWaitInMemoryUntilTheirCommitFrame)
{
    Log log;
    const std::unique_ptr<Wal> wal = log.Open();
    wal->Restart();
    ASSERT_TRUE(wal->Append(PageId(1), Page(PageId(1), 1), 0).IsOk());
    ASSERT_TRUE(wal->Append(PageId(2), Page(PageId(2), 2), 0).IsOk());
    const std::uint64_t written = log.faults->OperationCount(FileOperation::kWrite);
    std::vector<std::byte> out(kPageSize);
    ASSERT_TRUE(wal->Read(1, PageId(2), out).IsOk());
    EXPECT_EQ(out[100], std::byte{2});
    ASSERT_TRUE(wal->Append(PageId(3), Page(PageId(3), 3), 4).IsOk());
    // The two waiting frames and the commit frame, in one write.
    EXPECT_EQ(log.faults->OperationCount(FileOperation::kWrite) - written, 1u);
    EXPECT_EQ(PagesRecovered(log), (std::vector<std::uint64_t>{1, 2, 3}));
}

TEST(WalTest, SyncingWritesTheFramesStillWaiting)
{
    Log log;
    const std::unique_ptr<Wal> wal = log.Open();
    wal->Restart();
    ASSERT_TRUE(wal->Append(PageId(1), Page(PageId(1), 1), 0).IsOk());
    ASSERT_TRUE(wal->Sync().IsOk());
    EXPECT_EQ(log.bytes->size(), kWalHeaderSize + kWalFrameHeaderSize + kPageSize);
}

TEST(WalTest, AFrameWhoseBatchFailsToBeWrittenCanBeAppendedAgain)
{
    Log log;
    const std::unique_ptr<Wal> wal = log.Open();
    wal->Restart();
    for (std::uint32_t id = 1; id < Wal::kMaxWaitingFrames; ++id)
    {
        ASSERT_TRUE(wal->Append(PageId(id), Page(PageId(id), 1), 0).IsOk());
    }
    // The last frame of a full batch writes the batch, and that fails.
    log.faults->FailOperations(FileOperation::kWrite, 0, 1);
    const PageId last(static_cast<std::uint32_t>(Wal::kMaxWaitingFrames));
    EXPECT_EQ(wal->Append(last, Page(last, 1), 0).GetStatus().Code(), ErrorCode::kIoError);
    EXPECT_EQ(wal->End(), Wal::kMaxWaitingFrames - 1);
    Result<std::uint64_t> again = wal->Append(last, Page(last, 1), 0);
    ASSERT_TRUE(again.IsOk()) << again.GetStatus();
    EXPECT_EQ(*again, Wal::kMaxWaitingFrames - 1);
    ASSERT_TRUE(wal->Append(PageId(100), Page(PageId(100), 1), 101).IsOk());
    EXPECT_EQ(PagesRecovered(log).size(), Wal::kMaxWaitingFrames + 1);
}

} // namespace
} // namespace mapsql
