#pragma once

// A B+tree in the pager's pages: an ordered map from byte strings (keys, compared as memcmp and
// then by length) to 64-bit values. Indexes (index/index.h) keep encoded keys in it
// (index/key.h), with the row ID as the value.
//
// Every node is a page. Leaves hold the entries in key order and link to their right sibling, so
// a range is read by walking leaves; internal nodes hold separator keys and child pages: the
// leftmost child for keys below the first separator, then one child per separator, for keys from
// that separator up. Each page is laid out (after the page header) as
//
//     offset  size  field
//         13     1  flags (in the page header's reserved bytes): bit 0, the leaves' keys end with
//                   their values (Create's keyed_values), the same in every node of a tree
//         16     2  entry count
//         18     4  leaf: the right sibling (0 for the last leaf); internal: the leftmost child
//         22     2  the key-length hint (btree.cpp)
//         24     …  entries, one after another: key length (2), key, then the value (8) in a
//                   leaf, unless the key holds it, or the child page (4) in an internal node
//
// The root page never moves, so the catalog can keep its number: when the root splits, its
// entries move into two new pages under it, and when it is left with one child, that child moves
// up into it. A node that falls below a quarter full merges with a sibling, or takes entries from
// one. A tree with no entries is its root alone.
//
// Nodes are read whole, changed and written back: simple, and fast enough at these page sizes.

#include "common/status.h"
#include "storage/pager.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mapsql
{

class BTree
{
public:
    // The longest key a tree in pages of `page_size` bytes holds: enough for eight entries a node.
    static constexpr std::size_t MaxKeySize(std::uint32_t page_size) noexcept
    {
        return (page_size - kNodeHeader) / 8 - kLeafEntryOverhead;
    }

    // A new, empty tree. With `keyed_values`, every key ends with its value (8 bytes,
    // big-endian), which the tree then doesn't store again: an index's keys end with their row's
    // ID, so its leaves are a third smaller. Each node says which it is (btree.cpp).
    static Result<BTree> Create(Pager &pager, bool keyed_values = false);
    // The tree whose root is `root`.
    static Result<BTree> Open(Pager &pager, PageId root);

    PageId Root() const noexcept { return root_; }

    // Adds an entry: false, changing nothing, if the key is there already. kInvalidArgument for a
    // key longer than MaxKeySize.
    Result<bool> Insert(std::string_view key, std::uint64_t value);
    // Removes an entry: false if there was none with the key.
    Result<bool> Erase(std::string_view key);
    Result<std::optional<std::uint64_t>> Find(std::string_view key);
    // Calls `visit` with the value of each key from `start` up to (not including) `stop`, in key
    // order, reading the pages in place: what an index lookup needs, without a cursor.
    Status VisitRange(std::string_view start, std::optional<std::string_view> stop,
                      const std::function<void(std::uint64_t)> &visit);
    // The same, `visit` also given each key (valid only during the call).
    Status VisitRangeWithKeys(std::string_view start, std::optional<std::string_view> stop,
                              const std::function<void(std::string_view, std::uint64_t)> &visit);
    // The same, stopping when `visit` returns false.
    Status VisitRangeUntil(std::string_view start, std::optional<std::string_view> stop,
                           const std::function<bool(std::string_view, std::uint64_t)> &visit);
    // The same range in reverse key order (from the last key below `stop`), stopping when
    // `visit` returns false: a scan in descending order that stops at a LIMIT reads only what it
    // needs.
    Status VisitRangeBackward(std::string_view start, std::optional<std::string_view> stop,
                              const std::function<bool(std::string_view, std::uint64_t)> &visit);

    // A position in the tree, reading its entries in order. It holds a copy of one leaf, so the
    // tree must not change while one is in use, and it must not outlive this BTree object.
    class Cursor
    {
    public:
        Cursor(Cursor &&) noexcept = default;
        Cursor &operator=(Cursor &&) noexcept = default;
        Cursor(const Cursor &) = delete; // its keys point into its own copy of the leaf
        Cursor &operator=(const Cursor &) = delete;

        bool Valid() const noexcept { return at_ < entries_.size(); }
        // Valid until Next() moves to another leaf.
        std::string_view Key() const noexcept { return entries_[at_].first; }
        std::uint64_t Value() const noexcept { return entries_[at_].second; }
        Status Next();

    private:
        friend class BTree;
        explicit Cursor(BTree *tree) noexcept : tree_(tree) {}
        Status Load(PageId leaf);

        BTree *tree_;
        std::vector<std::byte> leaf_; // a copy of the leaf's page, which the keys point into
        std::vector<std::pair<std::string_view, std::uint64_t>> entries_;
        std::size_t at_ = 0;
        PageId next_;
    };

    // The first entry whose key is `key` or more.
    Result<Cursor> Seek(std::string_view key);
    Result<Cursor> First();

    // Every entry gone; every page but the root freed.
    Status Clear();
    // Every page freed, the root too. The tree must not be used afterwards.
    Status Drop();

    // For tests: the number of entries, after checking the whole structure (keys in order within
    // and across nodes, separators bounding their children, every leaf at one depth, sibling
    // links in order, nodes at least a quarter full except the root). kCorruption if not.
    Result<std::uint64_t> Check();
    // For tests: how many levels the tree has (1: the root is a leaf).
    Result<int> Height();

private:
    static constexpr std::size_t kNodeHeader = 24;
    // The tree's last leaf, its last key (the tree's largest) and where its entries end, known
    // since an insert put that key there: a key past it (keys arriving in order, as bulk loads
    // and logs do) is appended there without a descent, and a lookup past it finds nothing. Each
    // use checks the page (still the last leaf, with as many entries); any other change to the
    // tree forgets it.
    struct LastLeaf
    {
        bool known = false;
        PageId page;
        std::string key;
        std::size_t end = 0;
        std::size_t count = 0;
    };
    // Whether last_ still describes its page; forgets it if not.
    bool LastLeafHolds(std::span<const std::byte> page);
    static constexpr std::size_t kLeafEntryOverhead = 2 + 8;
    static constexpr std::size_t kInternalEntryOverhead = 2 + 4;

    // A node as read from its page.
    struct Node
    {
        bool leaf = true;
        PageId link; // leaf: right sibling; internal: leftmost child
        std::vector<std::string> keys;
        std::vector<std::uint64_t> values; // leaf: values; internal: child page numbers
        std::uint16_t key_length_hint = 0; // as read (btree.cpp); WriteNode sets its own
    };

    BTree(Pager &pager, PageId root) noexcept : pager_(&pager), root_(root) {}

    Result<Node> ReadNode(PageId page);
    // The leaf a lookup of `key` reaches, found by reading the nodes on the way in place (no
    // decoding into a Node): what Find and Seek use.
    Result<PageId> LeafFor(std::string_view key);
    // Where `key` is or would go in its leaf, for changing the leaf's page in place.
    struct InPlace
    {
        PageId leaf;
        bool rightmost = false; // the tree's last leaf
        bool found = false;
        std::size_t offset = 0; // the byte where its entry is or would start
        std::size_t end = 0;    // the byte after the last entry
        std::size_t used = 0;   // the entries' bytes (Bytes() of the node)
        std::size_t count = 0;
    };
    Result<InPlace> FindInLeaf(std::string_view key);
    template <typename Visit>
    Status VisitEntries(std::string_view start, std::optional<std::string_view> stop,
                        const Visit &visit);
    Status WriteNode(PageId page, const Node &node);
    std::size_t Usable() const noexcept;
    std::size_t Bytes(const Node &node) const noexcept;
    // A leaf entry's bytes besides its key: its length, and its value unless the key holds it.
    std::size_t LeafOverhead() const noexcept { return keyed_ ? 2 : kLeafEntryOverhead; }
    bool Fits(const Node &node) const noexcept { return Bytes(node) <= Usable(); }
    bool Underfull(const Node &node) const noexcept { return Bytes(node) < Usable() / 4; }

    // The pages from the root to the leaf where `key` belongs, with the child index taken at
    // each internal node.
    struct Step
    {
        PageId page;
        Node node;
        std::size_t child = 0;
    };
    Result<std::vector<Step>> Descend(std::string_view key);

    // Writes path[level]'s node, splitting it (and its parents) if it no longer fits. With
    // `appending`, the change was a key past its last one in the last node.
    Status SplitAndWrite(std::vector<Step> &path, std::size_t level, bool appending = false);
    Status FixUnderflow(std::vector<Step> &path, std::size_t level);
    Status FreeSubtree(PageId page, bool keep);
    Status CheckNode(PageId page, int depth, int &leaf_depth, const std::string *low,
                     const std::string *high, std::vector<PageId> &leaves, std::uint64_t &count);

    Pager *pager_;
    PageId root_;
    bool keyed_ = false; // leaf keys end with their values (Create's keyed_values)
    LastLeaf last_;
};

} // namespace mapsql
