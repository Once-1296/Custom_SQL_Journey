#pragma once

// A hash index in the pager's pages: a multimap from byte strings (encoded keys, index/key.h) to
// 64-bit values (row IDs), found by equality only. It uses linear hashing (Litwin, 1980): the
// buckets grow one at a time, so the index never stops to rehash everything.
//
// With 2^level + split buckets, a key whose hash is h lives in bucket h mod 2^level, or, if that
// bucket has already been split this round (it is below `split`), in h mod 2^(level + 1). Each
// time an insert has to chain an overflow page to a bucket, the bucket at `split` is split: its
// entries are shared between it and a new bucket 2^level + split, and `split` moves on; when every
// bucket of the round is split, `level` goes up.
//
// The directory (root page, then a chain of more directory pages) holds the level, the split
// pointer, the entry count, the hash seed and the bucket pages' numbers:
//
//     offset  size  field (root page only, from 16 to 39)
//         16     4  level
//         20     4  split
//         24     8  entries
//         32     8  seed: a random number mixed into every hash, so keys can't be chosen to collide
//         40     4  the next directory page, or none (every directory page)
//         44     4  how many bucket numbers this page holds
//         48     …  bucket page numbers, 4 bytes each
//
// A bucket is a chain of pages, each with
//
//     offset  size  field
//         16     2  entry count
//         18     4  the next page of the bucket, or none
//         24     …  entries: hash (8), key length (2), key, value (8)
//
// Deleting entries never merges buckets (an index made smaller stays at its size), but an
// overflow page left empty is freed.

#include "common/status.h"
#include "storage/pager.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mapsql
{

class HashIndex
{
public:
    // The longest key: as for B+trees, an eighth of a page less the entry's overhead.
    static constexpr std::size_t MaxKeySize(std::uint32_t page_size) noexcept
    {
        return (page_size - kBucketHeader) / 8 - kEntryOverhead;
    }

    static Result<HashIndex> Create(Pager &pager);
    static Result<HashIndex> Open(Pager &pager, PageId root);

    PageId Root() const noexcept { return root_; }
    std::uint64_t Size() const noexcept { return entries_; }

    // Adds the pair: false, changing nothing, if it is there already. kInvalidArgument for a key
    // longer than MaxKeySize.
    Result<bool> Insert(std::string_view key, std::uint64_t value);
    // Removes the pair: false if it wasn't there.
    Result<bool> Erase(std::string_view key, std::uint64_t value);
    // Every value stored with `key`, in no particular order.
    Result<std::vector<std::uint64_t>> Find(std::string_view key);

    // Every entry gone and the buckets back to one; every page but the root freed.
    Status Clear();
    // Every page freed, the root too.
    Status Drop();

    // For tests: checks that every entry is in the bucket its hash names and the count is
    // right; kCorruption if not. Also says how many buckets there are.
    Result<std::uint32_t> Check();

private:
    static constexpr std::size_t kBucketHeader = 24;
    static constexpr std::size_t kEntryOverhead = 8 + 2 + 8;
    static constexpr std::size_t kDirectoryHeader = 48;

    struct Entry
    {
        std::uint64_t hash = 0;
        std::string key;
        std::uint64_t value = 0;
    };
    // One page of a bucket: its entries and the next page.
    struct BucketPage
    {
        std::vector<Entry> entries;
        PageId next;
    };

    HashIndex(Pager &pager, PageId root) noexcept : pager_(&pager), root_(root) {}

    std::uint64_t Hash(std::string_view key) const noexcept;
    std::uint32_t BucketOf(std::uint64_t hash) const noexcept;
    std::size_t Usable() const noexcept;
    static std::size_t Bytes(const BucketPage &page) noexcept;

    Result<BucketPage> ReadBucket(PageId page);
    Status WriteBucket(PageId page, const BucketPage &bucket);
    Result<std::vector<std::pair<PageId, BucketPage>>> ReadChain(PageId first);
    // Writes `entries` as the chain starting at `first`, reusing its pages and freeing those
    // left over (or allocating more).
    Status RewriteChain(PageId first, std::vector<Entry> entries);
    Status Split();
    Status SaveHeader();
    Status SaveDirectoryPage(std::size_t page);
    // Writes the header and the directory: every page, or just the last (and a new one's link).
    Status SaveDirectory(bool every_page);

    Pager *pager_;
    PageId root_;
    std::uint32_t level_ = 0;
    std::uint32_t split_ = 0;
    std::uint64_t entries_ = 0;
    std::uint64_t seed_ = 0;
    std::vector<PageId> buckets_;
    std::vector<PageId> directory_; // the directory's pages after the root
};

} // namespace mapsql
