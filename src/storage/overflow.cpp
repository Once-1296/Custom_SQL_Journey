#include "storage/overflow.h"

#include "common/endian.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <string>

namespace mapsql
{
namespace
{

constexpr std::size_t kNextOffset = 16;
constexpr std::size_t kLengthOffset = 20;

Status Damaged(const std::string &what)
{
    return Status(ErrorCode::kCorruption, "the database file is damaged: " + what);
}

// Calls visit(guard, used) for each page of the chain at `first`, which must hold `length` bytes.
template <typename Guard, typename Fetch, typename Visit>
Status WalkChain(Pager &pager, PageId first, std::uint64_t length, Fetch fetch, Visit visit)
{
    const std::size_t capacity = OverflowCapacity(pager.PageSize());
    std::uint64_t done = 0;
    PageId id = first;
    while (done < length)
    {
        if (!id.IsValid())
        {
            return Damaged("an overflow chain ends too early");
        }
        MAPSQL_ASSIGN_OR_RETURN(Guard guard, fetch(id));
        const std::uint32_t used = LoadLe<std::uint32_t>(guard.Data().data() + kLengthOffset);
        if (used == 0 || used > capacity || used > length - done)
        {
            return Damaged("an overflow page has a wrong length");
        }
        MAPSQL_RETURN_IF_ERROR(visit(guard, done, used));
        done += used;
        id = LoadPageId(guard.Data().data() + kNextOffset);
    }
    if (id.IsValid())
    {
        return Damaged("an overflow chain is longer than its value");
    }
    return Status::Ok();
}

} // namespace

Result<PageId> WriteOverflow(Pager &pager, std::span<const std::byte> data)
{
    assert(!data.empty());
    const std::size_t capacity = OverflowCapacity(pager.PageSize());
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager.Allocate(PageType::kOverflow));
    const PageId first = page.Id();
    std::size_t done = 0;
    while (true)
    {
        const std::size_t chunk = std::min(capacity, data.size() - done);
        std::byte *out = page.Data().data();
        StorePageId(out + kNextOffset, PageId::Invalid());
        StoreLe(out + kLengthOffset, static_cast<std::uint32_t>(chunk));
        std::memcpy(out + kOverflowHeaderEnd, data.data() + done, chunk);
        done += chunk;
        if (done == data.size())
        {
            return first;
        }
        Result<WriteGuard> next = pager.Allocate(PageType::kOverflow);
        if (!next.IsOk())
        {
            // Give back what was written so far; the chain is well-formed at every step.
            page.Release();
            static_cast<void>(FreeOverflow(pager, first));
            return std::move(next).GetStatus();
        }
        StorePageId(out + kNextOffset, next->Id());
        page = std::move(next).Value();
    }
}

Result<std::vector<std::byte>> ReadOverflow(Pager &pager, PageId first, std::uint64_t length)
{
    std::vector<std::byte> data(static_cast<std::size_t>(length));
    MAPSQL_RETURN_IF_ERROR(WalkChain<ReadGuard>(
        pager, first, length, [&](PageId id) { return pager.Read(id, PageType::kOverflow); },
        [&](const ReadGuard &page, std::uint64_t offset, std::uint32_t used)
        {
            std::memcpy(data.data() + offset, page.Data().data() + kOverflowHeaderEnd, used);
            return Status::Ok();
        }));
    return data;
}

Status RewriteOverflow(Pager &pager, PageId first, std::span<const std::byte> data)
{
    return WalkChain<WriteGuard>(
        pager, first, data.size(), [&](PageId id) { return pager.Write(id, PageType::kOverflow); },
        [&](const WriteGuard &page, std::uint64_t offset, std::uint32_t used)
        {
            std::memcpy(page.Data().data() + kOverflowHeaderEnd, data.data() + offset, used);
            return Status::Ok();
        });
}

Status FreeOverflow(Pager &pager, PageId first)
{
    PageId id = first;
    for (std::uint32_t pages = 0; id.IsValid(); ++pages)
    {
        if (pages >= pager.PageCount())
        {
            return Damaged("an overflow chain loops");
        }
        PageId next;
        {
            MAPSQL_ASSIGN_OR_RETURN(const ReadGuard page, pager.Read(id, PageType::kOverflow));
            next = LoadPageId(page.Data().data() + kNextOffset);
        }
        MAPSQL_RETURN_IF_ERROR(pager.Free(id));
        id = next;
    }
    return Status::Ok();
}

} // namespace mapsql
