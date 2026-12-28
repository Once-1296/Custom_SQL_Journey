#pragma once

#include "common/status.h"
#include "storage/page.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace mapsql
{

// A page of cells (byte strings of any length up to MaxCellSize()), each addressed by a slot
// number that stays the same while the cell lives. After the page header:
//
//     offset  size  field
//         16     2  slot count
//         18     2  reserved, 0
//         20     4  next page, for chains of slotted pages (0xFFFFFFFF if none)
//         24     4  start of the cell area
//         28     4  bytes inside the cell area that belong to no cell (reclaimed by Compact())
//         32        slots, 4 bytes each: u16 offset of the cell (0 for an empty slot), u16 length
//
// Cells are packed from the end of the page toward the slots. Deleting a cell empties its slot,
// which a later Insert() may reuse.
//
// Slot entries come from the file, so accessors check them and report kCorruption.
class SlottedPageView
{
public:
    explicit SlottedPageView(std::span<const std::byte> page) noexcept : page_(page) {}

    static constexpr std::size_t kHeaderEnd = 32;
    static constexpr std::size_t kSlotSize = 4;

    // The largest cell a page of `page_size` bytes can hold.
    static constexpr std::size_t MaxCellSize(std::uint32_t page_size) noexcept
    {
        return page_size - kHeaderEnd - kSlotSize;
    }

    std::uint16_t SlotCount() const noexcept;
    PageId NextPage() const noexcept;
    bool IsLive(std::uint16_t slot) const noexcept;
    std::size_t LiveCount() const noexcept;
    // Free bytes, those that Compact() would reclaim included.
    std::size_t FreeSpace() const noexcept;
    // Whether Insert() would succeed for a cell of `size` bytes.
    bool CanInsert(std::size_t size) const noexcept;
    // Whether Update() would replace the cell in `slot`, a live one, with one of `size` bytes.
    bool CanUpdate(std::uint16_t slot, std::size_t size) const noexcept;

    // The cell in `slot`. kNotFound if the slot is empty or past the end.
    Result<std::span<const std::byte>> Get(std::uint16_t slot) const;

    // Checks that the slots and cells are consistent, e.g. after reading the page from a file.
    Status Validate() const;

protected:
    struct Slot
    {
        std::uint16_t offset;
        std::uint16_t length;
    };
    Slot GetSlot(std::uint16_t slot) const noexcept;
    std::uint32_t CellStart() const noexcept;
    std::uint32_t Fragmented() const noexcept;
    std::size_t SlotsEnd() const noexcept { return kHeaderEnd + kSlotSize * SlotCount(); }
    std::optional<std::uint16_t> FirstEmptySlot() const noexcept;
    Status CheckSlot(std::uint16_t slot) const;

    std::span<const std::byte> page_;
};

class SlottedPage : public SlottedPageView
{
public:
    explicit SlottedPage(std::span<std::byte> page) noexcept : SlottedPageView(page), data_(page) {}

    // Makes the page empty. The page header (type, LSN) is left alone.
    void Init() noexcept;
    void SetNextPage(PageId next) noexcept;

    // Stores `cell` (1 to MaxCellSize() bytes) and returns its slot, or nullopt if it doesn't
    // fit, in which case the page is unchanged.
    std::optional<std::uint16_t> Insert(std::span<const std::byte> cell);
    Status Delete(std::uint16_t slot);
    // Replaces the cell in `slot`. Returns false if `cell` doesn't fit, leaving the page as it
    // was.
    Result<bool> Update(std::uint16_t slot, std::span<const std::byte> cell);
    // Moves the cells together so all free space is in one piece.
    void Compact();

private:
    void SetSlot(std::uint16_t slot, Slot value) noexcept;
    void SetSlotCount(std::uint16_t count) noexcept;
    void SetCellStart(std::uint32_t start) noexcept;
    void SetFragmented(std::uint32_t bytes) noexcept;
    // Places `cell` in the cell area, compacting first if needed. The space must be there.
    std::uint16_t Place(std::span<const std::byte> cell);

    std::span<std::byte> data_;
};

} // namespace mapsql
