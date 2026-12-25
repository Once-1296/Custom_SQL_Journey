#include "index/hash_index.h"

#include "common/crypto.h"
#include "common/endian.h"
#include "storage/page.h"

#include <algorithm>
#include <cstring>

namespace mapsql
{
namespace
{

constexpr std::size_t kHashLevelOffset = 16;
constexpr std::size_t kHashSplitOffset = 20;
constexpr std::size_t kHashEntriesOffset = 24;
constexpr std::size_t kHashSeedOffset = 32;
constexpr std::size_t kHashNextOffset = 40;
constexpr std::size_t kHashIdCountOffset = 44;
constexpr std::size_t kBucketEntryCountOffset = 16;
constexpr std::size_t kBucketNextOffset = 18;
constexpr std::uint32_t kMaxHashLevel = 31;

Status HashDamaged(const std::string &what)
{
    return DamagedFile("a hash index " + what);
}

// The finalizer of SplitMix64: spreads every input bit over the output.
std::uint64_t MixBits(std::uint64_t x) noexcept
{
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9;
    x ^= x >> 27;
    x *= 0x94d049bb133111eb;
    x ^= x >> 31;
    return x;
}

} // namespace

std::size_t HashIndex::Usable() const noexcept
{
    return pager_->PageSize() - kBucketHeader;
}

std::size_t HashIndex::Bytes(const BucketPage &page) noexcept
{
    std::size_t bytes = 0;
    for (const Entry &entry : page.entries)
    {
        bytes += kEntryOverhead + entry.key.size();
    }
    return bytes;
}

std::uint64_t HashIndex::Hash(std::string_view key) const noexcept
{
    // FNV-1a, started from the seed, then mixed.
    std::uint64_t hash = 0xcbf29ce484222325 ^ seed_;
    for (const char c : key)
    {
        hash ^= static_cast<unsigned char>(c);
        hash *= 0x100000001b3;
    }
    return MixBits(hash ^ key.size());
}

std::uint32_t HashIndex::BucketOf(std::uint64_t hash) const noexcept
{
    const std::uint64_t round = std::uint64_t{1} << level_;
    std::uint64_t bucket = hash % round;
    if (bucket < split_)
    {
        bucket = hash % (round * 2);
    }
    return static_cast<std::uint32_t>(bucket);
}

Result<HashIndex> HashIndex::Create(Pager &pager)
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard root, pager.Allocate(PageType::kHashDirectory));
    HashIndex index(pager, root.Id());
    root.Release();
    std::uint8_t seed[8];
    MAPSQL_RETURN_IF_ERROR(RandomBytes(seed));
    for (const std::uint8_t byte : seed)
    {
        index.seed_ = (index.seed_ << 8) | byte;
    }
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard bucket, pager.Allocate(PageType::kHashBucket));
    const PageId first = bucket.Id();
    bucket.Release();
    MAPSQL_RETURN_IF_ERROR(index.WriteBucket(first, BucketPage{}));
    index.buckets_ = {first};
    MAPSQL_RETURN_IF_ERROR(index.SaveDirectory(true));
    return index;
}

Result<HashIndex> HashIndex::Open(Pager &pager, PageId root)
{
    HashIndex index(pager, root);
    PageId page = root;
    for (std::uint32_t pages = 0; page.IsValid(); ++pages)
    {
        if (pages > pager.PageCount())
        {
            return HashDamaged("directory loops");
        }
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager.Read(page, PageType::kHashDirectory));
        const std::byte *data = guard.Data().data();
        if (page == root)
        {
            index.level_ = LoadLe<std::uint32_t>(data + kHashLevelOffset);
            index.split_ = LoadLe<std::uint32_t>(data + kHashSplitOffset);
            index.entries_ = LoadLe<std::uint64_t>(data + kHashEntriesOffset);
            index.seed_ = LoadLe<std::uint64_t>(data + kHashSeedOffset);
        }
        else
        {
            index.directory_.push_back(page);
        }
        const std::uint32_t count = LoadLe<std::uint32_t>(data + kHashIdCountOffset);
        if (kDirectoryHeader + 4 * std::size_t{count} > pager.PageSize())
        {
            return HashDamaged("directory page holds too many buckets");
        }
        for (std::uint32_t i = 0; i < count; ++i)
        {
            index.buckets_.push_back(LoadPageId(data + kDirectoryHeader + 4 * i));
        }
        page = LoadPageId(data + kHashNextOffset);
    }
    if (index.level_ > kMaxHashLevel || index.split_ >= (std::uint64_t{1} << index.level_) ||
        index.buckets_.size() != (std::uint64_t{1} << index.level_) + index.split_)
    {
        return HashDamaged("directory doesn't match its level and split");
    }
    return index;
}

Status HashIndex::SaveHeader()
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pager_->Write(root_, PageType::kHashDirectory));
    std::byte *data = guard.Data().data();
    StoreLe(data + kHashLevelOffset, level_);
    StoreLe(data + kHashSplitOffset, split_);
    StoreLe(data + kHashEntriesOffset, entries_);
    StoreLe(data + kHashSeedOffset, seed_);
    return Status::Ok();
}

Status HashIndex::SaveDirectoryPage(std::size_t p)
{
    const std::size_t per_page = (pager_->PageSize() - kDirectoryHeader) / 4;
    const std::size_t pages = (buckets_.size() + per_page - 1) / per_page;
    const PageId page = p == 0 ? root_ : directory_[p - 1];
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pager_->Write(page, PageType::kHashDirectory));
    std::byte *data = guard.Data().data();
    StorePageId(data + kHashNextOffset, p + 1 < pages ? directory_[p] : PageId());
    const std::size_t first = p * per_page;
    const std::size_t count = std::min(per_page, buckets_.size() - first);
    StoreLe(data + kHashIdCountOffset, static_cast<std::uint32_t>(count));
    for (std::size_t i = 0; i < count; ++i)
    {
        StorePageId(data + kDirectoryHeader + 4 * i, buckets_[first + i]);
    }
    return Status::Ok();
}

Status HashIndex::SaveDirectory(bool every_page)
{
    // Usually only the last bucket number is new, so only its page (and, if that page is new,
    // the one that links to it) needs writing.
    const std::size_t per_page = (pager_->PageSize() - kDirectoryHeader) / 4;
    const std::size_t pages = (buckets_.size() + per_page - 1) / per_page;
    bool added = false;
    while (directory_.size() + 1 < pages)
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard more, pager_->Allocate(PageType::kHashDirectory));
        directory_.push_back(more.Id());
        added = true;
    }
    MAPSQL_RETURN_IF_ERROR(SaveHeader());
    for (std::size_t p = every_page ? 0 : pages - (added && pages > 1 ? 2 : 1); p < pages; ++p)
    {
        MAPSQL_RETURN_IF_ERROR(SaveDirectoryPage(p));
    }
    return Status::Ok();
}

Result<HashIndex::BucketPage> HashIndex::ReadBucket(PageId page)
{
    MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager_->Read(page, PageType::kHashBucket));
    const std::span<const std::byte> data = guard.Data();
    BucketPage bucket;
    const std::size_t count = LoadLe<std::uint16_t>(data.data() + kBucketEntryCountOffset);
    bucket.next = LoadPageId(data.data() + kBucketNextOffset);
    std::size_t at = kBucketHeader;
    for (std::size_t i = 0; i < count; ++i)
    {
        if (at + 10 > data.size())
        {
            return HashDamaged("bucket runs past its page");
        }
        Entry entry;
        entry.hash = LoadLe<std::uint64_t>(data.data() + at);
        const std::size_t length = LoadLe<std::uint16_t>(data.data() + at + 8);
        at += 10;
        if (at + length + 8 > data.size())
        {
            return HashDamaged("bucket runs past its page");
        }
        entry.key.assign(reinterpret_cast<const char *>(data.data() + at), length);
        at += length;
        entry.value = LoadLe<std::uint64_t>(data.data() + at);
        at += 8;
        bucket.entries.push_back(std::move(entry));
    }
    return bucket;
}

Status HashIndex::WriteBucket(PageId page, const BucketPage &bucket)
{
    if (Bytes(bucket) > Usable())
    {
        return Status(ErrorCode::kInternal, "a hash bucket doesn't fit its page");
    }
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pager_->Write(page, PageType::kHashBucket));
    const std::span<std::byte> data = guard.Data();
    StoreLe(data.data() + kBucketEntryCountOffset,
            static_cast<std::uint16_t>(bucket.entries.size()));
    StorePageId(data.data() + kBucketNextOffset, bucket.next);
    std::fill(data.begin() + kBucketNextOffset + 4, data.end(), std::byte{0});
    std::size_t at = kBucketHeader;
    for (const Entry &entry : bucket.entries)
    {
        StoreLe(data.data() + at, entry.hash);
        StoreLe(data.data() + at + 8, static_cast<std::uint16_t>(entry.key.size()));
        at += 10;
        std::memcpy(data.data() + at, entry.key.data(), entry.key.size());
        at += entry.key.size();
        StoreLe(data.data() + at, entry.value);
        at += 8;
    }
    return Status::Ok();
}

Result<std::vector<std::pair<PageId, HashIndex::BucketPage>>> HashIndex::ReadChain(PageId first)
{
    std::vector<std::pair<PageId, BucketPage>> chain;
    for (PageId page = first; page.IsValid();)
    {
        if (chain.size() > pager_->PageCount())
        {
            return HashDamaged("bucket chain loops");
        }
        MAPSQL_ASSIGN_OR_RETURN(BucketPage bucket, ReadBucket(page));
        const PageId next = bucket.next;
        chain.emplace_back(page, std::move(bucket));
        page = next;
    }
    return chain;
}

Result<bool> HashIndex::Insert(std::string_view key, std::uint64_t value)
{
    if (key.size() > MaxKeySize(pager_->PageSize()))
    {
        return Status(ErrorCode::kInvalidArgument,
                      "a hash index key can be at most " +
                          std::to_string(MaxKeySize(pager_->PageSize())) + " bytes");
    }
    const std::uint64_t hash = Hash(key);
    MAPSQL_ASSIGN_OR_RETURN(auto chain, ReadChain(buckets_[BucketOf(hash)]));
    for (const auto &[page, bucket] : chain)
    {
        for (const Entry &entry : bucket.entries)
        {
            if (entry.hash == hash && entry.value == value && entry.key == key)
            {
                return false;
            }
        }
    }
    Entry entry{hash, std::string(key), value};
    const std::size_t size = kEntryOverhead + key.size();
    ++entries_;
    for (auto &[page, bucket] : chain)
    {
        if (Bytes(bucket) + size <= Usable())
        {
            bucket.entries.push_back(std::move(entry));
            MAPSQL_RETURN_IF_ERROR(WriteBucket(page, bucket));
            MAPSQL_RETURN_IF_ERROR(SaveHeader());
            return true;
        }
    }
    // Every page of the bucket is full: chain another, and split the next bucket in line.
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard more, pager_->Allocate(PageType::kHashBucket));
    const PageId added = more.Id();
    more.Release();
    MAPSQL_RETURN_IF_ERROR(WriteBucket(added, BucketPage{{std::move(entry)}, PageId()}));
    auto &[last_page, last] = chain.back();
    last.next = added;
    MAPSQL_RETURN_IF_ERROR(WriteBucket(last_page, last));
    MAPSQL_RETURN_IF_ERROR(Split());
    return true;
}

Status HashIndex::RewriteChain(PageId first, std::vector<Entry> entries)
{
    MAPSQL_ASSIGN_OR_RETURN(const auto chain, ReadChain(first));
    std::vector<PageId> pages;
    for (const auto &[page, bucket] : chain)
    {
        pages.push_back(page);
    }
    // Fill pages in turn, as many as the entries need (at least the first).
    std::vector<BucketPage> filled(1);
    for (Entry &entry : entries)
    {
        if (Bytes(filled.back()) + kEntryOverhead + entry.key.size() > Usable())
        {
            filled.emplace_back();
        }
        filled.back().entries.push_back(std::move(entry));
    }
    while (pages.size() < filled.size())
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard more, pager_->Allocate(PageType::kHashBucket));
        pages.push_back(more.Id());
    }
    for (std::size_t i = 0; i < filled.size(); ++i)
    {
        filled[i].next = i + 1 < filled.size() ? pages[i + 1] : PageId();
        MAPSQL_RETURN_IF_ERROR(WriteBucket(pages[i], filled[i]));
    }
    for (std::size_t i = filled.size(); i < pages.size(); ++i)
    {
        MAPSQL_RETURN_IF_ERROR(pager_->Free(pages[i]));
    }
    return Status::Ok();
}

Status HashIndex::Split()
{
    if (level_ == kMaxHashLevel && split_ + 1 == (std::uint64_t{1} << level_))
    {
        return SaveHeader(); // as many buckets as it can have: chains just grow
    }
    const std::uint32_t source = split_;
    const std::uint64_t round = std::uint64_t{1} << level_;
    MAPSQL_ASSIGN_OR_RETURN(const auto chain, ReadChain(buckets_[source]));
    std::vector<Entry> stay;
    std::vector<Entry> move;
    for (const auto &[page, bucket] : chain)
    {
        for (const Entry &entry : bucket.entries)
        {
            (entry.hash % (round * 2) == source ? stay : move).push_back(entry);
        }
    }
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard added, pager_->Allocate(PageType::kHashBucket));
    const PageId target = added.Id();
    added.Release();
    MAPSQL_RETURN_IF_ERROR(WriteBucket(target, BucketPage{}));
    buckets_.push_back(target);
    MAPSQL_RETURN_IF_ERROR(RewriteChain(buckets_[source], std::move(stay)));
    MAPSQL_RETURN_IF_ERROR(RewriteChain(target, std::move(move)));
    if (++split_ == round)
    {
        ++level_;
        split_ = 0;
    }
    return SaveDirectory(false);
}

Result<bool> HashIndex::Erase(std::string_view key, std::uint64_t value)
{
    const std::uint64_t hash = Hash(key);
    MAPSQL_ASSIGN_OR_RETURN(auto chain, ReadChain(buckets_[BucketOf(hash)]));
    for (std::size_t p = 0; p < chain.size(); ++p)
    {
        auto &[page, bucket] = chain[p];
        const auto found = std::find_if(
            bucket.entries.begin(), bucket.entries.end(), [&](const Entry &entry)
            { return entry.hash == hash && entry.value == value && entry.key == key; });
        if (found == bucket.entries.end())
        {
            continue;
        }
        bucket.entries.erase(found);
        --entries_;
        if (bucket.entries.empty() && p > 0)
        {
            // An empty overflow page leaves the chain.
            auto &[previous_page, previous] = chain[p - 1];
            previous.next = bucket.next;
            MAPSQL_RETURN_IF_ERROR(WriteBucket(previous_page, previous));
            MAPSQL_RETURN_IF_ERROR(pager_->Free(page));
        }
        else
        {
            MAPSQL_RETURN_IF_ERROR(WriteBucket(page, bucket));
        }
        MAPSQL_RETURN_IF_ERROR(SaveHeader());
        return true;
    }
    return false;
}

Result<std::vector<std::uint64_t>> HashIndex::Find(std::string_view key)
{
    const std::uint64_t hash = Hash(key);
    MAPSQL_ASSIGN_OR_RETURN(const auto chain, ReadChain(buckets_[BucketOf(hash)]));
    std::vector<std::uint64_t> values;
    for (const auto &[page, bucket] : chain)
    {
        for (const Entry &entry : bucket.entries)
        {
            if (entry.hash == hash && entry.key == key)
            {
                values.push_back(entry.value);
            }
        }
    }
    return values;
}

Status HashIndex::Clear()
{
    for (const PageId bucket : buckets_)
    {
        MAPSQL_ASSIGN_OR_RETURN(const auto chain, ReadChain(bucket));
        for (const auto &[page, contents] : chain)
        {
            MAPSQL_RETURN_IF_ERROR(pager_->Free(page));
        }
    }
    for (const PageId page : directory_)
    {
        MAPSQL_RETURN_IF_ERROR(pager_->Free(page));
    }
    directory_.clear();
    level_ = 0;
    split_ = 0;
    entries_ = 0;
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard bucket, pager_->Allocate(PageType::kHashBucket));
    const PageId first = bucket.Id();
    bucket.Release();
    MAPSQL_RETURN_IF_ERROR(WriteBucket(first, BucketPage{}));
    buckets_ = {first};
    return SaveDirectory(true);
}

Status HashIndex::Drop()
{
    MAPSQL_RETURN_IF_ERROR(Clear());
    MAPSQL_RETURN_IF_ERROR(pager_->Free(buckets_.front()));
    return pager_->Free(root_);
}

Result<std::uint32_t> HashIndex::Check()
{
    std::uint64_t count = 0;
    for (std::size_t b = 0; b < buckets_.size(); ++b)
    {
        MAPSQL_ASSIGN_OR_RETURN(const auto chain, ReadChain(buckets_[b]));
        for (std::size_t p = 0; p < chain.size(); ++p)
        {
            const BucketPage &bucket = chain[p].second;
            if (p > 0 && bucket.entries.empty())
            {
                return HashDamaged("bucket has an empty overflow page");
            }
            for (const Entry &entry : bucket.entries)
            {
                if (entry.hash != Hash(entry.key) || BucketOf(entry.hash) != b)
                {
                    return HashDamaged("entry is in the wrong bucket");
                }
                ++count;
            }
        }
    }
    if (count != entries_)
    {
        return HashDamaged("entry count is wrong");
    }
    return static_cast<std::uint32_t>(buckets_.size());
}

} // namespace mapsql
