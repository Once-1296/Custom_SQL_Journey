#include "storage/slotted_page.h"

#include "common/endian.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace mapsql
{
namespace
{

constexpr std::size_t kSlotCountOffset = 16;
constexpr std::size_t kNextPageOffset = 20;
constexpr std::size_t kCellStartOffset = 24;
constexpr std::size_t kFragmentedOffset = 28;

} // namespace

std::uint16_t SlottedPageView::SlotCount() const noexcept
{
    return LoadLe<std::uint16_t>(page_.data() + kSlotCountOffset);
}

PageId SlottedPageView::NextPage() const noexcept
{
    return LoadPageId(page_.data() + kNextPageOffset);
}

std::uint32_t SlottedPageView::CellStart() const noexcept
{
    return LoadLe<std::uint32_t>(page_.data() + kCellStartOffset);
}

std::uint32_t SlottedPageView::Fragmented() const noexcept
{
    return LoadLe<std::uint32_t>(page_.data() + kFragmentedOffset);
}

SlottedPageView::Slot SlottedPageView::GetSlot(std::uint16_t slot) const noexcept
{
    const std::byte *entry = page_.data() + kHeaderEnd + kSlotSize * slot;
    return {LoadLe<std::uint16_t>(entry), LoadLe<std::uint16_t>(entry + 2)};
}

bool SlottedPageView::IsLive(std::uint16_t slot) const noexcept
{
    return slot < SlotCount() && GetSlot(slot).offset != 0;
}

std::size_t SlottedPageView::LiveCount() const noexcept
{
    std::size_t count = 0;
    for (std::uint16_t slot = 0; slot < SlotCount(); ++slot)
    {
        count += IsLive(slot) ? std::size_t{1} : std::size_t{0};
    }
    return count;
}

std::size_t SlottedPageView::FreeSpace() const noexcept
{
    const std::size_t slots_end = SlotsEnd();
    const std::size_t cell_start = CellStart();
    return (cell_start > slots_end ? cell_start - slots_end : 0) + Fragmented();
}

std::optional<std::uint16_t> SlottedPageView::FirstEmptySlot() const noexcept
{
    for (std::uint16_t slot = 0; slot < SlotCount(); ++slot)
    {
        if (GetSlot(slot).offset == 0)
        {
            return slot;
        }
    }
    return std::nullopt;
}

bool SlottedPageView::CanInsert(std::size_t size) const noexcept
{
    const std::size_t slot_bytes = FirstEmptySlot() ? 0 : kSlotSize;
    return size > 0 && size <= MaxCellSize(static_cast<std::uint32_t>(page_.size())) &&
           size + slot_bytes <= FreeSpace() &&
           (slot_bytes == 0 || SlotCount() < std::numeric_limits<std::uint16_t>::max());
}

bool SlottedPageView::CanUpdate(std::uint16_t slot, std::size_t size) const noexcept
{
    const std::size_t old = GetSlot(slot).length;
    return size > 0 && (size <= old || size <= FreeSpace() + old);
}

Status SlottedPageView::CheckSlot(std::uint16_t slot) const
{
    if (slot >= SlotCount() || GetSlot(slot).offset == 0)
    {
        return Status(ErrorCode::kNotFound, "slot " + std::to_string(slot) + " is empty");
    }
    const Slot entry = GetSlot(slot);
    if (entry.offset < SlotsEnd() || entry.offset + std::size_t{entry.length} > page_.size())
    {
        return DamagedFile("a slot points outside its page");
    }
    return Status::Ok();
}

Result<std::span<const std::byte>> SlottedPageView::Get(std::uint16_t slot) const
{
    MAPSQL_RETURN_IF_ERROR(CheckSlot(slot));
    const Slot entry = GetSlot(slot);
    return page_.subspan(entry.offset, entry.length);
}

Status SlottedPageView::Validate() const
{
    const std::size_t size = page_.size();
    if (SlotsEnd() > CellStart() || CellStart() > size)
    {
        return DamagedFile("a slotted page's header is inconsistent");
    }
    std::vector<Slot> cells;
    for (std::uint16_t slot = 0; slot < SlotCount(); ++slot)
    {
        const Slot entry = GetSlot(slot);
        if (entry.offset == 0)
        {
            continue;
        }
        if (entry.length == 0 || entry.offset < CellStart() ||
            entry.offset + std::size_t{entry.length} > size)
        {
            return DamagedFile("a slot points outside its page's cell area");
        }
        cells.push_back(entry);
    }
    std::ranges::sort(cells, {}, &Slot::offset);
    std::size_t used = 0;
    for (std::size_t i = 0; i < cells.size(); ++i)
    {
        if (i > 0 && cells[i - 1].offset + std::size_t{cells[i - 1].length} > cells[i].offset)
        {
            return DamagedFile("two cells overlap in a slotted page");
        }
        used += cells[i].length;
    }
    if (used + Fragmented() != size - CellStart())
    {
        return DamagedFile("a slotted page's free space doesn't add up");
    }
    return Status::Ok();
}

void SlottedPage::Init() noexcept
{
    std::fill(data_.begin() + kPageHeaderSize, data_.begin() + kHeaderEnd, std::byte{0});
    SetNextPage(PageId::Invalid());
    SetCellStart(static_cast<std::uint32_t>(data_.size()));
}

void SlottedPage::SetNextPage(PageId next) noexcept
{
    StorePageId(data_.data() + kNextPageOffset, next);
}

void SlottedPage::SetSlot(std::uint16_t slot, Slot value) noexcept
{
    std::byte *entry = data_.data() + kHeaderEnd + kSlotSize * slot;
    StoreLe(entry, value.offset);
    StoreLe(entry + 2, value.length);
}

void SlottedPage::SetSlotCount(std::uint16_t count) noexcept
{
    StoreLe(data_.data() + kSlotCountOffset, count);
}

void SlottedPage::SetCellStart(std::uint32_t start) noexcept
{
    StoreLe(data_.data() + kCellStartOffset, start);
}

void SlottedPage::SetFragmented(std::uint32_t bytes) noexcept
{
    StoreLe(data_.data() + kFragmentedOffset, bytes);
}

std::uint16_t SlottedPage::Place(std::span<const std::byte> cell)
{
    if (CellStart() < SlotsEnd() + cell.size())
    {
        Compact();
    }
    const std::uint32_t start = CellStart() - static_cast<std::uint32_t>(cell.size());
    assert(start >= SlotsEnd());
    std::memcpy(data_.data() + start, cell.data(), cell.size());
    SetCellStart(start);
    return static_cast<std::uint16_t>(start);
}

std::optional<std::uint16_t> SlottedPage::Insert(std::span<const std::byte> cell)
{
    assert(!cell.empty() && "cells are at least one byte long");
    if (!CanInsert(cell.size()))
    {
        return std::nullopt;
    }
    const std::optional<std::uint16_t> empty = FirstEmptySlot();
    const std::uint16_t slot = empty ? *empty : SlotCount();
    if (!empty)
    {
        // A new slot entry takes four bytes from the gap before the cells, so make the gap big
        // enough for it and the cell before claiming them: the free space may be in holes.
        if (CellStart() < SlotsEnd() + kSlotSize + cell.size())
        {
            Compact();
        }
        SetSlotCount(static_cast<std::uint16_t>(slot + 1));
        SetSlot(slot, {0, 0});
    }
    const std::uint16_t offset = Place(cell);
    SetSlot(slot, {offset, static_cast<std::uint16_t>(cell.size())});
    return slot;
}

Status SlottedPage::Delete(std::uint16_t slot)
{
    MAPSQL_RETURN_IF_ERROR(CheckSlot(slot));
    SetFragmented(Fragmented() + GetSlot(slot).length);
    SetSlot(slot, {0, 0});
    std::uint16_t count = SlotCount();
    while (count > 0 && GetSlot(static_cast<std::uint16_t>(count - 1)).offset == 0)
    {
        --count;
    }
    SetSlotCount(count);
    return Status::Ok();
}

Result<bool> SlottedPage::Update(std::uint16_t slot, std::span<const std::byte> cell)
{
    assert(!cell.empty() && "cells are at least one byte long");
    MAPSQL_RETURN_IF_ERROR(CheckSlot(slot));
    const Slot old = GetSlot(slot);
    if (cell.size() <= old.length)
    {
        std::memcpy(data_.data() + old.offset, cell.data(), cell.size());
        SetFragmented(Fragmented() + old.length - static_cast<std::uint32_t>(cell.size()));
        SetSlot(slot, {old.offset, static_cast<std::uint16_t>(cell.size())});
        return true;
    }
    if (cell.size() > FreeSpace() + old.length)
    {
        return false;
    }
    // Free the old cell (its slot stays claimed, so Compact() keeps the slot array intact), then
    // place the new one.
    SetFragmented(Fragmented() + old.length);
    SetSlot(slot, {0, 0});
    const std::uint16_t offset = Place(cell);
    SetSlot(slot, {offset, static_cast<std::uint16_t>(cell.size())});
    return true;
}

void SlottedPage::Compact()
{
    const std::vector<std::byte> copy(data_.begin(), data_.end());
    std::uint32_t end = static_cast<std::uint32_t>(data_.size());
    for (std::uint16_t slot = 0; slot < SlotCount(); ++slot)
    {
        const Slot entry = GetSlot(slot);
        if (entry.offset == 0)
        {
            continue;
        }
        end -= entry.length;
        std::memcpy(data_.data() + end, copy.data() + entry.offset, entry.length);
        SetSlot(slot, {static_cast<std::uint16_t>(end), entry.length});
    }
    SetCellStart(end);
    SetFragmented(0);
}

} // namespace mapsql
