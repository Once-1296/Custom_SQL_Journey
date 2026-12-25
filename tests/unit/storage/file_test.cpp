#include "storage/file.h"

#include "support/bytes.h"
#include "support/fault_injecting_file.h"
#include "support/random.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <random>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

using test::Bytes;
using test::FaultInjectingFile;
using test::FileOperation;
using test::Text;

std::string ReadAll(File &file)
{
    const std::uint64_t size = file.Size().ValueOr(0);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    EXPECT_TRUE(file.ReadAt(0, bytes).IsOk());
    return std::string(Text(bytes));
}

TEST(MemoryFileTest, WritingPastTheEndFillsTheGapWithZeros)
{
    MemoryFile file;
    ASSERT_TRUE(file.WriteAt(3, Bytes("ab")).IsOk());
    EXPECT_EQ(file.Size().ValueOr(0), 5u);
    EXPECT_EQ(ReadAll(file), std::string("\0\0\0ab", 5));
}

TEST(MemoryFileTest, ReadingPastTheEndIsAnError)
{
    MemoryFile file;
    ASSERT_TRUE(file.WriteAt(0, Bytes("abc")).IsOk());
    std::vector<std::byte> out(2);
    EXPECT_TRUE(file.ReadAt(1, out).IsOk());
    EXPECT_EQ(file.ReadAt(2, out).Code(), ErrorCode::kIoError);
    EXPECT_EQ(file.ReadAt(10, out).Code(), ErrorCode::kIoError);
}

TEST(MemoryFileTest, TruncateShrinksAndGrows)
{
    MemoryFile file;
    ASSERT_TRUE(file.WriteAt(0, Bytes("abcdef")).IsOk());
    ASSERT_TRUE(file.Truncate(2).IsOk());
    EXPECT_EQ(ReadAll(file), "ab");
    ASSERT_TRUE(file.Truncate(4).IsOk());
    EXPECT_EQ(ReadAll(file), std::string("ab\0\0", 4));
}

TEST(MemoryFileTest, FilesCanShareTheirBytes)
{
    MemoryFile first;
    ASSERT_TRUE(first.WriteAt(0, Bytes("shared")).IsOk());
    MemoryFile second(first.SharedBytes());
    EXPECT_EQ(ReadAll(second), "shared");
}

class OsFileTest : public testing::Test
{
protected:
    void SetUp() override
    {
        const std::uint64_t unique = std::random_device{}();
        path_ = (std::filesystem::temp_directory_path() /
                 ("mapsql_os_file_test_" + std::to_string(unique)))
                    .string();
    }
    void TearDown() override { std::filesystem::remove(path_); }

    std::string path_;
};

TEST_F(OsFileTest, WritesReadBackAndSurviveReopening)
{
    {
        Result<std::unique_ptr<File>> file = OpenOsFile(path_, OpenMode::kCreateNew);
        ASSERT_TRUE(file.IsOk()) << file.GetStatus();
        ASSERT_TRUE((*file)->WriteAt(0, Bytes("hello")).IsOk());
        ASSERT_TRUE((*file)->WriteAt(8, Bytes("world")).IsOk());
        ASSERT_TRUE((*file)->Sync().IsOk());
        EXPECT_EQ((*file)->Size().ValueOr(0), 13u);
    }
    Result<std::unique_ptr<File>> file = OpenOsFile(path_, OpenMode::kOpenExisting);
    ASSERT_TRUE(file.IsOk()) << file.GetStatus();
    EXPECT_EQ(ReadAll(**file), std::string("hello\0\0\0world", 13));
    std::vector<std::byte> out(4);
    EXPECT_EQ((*file)->ReadAt(11, out).Code(), ErrorCode::kIoError);
    ASSERT_TRUE((*file)->Truncate(4).IsOk());
    EXPECT_EQ(ReadAll(**file), "hell");
}

TEST_F(OsFileTest, OpenModesCheckWhetherTheFileExists)
{
    EXPECT_EQ(OpenOsFile(path_, OpenMode::kOpenExisting).GetStatus().Code(), ErrorCode::kNotFound);
    ASSERT_TRUE(OpenOsFile(path_, OpenMode::kOpenOrCreate).IsOk());
    EXPECT_EQ(OpenOsFile(path_, OpenMode::kCreateNew).GetStatus().Code(),
              ErrorCode::kAlreadyExists);
    EXPECT_TRUE(OpenOsFile(path_, OpenMode::kOpenOrCreate).IsOk());
}

#ifndef _WIN32
// A database holds password keys, so a new file is its owner's alone, whatever the umask allows.
TEST_F(OsFileTest, ANewFileIsReadableByItsOwnerOnly)
{
    ASSERT_TRUE(OpenOsFile(path_, OpenMode::kCreateNew).IsOk());
    const std::filesystem::perms perms = std::filesystem::status(path_).permissions();
    EXPECT_EQ(perms & std::filesystem::perms::all,
              std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    EXPECT_FALSE(OthersCanReachFile(path_).Value());
}

TEST_F(OsFileTest, AFileOthersCanReadIsNoticed)
{
    ASSERT_TRUE(OpenOsFile(path_, OpenMode::kCreateNew).IsOk());
    std::filesystem::permissions(
        path_, std::filesystem::perms::group_read | std::filesystem::perms::others_read,
        std::filesystem::perm_options::add);
    EXPECT_TRUE(OthersCanReachFile(path_).Value());
    EXPECT_EQ(OthersCanReachFile(path_ + ".missing").GetStatus().Code(), ErrorCode::kNotFound);
}
#endif

TEST_F(OsFileTest, RemoveDeletesTheFile)
{
    ASSERT_TRUE(OpenOsFile(path_, OpenMode::kCreateNew).IsOk());
    EXPECT_TRUE(RemoveOsFile(path_).IsOk());
    EXPECT_FALSE(std::filesystem::exists(path_));
    EXPECT_EQ(RemoveOsFile(path_).Code(), ErrorCode::kNotFound);
}

TEST(OsFileErrorTest, AnEmptyNameIsInvalid)
{
    EXPECT_EQ(OpenOsFile("", OpenMode::kOpenOrCreate).GetStatus().Code(),
              ErrorCode::kInvalidArgument);
}

TEST(FaultInjectingFileTest, FailsTheChosenOperations)
{
    FaultInjectingFile file(std::make_unique<MemoryFile>());
    file.FailOperations(FileOperation::kWrite, 1, 2);
    EXPECT_TRUE(file.WriteAt(0, Bytes("a")).IsOk());
    EXPECT_EQ(file.WriteAt(0, Bytes("b")).Code(), ErrorCode::kIoError);
    EXPECT_EQ(file.WriteAt(0, Bytes("c")).Code(), ErrorCode::kIoError);
    EXPECT_TRUE(file.WriteAt(1, Bytes("d")).IsOk());
    EXPECT_EQ(ReadAll(file), "ad"); // failed writes changed nothing
    EXPECT_EQ(file.OperationCount(FileOperation::kWrite), 4u);
    EXPECT_EQ(file.FailureCount(), 2u);
    file.FailOperations(FileOperation::kSync, 0);
    EXPECT_EQ(file.Sync().Code(), ErrorCode::kIoError);
    EXPECT_EQ(file.Sync().Code(), ErrorCode::kIoError);
    file.ClearFaults();
    EXPECT_TRUE(file.Sync().IsOk());
}

TEST(FaultInjectingFileTest, ACrashLosesWhatWasntSynced)
{
    auto bytes = std::make_shared<MemoryFile::Bytes>();
    FaultInjectingFile file(std::make_unique<MemoryFile>(bytes));
    ASSERT_TRUE(file.WriteAt(0, Bytes("durable")).IsOk());
    ASSERT_TRUE(file.Sync().IsOk());
    ASSERT_TRUE(file.WriteAt(0, Bytes("DU")).IsOk());
    ASSERT_TRUE(file.WriteAt(1000, Bytes("appended")).IsOk());
    ASSERT_TRUE(file.SimulateCrash().IsOk());
    EXPECT_EQ(ReadAll(file), "durable");
}

TEST(FaultInjectingFileTest, ATruncateIsLostToo)
{
    FaultInjectingFile file(std::make_unique<MemoryFile>());
    ASSERT_TRUE(file.WriteAt(0, Bytes(std::string(1500, 'x'))).IsOk());
    ASSERT_TRUE(file.Sync().IsOk());
    ASSERT_TRUE(file.Truncate(10).IsOk());
    ASSERT_TRUE(file.SimulateCrash().IsOk());
    EXPECT_EQ(ReadAll(file), std::string(1500, 'x'));
}

TEST(FaultInjectingFileTest, ARandomCrashKeepsOrLosesWholeSectors)
{
    const std::uint64_t seed = test::TestSeed();
    SCOPED_TRACE(test::DescribeSeed(seed));
    std::mt19937_64 rng(seed);
    for (int round = 0; round < 50; ++round)
    {
        FaultInjectingFile file(std::make_unique<MemoryFile>());
        const std::string old_data(4 * 512, 'o');
        ASSERT_TRUE(file.WriteAt(0, Bytes(old_data)).IsOk());
        ASSERT_TRUE(file.Sync().IsOk());
        const std::string new_data(4 * 512, 'n');
        ASSERT_TRUE(file.WriteAt(0, Bytes(new_data)).IsOk());
        ASSERT_TRUE(file.SimulateCrash(&rng).IsOk());
        const std::string after = ReadAll(file);
        ASSERT_EQ(after.size(), old_data.size());
        for (std::size_t sector = 0; sector < 4; ++sector)
        {
            const std::string piece = after.substr(sector * 512, 512);
            EXPECT_TRUE(piece == std::string(512, 'o') || piece == std::string(512, 'n'));
        }
    }
}

} // namespace
} // namespace mapsql
