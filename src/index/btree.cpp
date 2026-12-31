#include "index/btree.h"

#include "common/endian.h"
#include "storage/page.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <type_traits>

namespace mapsql
{
namespace
{

constexpr std::size_t kNodeCountOffset = 16;
constexpr std::size_t kNodeLinkOffset = 18;
// The key-length hint: 1 + the length of every key in the node, or 0 when their lengths differ or
// aren't known (MapSQL 2.x wrote 0 here). With it, entry i starts at a fixed stride, so a node is
// binary-searched instead of walked entry by entry. Every write to a node keeps it right: a full
// write sets it, an insert of a key of another length clears it, and an erase leaves it.
constexpr std::size_t kNodeKeyLengthOffset = 22;
// Bit 0 of byte 13 (the page header's first reserved byte, 0 in MapSQL 2.x): the node's leaf
// values are the last 8 bytes of their keys, big-endian, and aren't stored after them. Every
// node of a tree has the same bit; the tree reads it from its root.
constexpr std::size_t kNodeFlagsOffset = 13;
constexpr std::byte kKeyedValues{1};
constexpr int kMaxBTreeDepth = 64;

Status TreeDamaged(const std::string &what)
{
    return DamagedFile("a B+tree " + what);
}

// Key order, the same as std::string_view's (bytes compared as unsigned) but eight bytes at a time:
// encoded keys are short and mostly differ in their first word, which a call to memcmp for each
// of a node's entries made slow.
int CompareKeys(std::string_view a, std::string_view b) noexcept
{
    const std::size_t n = std::min(a.size(), b.size());
    const auto *x = reinterpret_cast<const std::byte *>(a.data());
    const auto *y = reinterpret_cast<const std::byte *>(b.data());
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8)
    {
        const std::uint64_t u = LoadBe<std::uint64_t>(x + i);
        const std::uint64_t v = LoadBe<std::uint64_t>(y + i);
        if (u != v)
        {
            return u < v ? -1 : 1;
        }
    }
    for (; i < n; ++i)
    {
        if (x[i] != y[i])
        {
            return x[i] < y[i] ? -1 : 1;
        }
    }
    return a.size() < b.size() ? -1 : a.size() > b.size() ? 1 : 0;
}

bool KeyBelow(std::string_view a, std::string_view b) noexcept
{
    return CompareKeys(a, b) < 0;
}

} // namespace

Result<BTree> BTree::Create(Pager &pager, bool keyed_values)
{
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard page, pager.Allocate(PageType::kBTreeLeaf));
    const PageId root = page.Id();
    page.Release();
    BTree tree(pager, root);
    tree.keyed_ = keyed_values;
    // A zeroed page's link would read as page 0: an empty node says "no sibling" properly.
    MAPSQL_RETURN_IF_ERROR(tree.WriteNode(root, Node{}));
    return tree;
}

std::size_t BTree::Usable() const noexcept
{
    return pager_->PageSize() - kNodeHeader;
}

Result<BTree> BTree::Open(Pager &pager, PageId root)
{
    BTree tree(pager, root);
    MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager.Read(root));
    tree.keyed_ = (guard.Data()[kNodeFlagsOffset] & kKeyedValues) != std::byte{0};
    return tree;
}

std::size_t BTree::Bytes(const Node &node) const noexcept
{
    const std::size_t overhead = node.leaf ? LeafOverhead() : kInternalEntryOverhead;
    std::size_t bytes = 0;
    for (const std::string &key : node.keys)
    {
        bytes += overhead + key.size();
    }
    return bytes;
}

namespace
{

constexpr std::size_t kBTreeEntriesOffset = 24; // BTree::kNodeHeader

// The bytes after an entry's key: a leaf's value (none when the key holds it), a child's page.
std::size_t ValueSize(bool leaf, bool keyed) noexcept
{
    return !leaf ? 4 : keyed ? 0 : 8;
}

// A leaf entry's value: stored at `value`, or the last 8 bytes of its key.
std::uint64_t LeafValueAt(const std::byte *value, std::string_view key, bool keyed) noexcept
{
    return keyed ? LoadBe<std::uint64_t>(reinterpret_cast<const std::byte *>(key.data()) +
                                         key.size() - 8)
                 : LoadLe<std::uint64_t>(value);
}

// The entries of a node's page, read in place: each key (pointing into `data`) and value.
// Checks what ReadNode checks.
Status RawEntries(std::span<const std::byte> data, bool leaf, bool keyed,
                  std::vector<std::pair<std::string_view, std::uint64_t>> &out)
{
    const std::size_t count = LoadLe<std::uint16_t>(data.data() + kNodeCountOffset);
    const std::size_t value_size = ValueSize(leaf, keyed);
    std::size_t at = kBTreeEntriesOffset;
    out.clear();
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        if (at + 2 > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        const std::size_t length = LoadLe<std::uint16_t>(data.data() + at);
        at += 2;
        if (at + length + value_size > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        const std::string_view key(reinterpret_cast<const char *>(data.data() + at), length);
        if (leaf && keyed && length < 8)
        {
            return TreeDamaged("leaf's key is too short to hold its value");
        }
        at += length;
        out.emplace_back(key, leaf ? LeafValueAt(data.data() + at, key, keyed)
                                   : LoadPageId(data.data() + at).Value());
        at += value_size;
    }
    return Status::Ok();
}

// Calls `visit(key, value)` for a node's entries in order, in place, until it returns false:
// from entry `first`, which starts at byte `at`.
template <typename Visit>
Status ForEachEntry(std::span<const std::byte> data, bool leaf, bool keyed, Visit visit,
                    std::size_t first = 0, std::size_t at = kBTreeEntriesOffset)
{
    const std::size_t count = LoadLe<std::uint16_t>(data.data() + kNodeCountOffset);
    const std::size_t value_size = ValueSize(leaf, keyed);
    for (std::size_t i = first; i < count; ++i)
    {
        if (at + 2 > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        const std::size_t length = LoadLe<std::uint16_t>(data.data() + at);
        at += 2;
        if (at + length + value_size > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        const std::string_view key(reinterpret_cast<const char *>(data.data() + at), length);
        if (leaf && keyed && length < 8)
        {
            return TreeDamaged("leaf's key is too short to hold its value");
        }
        at += length;
        const std::uint64_t value =
            leaf ? LeafValueAt(data.data() + at, key, keyed) : LoadPageId(data.data() + at).Value();
        at += value_size;
        if (!visit(key, value))
        {
            break;
        }
    }
    return Status::Ok();
}

// Where a search stopped in a node: entry `index`, which starts at byte `offset` (the count and
// the end of the entries when no entry matched), and the start of the entry before it.
struct Position
{
    std::size_t index = 0;
    std::size_t offset = 0;
    std::size_t previous = 0;
};

// The first entry whose key is above `key` (`above`), or not below it: with the key-length hint, a
// binary search over entries at a fixed stride; without it, a walk.
Result<Position> Search(std::span<const std::byte> data, bool leaf, bool keyed,
                        std::string_view key, bool above)
{
    const std::size_t count = LoadLe<std::uint16_t>(data.data() + kNodeCountOffset);
    const std::size_t value_size = ValueSize(leaf, keyed);
    const std::size_t hint = LoadLe<std::uint16_t>(data.data() + kNodeKeyLengthOffset);
    const auto stops = [&](std::string_view entry)
    { return above ? KeyBelow(key, entry) : !KeyBelow(entry, key); };
    if (hint != 0)
    {
        const std::size_t length = hint - 1;
        const std::size_t stride = 2 + length + value_size;
        if (kBTreeEntriesOffset + count * stride > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        std::size_t low = 0;
        std::size_t high = count;
        while (low < high)
        {
            const std::size_t middle = low + (high - low) / 2;
            const std::byte *entry = data.data() + kBTreeEntriesOffset + middle * stride;
            if (LoadLe<std::uint16_t>(entry) != length)
            {
                return TreeDamaged("node's key-length hint is wrong");
            }
            if (stops(std::string_view(reinterpret_cast<const char *>(entry + 2), length)))
            {
                high = middle;
            }
            else
            {
                low = middle + 1;
            }
        }
        const std::size_t offset = kBTreeEntriesOffset + low * stride;
        return Position{low, offset, low > 0 ? offset - stride : 0};
    }
    Position position{count, kBTreeEntriesOffset, 0};
    std::size_t at = kBTreeEntriesOffset;
    for (std::size_t i = 0; i < count; ++i)
    {
        if (at + 2 > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        const std::size_t length = LoadLe<std::uint16_t>(data.data() + at);
        if (at + 2 + length + value_size > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        if (stops(std::string_view(reinterpret_cast<const char *>(data.data() + at + 2), length)))
        {
            position.index = i;
            position.offset = at;
            return position;
        }
        position.previous = at;
        at += 2 + length + value_size;
    }
    position.offset = at;
    return position;
}

// The key-length hint a node of these keys gets.
std::uint16_t KeyLengthHint(const std::vector<std::string> &keys) noexcept
{
    if (keys.empty())
    {
        return 0;
    }
    for (const std::string &key : keys)
    {
        if (key.size() != keys.front().size())
        {
            return 0;
        }
    }
    return static_cast<std::uint16_t>(keys.front().size() + 1);
}

// Keeps a node's hint right when a key joins its `count` entries in place.
void NoteInsertedKey(std::byte *data, std::size_t count, std::size_t key_size) noexcept
{
    const std::uint16_t hint = LoadLe<std::uint16_t>(data + kNodeKeyLengthOffset);
    const auto mine = static_cast<std::uint16_t>(key_size + 1);
    if (count == 0)
    {
        StoreLe(data + kNodeKeyLengthOffset, mine);
    }
    else if (hint != mine)
    {
        StoreLe(data + kNodeKeyLengthOffset, std::uint16_t{0});
    }
}

} // namespace

Result<PageId> BTree::LeafFor(std::string_view key)
{
    static_assert(kNodeHeader == kBTreeEntriesOffset);
    PageId page = root_;
    for (int depth = 0;; ++depth)
    {
        if (depth > kMaxBTreeDepth)
        {
            return TreeDamaged("is too deep (its nodes may loop)");
        }
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager_->Read(page));
        const std::span<const std::byte> data = guard.Data();
        const PageType type = GetPageType(data);
        if (type == PageType::kBTreeLeaf)
        {
            return page;
        }
        if (type != PageType::kBTreeInternal)
        {
            return TreeDamaged("page " + std::to_string(page.Value()) + " has the wrong type");
        }
        // Child i (from 0, the leftmost) holds keys from separator i - 1 up: the child is that
        // of the last separator not above the key, read in place.
        MAPSQL_ASSIGN_OR_RETURN(const Position position, Search(data, false, false, key, true));
        if (position.index == 0)
        {
            page = LoadPageId(data.data() + kNodeLinkOffset);
        }
        else
        {
            const std::size_t length = LoadLe<std::uint16_t>(data.data() + position.previous);
            page = LoadPageId(data.data() + position.previous + 2 + length);
        }
    }
}

bool BTree::LastLeafHolds(std::span<const std::byte> page)
{
    last_.known = GetPageType(page) == PageType::kBTreeLeaf &&
                  !LoadPageId(page.data() + kNodeLinkOffset).IsValid() &&
                  LoadLe<std::uint16_t>(page.data() + kNodeCountOffset) == last_.count &&
                  last_.end <= page.size();
    return last_.known;
}

template <typename Visit>
Status BTree::VisitEntries(std::string_view start, std::optional<std::string_view> stop,
                           const Visit &visit)
{
    // Past the largest key, there's nothing to visit (a new key's uniqueness check, in order).
    if (last_.known && last_.key < start)
    {
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager_->Read(last_.page));
        if (LastLeafHolds(guard.Data()))
        {
            return Status::Ok();
        }
    }
    MAPSQL_ASSIGN_OR_RETURN(PageId leaf, LeafFor(start));
    bool done = false;
    for (std::uint32_t hops = 0; leaf.IsValid() && !done; ++hops)
    {
        if (hops > pager_->PageCount())
        {
            return TreeDamaged("leaf chain loops");
        }
        MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager_->Read(leaf));
        const std::span<const std::byte> data = guard.Data();
        if (GetPageType(data) != PageType::kBTreeLeaf)
        {
            return TreeDamaged("leaf links to a node that isn't a leaf");
        }
        // The first leaf from the first key at or after `start`; the ones after it from the top.
        Position from{0, kBTreeEntriesOffset, 0};
        if (hops == 0)
        {
            MAPSQL_ASSIGN_OR_RETURN(from, Search(data, true, keyed_, start, false));
        }
        MAPSQL_RETURN_IF_ERROR(ForEachEntry(
            data, true, keyed_,
            [&](std::string_view key, std::uint64_t value)
            {
                if (stop && !KeyBelow(key, *stop))
                {
                    done = true;
                    return false;
                }
                if constexpr (std::is_same_v<decltype(visit(key, value)), bool>)
                {
                    if (!visit(key, value))
                    {
                        done = true;
                        return false;
                    }
                }
                else
                {
                    visit(key, value);
                }
                return true;
            },
            from.index, from.offset));
        leaf = LoadPageId(data.data() + kNodeLinkOffset);
    }
    return Status::Ok();
}

Status BTree::VisitRange(std::string_view start, std::optional<std::string_view> stop,
                         const std::function<void(std::uint64_t)> &visit)
{
    return VisitEntries(start, stop, [&](std::string_view, std::uint64_t value) { visit(value); });
}

Status BTree::VisitRangeWithKeys(std::string_view start, std::optional<std::string_view> stop,
                                 const std::function<void(std::string_view, std::uint64_t)> &visit)
{
    return VisitEntries(start, stop, visit);
}

Status BTree::VisitRangeUntil(std::string_view start, std::optional<std::string_view> stop,
                              const std::function<bool(std::string_view, std::uint64_t)> &visit)
{
    return VisitEntries(start, stop, visit);
}

Status BTree::VisitRangeBackward(std::string_view start, std::optional<std::string_view> stop,
                                 const std::function<bool(std::string_view, std::uint64_t)> &visit)
{
    // Leaves link only forwards, so each leaf before is found from the top again: the one
    // holding the last key below `upper`, whose keys are at least the separator `lower` it
    // was reached by; then the keys below `lower` are in leaves before it.
    std::optional<std::string> upper;
    if (stop)
    {
        upper.emplace(*stop);
    }
    std::vector<std::pair<std::string_view, std::uint64_t>> entries;
    for (std::uint32_t leaves = 0;; ++leaves)
    {
        if (leaves > pager_->PageCount())
        {
            return TreeDamaged("leaf chain loops");
        }
        std::optional<std::string> lower;
        PageId page = root_;
        std::optional<ReadGuard> leaf;
        for (int depth = 0; !leaf; ++depth)
        {
            if (depth > kMaxBTreeDepth)
            {
                return TreeDamaged("is too deep (its nodes may loop)");
            }
            MAPSQL_ASSIGN_OR_RETURN(ReadGuard guard, pager_->Read(page));
            const std::span<const std::byte> data = guard.Data();
            const PageType type = GetPageType(data);
            if (type == PageType::kBTreeLeaf)
            {
                leaf.emplace(std::move(guard));
                break;
            }
            if (type != PageType::kBTreeInternal)
            {
                return TreeDamaged("page " + std::to_string(page.Value()) + " has the wrong type");
            }
            // The child after the last separator below `upper` (the last child without one).
            std::size_t previous = 0;
            bool any = false;
            if (upper)
            {
                MAPSQL_ASSIGN_OR_RETURN(const Position position,
                                        Search(data, false, false, *upper, false));
                any = position.index > 0;
                previous = position.previous;
            }
            else
            {
                std::size_t at = kBTreeEntriesOffset;
                MAPSQL_RETURN_IF_ERROR(ForEachEntry(data, false, false,
                                                    [&](std::string_view key, std::uint64_t)
                                                    {
                                                        previous = at;
                                                        at += 2 + key.size() + 4;
                                                        any = true;
                                                        return true;
                                                    }));
            }
            if (!any)
            {
                page = LoadPageId(data.data() + kNodeLinkOffset);
                continue;
            }
            const std::size_t length = LoadLe<std::uint16_t>(data.data() + previous);
            lower.emplace(reinterpret_cast<const char *>(data.data() + previous + 2), length);
            page = LoadPageId(data.data() + previous + 2 + length);
        }
        const std::span<const std::byte> data = leaf->Data();
        MAPSQL_ASSIGN_OR_RETURN(const Position from, Search(data, true, keyed_, start, false));
        entries.clear();
        MAPSQL_RETURN_IF_ERROR(ForEachEntry(
            data, true, keyed_,
            [&](std::string_view key, std::uint64_t value)
            {
                if (upper && !KeyBelow(key, *upper))
                {
                    return false;
                }
                entries.emplace_back(key, value);
                return true;
            },
            from.index, from.offset));
        for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry)
        {
            if (!visit(entry->first, entry->second))
            {
                return Status::Ok();
            }
        }
        if (!lower || !KeyBelow(start, *lower))
        {
            return Status::Ok(); // the first leaf, or every key before it is below `start`
        }
        upper = std::move(lower);
    }
}

Result<BTree::InPlace> BTree::FindInLeaf(std::string_view key)
{
    InPlace place;
    MAPSQL_ASSIGN_OR_RETURN(place.leaf, LeafFor(key));
    MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager_->Read(place.leaf));
    const std::byte *base = guard.Data().data();
    place.rightmost = !LoadPageId(base + kNodeLinkOffset).IsValid();
    // With the key-length hint, a binary search, and the entries end at a fixed stride.
    if (const std::size_t hint = LoadLe<std::uint16_t>(base + kNodeKeyLengthOffset); hint != 0)
    {
        MAPSQL_ASSIGN_OR_RETURN(const Position position,
                                Search(guard.Data(), true, keyed_, key, false));
        place.count = LoadLe<std::uint16_t>(base + kNodeCountOffset);
        place.offset = position.offset;
        place.end = kNodeHeader + place.count * (LeafOverhead() + hint - 1);
        place.found = position.index < place.count && key.size() == hint - 1 &&
                      std::memcmp(base + position.offset + 2, key.data(), key.size()) == 0;
        place.used = place.end - kNodeHeader;
        return place;
    }
    // In place: where the first key at or after `key` starts, and where the entries end.
    place.end = kNodeHeader;
    bool located = false;
    MAPSQL_RETURN_IF_ERROR(ForEachEntry(
        guard.Data(), true, keyed_,
        [&](std::string_view entry, std::uint64_t)
        {
            const auto start =
                static_cast<std::size_t>(reinterpret_cast<const std::byte *>(entry.data()) - base) -
                2;
            if (!located && !KeyBelow(entry, key))
            {
                located = true;
                place.found = entry == key;
                place.offset = start;
            }
            place.end = start + LeafOverhead() + entry.size();
            ++place.count;
            return true;
        }));
    if (!located)
    {
        place.offset = place.end;
    }
    place.used = place.end - kNodeHeader;
    return place;
}

Result<BTree::Node> BTree::ReadNode(PageId page)
{
    MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager_->Read(page));
    const std::span<const std::byte> data = guard.Data();
    const PageType type = GetPageType(data);
    if (type != PageType::kBTreeLeaf && type != PageType::kBTreeInternal)
    {
        return TreeDamaged("page " + std::to_string(page.Value()) + " has the wrong type");
    }
    Node node;
    node.leaf = type == PageType::kBTreeLeaf;
    const std::size_t count = LoadLe<std::uint16_t>(data.data() + kNodeCountOffset);
    node.link = LoadPageId(data.data() + kNodeLinkOffset);
    node.key_length_hint = LoadLe<std::uint16_t>(data.data() + kNodeKeyLengthOffset);
    if (((data[kNodeFlagsOffset] & kKeyedValues) != std::byte{0}) != keyed_)
    {
        return TreeDamaged("page " + std::to_string(page.Value()) +
                           " doesn't keep its values as its root does");
    }
    const std::size_t value_size = ValueSize(node.leaf, keyed_);
    std::size_t at = kNodeHeader;
    node.keys.reserve(count);
    node.values.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        if (at + 2 > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        const std::size_t length = LoadLe<std::uint16_t>(data.data() + at);
        at += 2;
        if (at + length + value_size > data.size())
        {
            return TreeDamaged("node runs past its page");
        }
        if (node.leaf && keyed_ && length < 8)
        {
            return TreeDamaged("leaf's key is too short to hold its value");
        }
        const std::string_view key(reinterpret_cast<const char *>(data.data() + at), length);
        node.keys.emplace_back(key);
        at += length;
        node.values.push_back(node.leaf ? LeafValueAt(data.data() + at, key, keyed_)
                                        : LoadPageId(data.data() + at).Value());
        at += value_size;
    }
    return node;
}

Status BTree::WriteNode(PageId page, const Node &node)
{
    if (!Fits(node))
    {
        // Never written past the page: a node that doesn't fit is a mistake in this file.
        return Status(ErrorCode::kInternal, "a B+tree node doesn't fit its page");
    }
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pager_->Write(page));
    const std::span<std::byte> data = guard.Data();
    SetPageType(data, node.leaf ? PageType::kBTreeLeaf : PageType::kBTreeInternal);
    data[kNodeFlagsOffset] = keyed_ ? kKeyedValues : std::byte{0};
    StoreLe(data.data() + kNodeCountOffset, static_cast<std::uint16_t>(node.keys.size()));
    StorePageId(data.data() + kNodeLinkOffset, node.link);
    std::fill(data.begin() + kNodeLinkOffset + 4, data.end(), std::byte{0});
    StoreLe(data.data() + kNodeKeyLengthOffset, KeyLengthHint(node.keys));
    std::size_t at = kNodeHeader;
    for (std::size_t i = 0; i < node.keys.size(); ++i)
    {
        const std::string &key = node.keys[i];
        StoreLe(data.data() + at, static_cast<std::uint16_t>(key.size()));
        at += 2;
        std::memcpy(data.data() + at, key.data(), key.size());
        at += key.size();
        if (node.leaf)
        {
            if (!keyed_)
            {
                StoreLe(data.data() + at, node.values[i]);
                at += 8;
            }
        }
        else
        {
            StorePageId(data.data() + at, PageId(static_cast<std::uint32_t>(node.values[i])));
            at += 4;
        }
    }
    return Status::Ok();
}

Result<std::vector<BTree::Step>> BTree::Descend(std::string_view key)
{
    std::vector<Step> path;
    PageId page = root_;
    for (int depth = 0;; ++depth)
    {
        if (depth > kMaxBTreeDepth)
        {
            return TreeDamaged("is too deep (its nodes may loop)");
        }
        MAPSQL_ASSIGN_OR_RETURN(Node node, ReadNode(page));
        if (node.leaf)
        {
            path.push_back({page, std::move(node), 0});
            return path;
        }
        // Child i (from 0, the leftmost) holds keys from separator i - 1 up.
        const std::size_t child = static_cast<std::size_t>(
            std::upper_bound(node.keys.begin(), node.keys.end(), key) - node.keys.begin());
        const PageId next =
            child == 0 ? node.link : PageId(static_cast<std::uint32_t>(node.values[child - 1]));
        path.push_back({page, std::move(node), child});
        page = next;
    }
}

Result<bool> BTree::Insert(std::string_view key, std::uint64_t value)
{
    if (key.size() > MaxKeySize(pager_->PageSize()))
    {
        return Status(ErrorCode::kInvalidArgument,
                      "a B+tree key can be at most " +
                          std::to_string(MaxKeySize(pager_->PageSize())) + " bytes");
    }
    if (keyed_ &&
        (key.size() < 8 || LoadBe<std::uint64_t>(reinterpret_cast<const std::byte *>(key.data()) +
                                                 key.size() - 8) != value))
    {
        return Status(ErrorCode::kInternal, "a B+tree key doesn't end with its value");
    }
    const std::size_t size = LeafOverhead() + key.size();
    // A key past the largest, with room in the last leaf: appended there, without a descent.
    if (last_.known && last_.key < key)
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pager_->Write(last_.page));
        std::byte *data = guard.Data().data();
        if (LastLeafHolds(guard.Data()) && last_.end - kNodeHeader + size <= Usable())
        {
            StoreLe(data + last_.end, static_cast<std::uint16_t>(key.size()));
            std::memcpy(data + last_.end + 2, key.data(), key.size());
            if (!keyed_)
            {
                StoreLe(data + last_.end + 2 + key.size(), value);
            }
            NoteInsertedKey(data, last_.count, key.size());
            StoreLe(data + kNodeCountOffset, static_cast<std::uint16_t>(last_.count + 1));
            last_.key.assign(key);
            last_.end += size;
            ++last_.count;
            return true;
        }
        last_.known = false;
    }
    // Most inserts land in a leaf with room: change its page in place, decoding nothing.
    MAPSQL_ASSIGN_OR_RETURN(const InPlace place, FindInLeaf(key));
    if (place.found)
    {
        return false;
    }
    if (place.used + size <= Usable())
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pager_->Write(place.leaf));
        std::byte *data = guard.Data().data();
        std::memmove(data + place.offset + size, data + place.offset, place.end - place.offset);
        StoreLe(data + place.offset, static_cast<std::uint16_t>(key.size()));
        std::memcpy(data + place.offset + 2, key.data(), key.size());
        if (!keyed_)
        {
            StoreLe(data + place.offset + 2 + key.size(), value);
        }
        NoteInsertedKey(data, place.count, key.size());
        StoreLe(data + kNodeCountOffset, static_cast<std::uint16_t>(place.count + 1));
        if (place.rightmost && place.offset == place.end)
        {
            last_ = {true, place.leaf, std::string(key), place.end + size, place.count + 1};
        }
        else if (last_.known && last_.page == place.leaf)
        {
            last_.end += size; // an earlier key: the last one stays, further on
            ++last_.count;
        }
        return true;
    }
    last_.known = false; // a split moves keys between pages
    MAPSQL_ASSIGN_OR_RETURN(std::vector<Step> path, Descend(key));
    Node &leaf = path.back().node;
    const auto it = std::lower_bound(leaf.keys.begin(), leaf.keys.end(), key);
    if (it != leaf.keys.end() && *it == key)
    {
        return false;
    }
    const auto position = it - leaf.keys.begin();
    const bool appending =
        static_cast<std::size_t>(position) == leaf.keys.size() && !leaf.link.IsValid();
    leaf.keys.insert(it, std::string(key));
    leaf.values.insert(leaf.values.begin() + position, value);
    MAPSQL_RETURN_IF_ERROR(SplitAndWrite(path, path.size() - 1, appending));
    return true;
}

Status BTree::SplitAndWrite(std::vector<Step> &path, std::size_t level, bool appending)
{
    Step &step = path[level];
    Node &node = step.node;
    if (Fits(node))
    {
        return WriteNode(step.page, node);
    }
    // Cut where the bytes are split about in half, leaving each side at least one entry (an
    // internal node gives one more, its middle entry, to the parent).
    const std::size_t overhead = node.leaf ? LeafOverhead() : kInternalEntryOverhead;
    const std::size_t count = node.keys.size();
    // Half the bytes on each side; but when the key went past the end of the last node (keys
    // coming in order), three quarters stay (two thirds of an internal node, whose middle key
    // goes up), so an in-order load leaves its nodes three quarters full rather than half, and
    // the new node still holds the quarter every node keeps.
    const std::size_t half = !appending  ? Bytes(node) / 2
                             : node.leaf ? Bytes(node) * 3 / 4
                                         : Bytes(node) * 2 / 3;
    std::size_t cut = 0;
    for (std::size_t bytes = 0; cut < count && bytes + overhead + node.keys[cut].size() <= half;
         ++cut)
    {
        bytes += overhead + node.keys[cut].size();
    }
    cut = std::clamp<std::size_t>(cut, 1, node.leaf ? count - 1 : count - 2);
    Node left;
    Node right;
    left.leaf = right.leaf = node.leaf;
    std::string separator;
    left.keys.assign(node.keys.begin(), node.keys.begin() + static_cast<std::ptrdiff_t>(cut));
    left.values.assign(node.values.begin(), node.values.begin() + static_cast<std::ptrdiff_t>(cut));
    if (node.leaf)
    {
        separator = node.keys[cut];
        right.keys.assign(node.keys.begin() + static_cast<std::ptrdiff_t>(cut), node.keys.end());
        right.values.assign(node.values.begin() + static_cast<std::ptrdiff_t>(cut),
                            node.values.end());
    }
    else
    {
        // The middle entry moves up: its key separates the halves, its child leads the right one.
        left.link = node.link;
        separator = node.keys[cut];
        right.link = PageId(static_cast<std::uint32_t>(node.values[cut]));
        right.keys.assign(node.keys.begin() + static_cast<std::ptrdiff_t>(cut) + 1,
                          node.keys.end());
        right.values.assign(node.values.begin() + static_cast<std::ptrdiff_t>(cut) + 1,
                            node.values.end());
    }
    const PageType type = node.leaf ? PageType::kBTreeLeaf : PageType::kBTreeInternal;
    MAPSQL_ASSIGN_OR_RETURN(WriteGuard right_guard, pager_->Allocate(type));
    const PageId right_page = right_guard.Id();
    right_guard.Release();
    if (level == 0)
    {
        // The root stays where it is: both halves move to new pages under it.
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard left_guard, pager_->Allocate(type));
        const PageId left_page = left_guard.Id();
        left_guard.Release();
        if (node.leaf)
        {
            right.link = node.link;
            left.link = right_page;
        }
        MAPSQL_RETURN_IF_ERROR(WriteNode(left_page, left));
        MAPSQL_RETURN_IF_ERROR(WriteNode(right_page, right));
        Node root;
        root.leaf = false;
        root.link = left_page;
        root.keys = {std::move(separator)};
        root.values = {right_page.Value()};
        return WriteNode(root_, root);
    }
    if (node.leaf)
    {
        right.link = node.link;
        left.link = right_page;
    }
    MAPSQL_RETURN_IF_ERROR(WriteNode(step.page, left));
    MAPSQL_RETURN_IF_ERROR(WriteNode(right_page, right));
    Step &parent = path[level - 1];
    const auto at = static_cast<std::ptrdiff_t>(parent.child);
    // Past the end of the parent too, when it was its last child.
    const bool parent_appending =
        appending && static_cast<std::size_t>(at) == parent.node.keys.size();
    parent.node.keys.insert(parent.node.keys.begin() + at, std::move(separator));
    parent.node.values.insert(parent.node.values.begin() + at, right_page.Value());
    return SplitAndWrite(path, level - 1, parent_appending);
}

Result<bool> BTree::Erase(std::string_view key)
{
    last_.known = false;
    // Most erases leave the leaf at least a quarter full: change its page in place.
    MAPSQL_ASSIGN_OR_RETURN(const InPlace place, FindInLeaf(key));
    if (!place.found)
    {
        return false;
    }
    const std::size_t size = LeafOverhead() + key.size();
    if (place.leaf == root_ || place.used - size >= Usable() / 4)
    {
        MAPSQL_ASSIGN_OR_RETURN(WriteGuard guard, pager_->Write(place.leaf));
        std::byte *data = guard.Data().data();
        std::memmove(data + place.offset, data + place.offset + size,
                     place.end - place.offset - size);
        std::memset(data + place.end - size, 0, size);
        StoreLe(data + kNodeCountOffset, static_cast<std::uint16_t>(place.count - 1));
        return true;
    }
    MAPSQL_ASSIGN_OR_RETURN(std::vector<Step> path, Descend(key));
    Node &leaf = path.back().node;
    const auto it = std::lower_bound(leaf.keys.begin(), leaf.keys.end(), key);
    if (it == leaf.keys.end() || *it != key)
    {
        return false;
    }
    leaf.values.erase(leaf.values.begin() + (it - leaf.keys.begin()));
    leaf.keys.erase(it);
    // A separator equal to the erased key may stay: it still bounds the keys around it.
    if (path.size() == 1 || !Underfull(leaf))
    {
        MAPSQL_RETURN_IF_ERROR(WriteNode(path.back().page, leaf));
        return true;
    }
    MAPSQL_RETURN_IF_ERROR(FixUnderflow(path, path.size() - 1));
    return true;
}

Status BTree::FixUnderflow(std::vector<Step> &path, std::size_t level)
{
    Step &step = path[level];
    Node &parent = path[level - 1].node;
    const std::size_t child = path[level - 1].child;
    const auto child_page = [&](std::size_t i)
    { return i == 0 ? parent.link : PageId(static_cast<std::uint32_t>(parent.values[i - 1])); };
    // The pair of neighbors to merge or balance: this node and the one to its right, or to its
    // left when it is the last child.
    const bool with_right = child < parent.keys.size();
    const std::size_t left_index = with_right ? child : child - 1;
    const PageId left_page = child_page(left_index);
    const PageId right_page = child_page(left_index + 1);
    Node left;
    Node right;
    if (with_right)
    {
        left = std::move(step.node);
        MAPSQL_ASSIGN_OR_RETURN(right, ReadNode(right_page));
    }
    else
    {
        MAPSQL_ASSIGN_OR_RETURN(left, ReadNode(left_page));
        right = std::move(step.node);
    }
    if (left.leaf != right.leaf)
    {
        return TreeDamaged("has leaves at different depths");
    }
    std::string &separator = parent.keys[left_index];
    // All the entries of both, in order; an internal pair also takes the separator between them,
    // with the right node's leftmost child.
    Node all;
    all.leaf = left.leaf;
    all.link = left.link;
    all.keys = std::move(left.keys);
    all.values = std::move(left.values);
    if (!all.leaf)
    {
        all.keys.push_back(separator);
        all.values.push_back(right.link.Value());
    }
    all.keys.insert(all.keys.end(), std::make_move_iterator(right.keys.begin()),
                    std::make_move_iterator(right.keys.end()));
    all.values.insert(all.values.end(), right.values.begin(), right.values.end());
    if (all.leaf)
    {
        all.link = right.link;
    }
    if (Fits(all))
    {
        // Merge into the left page; the right one goes, with its separator.
        MAPSQL_RETURN_IF_ERROR(WriteNode(left_page, all));
        MAPSQL_RETURN_IF_ERROR(pager_->Free(right_page));
        parent.keys.erase(parent.keys.begin() + static_cast<std::ptrdiff_t>(left_index));
        parent.values.erase(parent.values.begin() + static_cast<std::ptrdiff_t>(left_index));
        if (level - 1 == 0 && parent.keys.empty())
        {
            // The root has one child left: that child moves up into the root page.
            MAPSQL_RETURN_IF_ERROR(WriteNode(root_, all));
            return pager_->Free(left_page);
        }
    }
    else
    {
        // Too much for one page: share the entries out evenly instead.
        const std::size_t overhead = all.leaf ? LeafOverhead() : kInternalEntryOverhead;
        const std::size_t count = all.keys.size();
        const std::size_t half = Bytes(all) / 2;
        std::size_t cut = 0;
        for (std::size_t bytes = 0; cut < count && bytes + overhead + all.keys[cut].size() <= half;
             ++cut)
        {
            bytes += overhead + all.keys[cut].size();
        }
        cut = std::clamp<std::size_t>(cut, 1, all.leaf ? count - 1 : count - 2);
        Node new_left;
        Node new_right;
        new_left.leaf = new_right.leaf = all.leaf;
        new_left.keys.assign(all.keys.begin(), all.keys.begin() + static_cast<std::ptrdiff_t>(cut));
        new_left.values.assign(all.values.begin(),
                               all.values.begin() + static_cast<std::ptrdiff_t>(cut));
        if (all.leaf)
        {
            new_left.link = right_page;
            new_right.link = all.link;
            separator = all.keys[cut];
            new_right.keys.assign(all.keys.begin() + static_cast<std::ptrdiff_t>(cut),
                                  all.keys.end());
            new_right.values.assign(all.values.begin() + static_cast<std::ptrdiff_t>(cut),
                                    all.values.end());
        }
        else
        {
            new_left.link = all.link;
            separator = all.keys[cut];
            new_right.link = PageId(static_cast<std::uint32_t>(all.values[cut]));
            new_right.keys.assign(all.keys.begin() + static_cast<std::ptrdiff_t>(cut) + 1,
                                  all.keys.end());
            new_right.values.assign(all.values.begin() + static_cast<std::ptrdiff_t>(cut) + 1,
                                    all.values.end());
        }
        MAPSQL_RETURN_IF_ERROR(WriteNode(left_page, new_left));
        MAPSQL_RETURN_IF_ERROR(WriteNode(right_page, new_right));
    }
    // The new separator can be longer than the old one, so the parent may now be too full.
    if (!Fits(parent))
    {
        return SplitAndWrite(path, level - 1);
    }
    if (level - 1 == 0 || !Underfull(parent))
    {
        return WriteNode(path[level - 1].page, parent);
    }
    return FixUnderflow(path, level - 1);
}

Result<std::optional<std::uint64_t>> BTree::Find(std::string_view key)
{
    MAPSQL_ASSIGN_OR_RETURN(const PageId leaf, LeafFor(key));
    MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, pager_->Read(leaf));
    std::vector<std::pair<std::string_view, std::uint64_t>> entries;
    MAPSQL_RETURN_IF_ERROR(RawEntries(guard.Data(), true, keyed_, entries));
    const auto it = std::lower_bound(entries.begin(), entries.end(), key,
                                     [](const std::pair<std::string_view, std::uint64_t> &entry,
                                        std::string_view k) { return entry.first < k; });
    if (it == entries.end() || it->first != key)
    {
        return std::optional<std::uint64_t>();
    }
    return std::optional<std::uint64_t>(it->second);
}

Status BTree::Cursor::Load(PageId leaf)
{
    MAPSQL_ASSIGN_OR_RETURN(const ReadGuard guard, tree_->pager_->Read(leaf));
    if (GetPageType(guard.Data()) != PageType::kBTreeLeaf)
    {
        return TreeDamaged("leaf links to a node that isn't a leaf");
    }
    leaf_.assign(guard.Data().begin(), guard.Data().end());
    MAPSQL_RETURN_IF_ERROR(RawEntries(leaf_, true, tree_->keyed_, entries_));
    at_ = 0;
    next_ = LoadPageId(leaf_.data() + kNodeLinkOffset);
    return Status::Ok();
}

Status BTree::Cursor::Next()
{
    ++at_;
    for (std::uint32_t hops = 0; at_ >= entries_.size() && next_.IsValid(); ++hops)
    {
        if (hops > tree_->pager_->PageCount())
        {
            return TreeDamaged("leaf chain loops");
        }
        MAPSQL_RETURN_IF_ERROR(Load(next_));
    }
    return Status::Ok();
}

Result<BTree::Cursor> BTree::Seek(std::string_view key)
{
    MAPSQL_ASSIGN_OR_RETURN(const PageId leaf, LeafFor(key));
    Cursor cursor(this);
    MAPSQL_RETURN_IF_ERROR(cursor.Load(leaf));
    cursor.at_ = static_cast<std::size_t>(
        std::lower_bound(cursor.entries_.begin(), cursor.entries_.end(), key,
                         [](const std::pair<std::string_view, std::uint64_t> &entry,
                            std::string_view k) { return entry.first < k; }) -
        cursor.entries_.begin());
    // Past this leaf's last key: the entry is the next leaf's first.
    for (std::uint32_t hops = 0; !cursor.Valid() && cursor.next_.IsValid(); ++hops)
    {
        if (hops > pager_->PageCount())
        {
            return TreeDamaged("leaf chain loops");
        }
        MAPSQL_RETURN_IF_ERROR(cursor.Load(cursor.next_));
    }
    return cursor;
}

Result<BTree::Cursor> BTree::First()
{
    return Seek(std::string_view());
}

Status BTree::FreeSubtree(PageId page, bool keep)
{
    MAPSQL_ASSIGN_OR_RETURN(const Node node, ReadNode(page));
    if (!node.leaf)
    {
        MAPSQL_RETURN_IF_ERROR(FreeSubtree(node.link, false));
        for (const std::uint64_t child : node.values)
        {
            MAPSQL_RETURN_IF_ERROR(FreeSubtree(PageId(static_cast<std::uint32_t>(child)), false));
        }
    }
    return keep ? Status::Ok() : pager_->Free(page);
}

Status BTree::Clear()
{
    last_.known = false;
    MAPSQL_RETURN_IF_ERROR(FreeSubtree(root_, true));
    return WriteNode(root_, Node{});
}

Status BTree::Drop()
{
    last_.known = false;
    return FreeSubtree(root_, false);
}

Status BTree::CheckNode(PageId page, int depth, int &leaf_depth, const std::string *low,
                        const std::string *high, std::vector<PageId> &leaves, std::uint64_t &count)
{
    if (depth > kMaxBTreeDepth)
    {
        return TreeDamaged("is too deep (its nodes may loop)");
    }
    MAPSQL_ASSIGN_OR_RETURN(const Node node, ReadNode(page));
    for (std::size_t i = 0; i < node.keys.size(); ++i)
    {
        if (node.key_length_hint != 0 && node.keys[i].size() + 1 != node.key_length_hint)
        {
            return TreeDamaged("node's key-length hint is wrong");
        }
        if (i > 0 && !(node.keys[i - 1] < node.keys[i]))
        {
            return TreeDamaged("node's keys are out of order");
        }
        if ((low != nullptr && node.keys[i] < *low) || (high != nullptr && !(node.keys[i] < *high)))
        {
            return TreeDamaged("key is outside its separators");
        }
    }
    if (page != root_ && Underfull(node))
    {
        return TreeDamaged("node is less than a quarter full");
    }
    if (node.leaf)
    {
        if (leaf_depth < 0)
        {
            leaf_depth = depth;
        }
        if (leaf_depth != depth)
        {
            return TreeDamaged("has leaves at different depths");
        }
        leaves.push_back(page);
        count += node.keys.size();
        return Status::Ok();
    }
    if (node.keys.empty() && page != root_)
    {
        return TreeDamaged("internal node has no separators");
    }
    for (std::size_t i = 0; i <= node.keys.size(); ++i)
    {
        const PageId child =
            i == 0 ? node.link : PageId(static_cast<std::uint32_t>(node.values[i - 1]));
        const std::string *child_low = i == 0 ? low : &node.keys[i - 1];
        const std::string *child_high = i < node.keys.size() ? &node.keys[i] : high;
        MAPSQL_RETURN_IF_ERROR(
            CheckNode(child, depth + 1, leaf_depth, child_low, child_high, leaves, count));
    }
    return Status::Ok();
}

Result<std::uint64_t> BTree::Check()
{
    int leaf_depth = -1;
    std::vector<PageId> leaves;
    std::uint64_t count = 0;
    MAPSQL_RETURN_IF_ERROR(CheckNode(root_, 0, leaf_depth, nullptr, nullptr, leaves, count));
    for (std::size_t i = 0; i < leaves.size(); ++i)
    {
        MAPSQL_ASSIGN_OR_RETURN(const Node leaf, ReadNode(leaves[i]));
        const PageId expected = i + 1 < leaves.size() ? leaves[i + 1] : PageId();
        if (leaf.link != expected)
        {
            return TreeDamaged("leaf's sibling link is wrong");
        }
    }
    return count;
}

Result<int> BTree::Height()
{
    int height = 1;
    PageId page = root_;
    while (true)
    {
        MAPSQL_ASSIGN_OR_RETURN(const Node node, ReadNode(page));
        if (node.leaf)
        {
            return height;
        }
        if (++height > kMaxBTreeDepth)
        {
            return TreeDamaged("is too deep (its nodes may loop)");
        }
        page = node.link;
    }
}

} // namespace mapsql
