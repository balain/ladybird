/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/HashMap.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibURL/URL.h>
#include <UI/Qt/BookmarkItem.h>

// The bookmarks as sync sees them: one flat record per bookmark or folder, or a tombstone where one was deleted. A
// record names its parent and its place among its siblings, so the tree is whatever the records add up to.
namespace Ladybird::BookmarkRecords {

// A revision orders the changes to one item. Each device stamps its changes with a counter that it keeps above every
// counter it has seen, and with an ID of its own that breaks ties.
struct Revision {
    i64 counter { 0 };
    String device;

    bool operator==(Revision const&) const = default;
};

struct Record {
    String id;
    bool deleted { false };
    bool is_folder { false };
    Optional<String> title;
    Optional<URL::URL> url;
    UnixDateTime date_added;
    UnixDateTime last_modified;
    Optional<String> parent_id;
    String order_key;
    Revision revision;

    // Only this device knows a bookmark's favicon. Changing it isn't a change to sync.
    Optional<String> favicon_hash;
    bool favicon_is_site_fallback { false };
    // A change that the sync server doesn't have yet.
    bool pending { false };

    bool is_live() const { return !deleted; }
};

// The limits of what a record may hold, which every device checks alike.
constexpr size_t MAXIMUM_TITLE_LENGTH = 4096;
constexpr size_t MAXIMUM_URL_LENGTH = 8192;
constexpr size_t MAXIMUM_ORDER_KEY_LENGTH = 256;
// Keys that grow past this length get their siblings new, short keys, far below the limit.
constexpr size_t REBALANCE_ORDER_KEY_LENGTH = 48;
constexpr i64 MAXIMUM_REVISION_COUNTER = 1ll << 52;
// Folders deeper than this show at the root instead, so that no tree is too deep to walk.
constexpr size_t MAXIMUM_DEPTH = 64;

// Item IDs are lowercase hexadecimal digits and hyphens, as UUIDs are.
bool is_valid_item_id(StringView);

// A title cut to the length that a record may hold, at a character boundary.
Optional<String> clamp_title(Optional<String>);

// Only bookmarks of web pages sync. The others stay on the device that has them.
bool is_syncable(Record const&);

// A key that sorts after `before` and before `after`. Either may be missing, for the start or the end of a list.
// `before` must sort before `after`.
String order_key_between(Optional<StringView> before, Optional<StringView> after);
bool is_valid_order_key(StringView);
// `count` keys in order, spread out so that each is short and has room around it.
Vector<String> spread_order_keys(size_t count);
// Keys compare by their bytes.
int compare_order_keys(StringView, StringView);

// The record as it goes to other devices: its ID, its revision, and, unless it's a tombstone, what it shows and where.
ByteString serialize(Record const&);
// The record that another device sent for an item, if it's a valid one.
Optional<Record> parse(StringView item_id, StringView payload);

// Whether `incoming` wins over `existing`: A tombstone wins over a live record, and otherwise the higher counter, the
// higher device, and the higher hash of the payload win, in that order.
bool wins_over(Record const& incoming, Record const& existing);

// The tree that the records add up to. An item whose parent is missing, deleted or not a folder shows at the root, and
// so does the member of a cycle of folders with the lowest ID. Siblings sort by order key and then by ID.
Vector<BookmarkItem> build_tree(HashMap<String, Record> const&);

// The IDs of the items that show inside a folder, however deep.
Vector<String> descendants_of(Vector<BookmarkItem> const& tree, StringView folder_id);

// The three bookmarks of a new profile. Every device makes them alike, so they're the same records everywhere until
// someone changes them.
Vector<Record> default_records();

}
