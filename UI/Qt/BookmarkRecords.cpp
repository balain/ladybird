/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/QuickSort.h>
#include <AK/Random.h>
#include <AK/StringBuilder.h>
#include <LibURL/Parser.h>
#include <LibWebView/SyncCrypto.h>
#include <UI/Qt/BookmarkRecords.h>

namespace Ladybird::BookmarkRecords {

static constexpr auto ORDER_KEY_DIGITS = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"sv;
static constexpr int ORDER_KEY_BASE = 62;
static constexpr size_t MAXIMUM_ITEM_ID_LENGTH = 64;
static constexpr size_t MAXIMUM_DEVICE_LENGTH = 64;

bool is_valid_item_id(StringView id)
{
    return !id.is_empty() && id.length() <= MAXIMUM_ITEM_ID_LENGTH && all_of(id, [](char c) { return is_ascii_digit(c) || (c >= 'a' && c <= 'f') || c == '-'; });
}

Optional<String> clamp_title(Optional<String> title)
{
    if (!title.has_value() || title->bytes().size() <= MAXIMUM_TITLE_LENGTH)
        return title;
    auto bytes = title->bytes_as_string_view();
    size_t length = MAXIMUM_TITLE_LENGTH;
    // Back up to the start of a UTF-8 sequence.
    while (length > 0 && (static_cast<u8>(bytes[length]) & 0xc0) == 0x80)
        --length;
    return String::from_utf8_without_validation(bytes.substring_view(0, length).bytes());
}

static bool is_syncable_url(URL::URL const& url)
{
    return url.scheme().is_one_of("http"sv, "https"sv) && url.serialize().bytes().size() <= MAXIMUM_URL_LENGTH;
}

bool is_syncable(Record const& record)
{
    if (record.deleted)
        return true;
    if (record.title.has_value() && record.title->bytes().size() > MAXIMUM_TITLE_LENGTH)
        return false;
    if (!is_valid_order_key(record.order_key) || record.revision.counter > MAXIMUM_REVISION_COUNTER)
        return false;
    if (record.is_folder)
        return true;
    return record.url.has_value() && is_syncable_url(*record.url);
}

static int digit_value(char c)
{
    auto index = ORDER_KEY_DIGITS.find(c);
    return index.has_value() ? static_cast<int>(*index) : -1;
}

static char digit_character(int value)
{
    return ORDER_KEY_DIGITS[value];
}

bool is_valid_order_key(StringView key)
{
    // A key never ends in the lowest digit, so that there is always room before it.
    return !key.is_empty() && key.length() <= MAXIMUM_ORDER_KEY_LENGTH && all_of(key, [](char c) { return digit_value(c) >= 0; }) && key[key.length() - 1] != '0';
}

int compare_order_keys(StringView a, StringView b)
{
    auto length = min(a.length(), b.length());
    for (size_t i = 0; i < length; ++i) {
        if (a[i] != b[i])
            return static_cast<u8>(a[i]) < static_cast<u8>(b[i]) ? -1 : 1;
    }
    if (a.length() == b.length())
        return 0;
    return a.length() < b.length() ? -1 : 1;
}

// The midpoint of two keys, read as fractions in base 62, where a missing `after` is one.
static void append_midpoint(StringBuilder& builder, StringView before, Optional<StringView> after)
{
    if (after.has_value()) {
        // The digits that both keys share go into the result as they are.
        size_t shared = 0;
        while (shared < after->length() && (shared < before.length() ? before[shared] : '0') == (*after)[shared])
            ++shared;
        builder.append(after->substring_view(0, shared));
        before = shared < before.length() ? before.substring_view(shared) : ""sv;
        after = after->substring_view(shared);
    }

    while (true) {
        auto before_digit = before.is_empty() ? 0 : digit_value(before[0]);
        auto after_digit = after.has_value() ? digit_value((*after)[0]) : ORDER_KEY_BASE;
        if (after_digit - before_digit > 1) {
            builder.append(digit_character((before_digit + after_digit) / 2));
            return;
        }
        // The keys are a digit apart. The first digit of a longer `after` sorts between them on its own.
        if (after.has_value() && after->length() > 1) {
            builder.append((*after)[0]);
            return;
        }
        builder.append(digit_character(before_digit));
        before = before.is_empty() ? ""sv : before.substring_view(1);
        after = {};
    }
}

String order_key_between(Optional<StringView> before, Optional<StringView> after)
{
    VERIFY(!before.has_value() || !after.has_value() || compare_order_keys(*before, *after) < 0);

    StringBuilder builder;
    append_midpoint(builder, before.value_or(""sv), after);
    auto key = builder.to_byte_string();

    // A random digit at the end keeps two devices that add an item at the same place from choosing the same key.
    auto with_suffix = ByteString::formatted("{}{}", key, digit_character(1 + static_cast<int>(get_random_uniform(ORDER_KEY_BASE - 1))));
    if (!after.has_value() || compare_order_keys(with_suffix, *after) < 0)
        key = move(with_suffix);
    return MUST(String::from_byte_string(key));
}

Vector<String> spread_order_keys(size_t count)
{
    // Enough digits that `count` keys fit with a gap between each, and one more for room.
    size_t digits = 1;
    u64 capacity = ORDER_KEY_BASE;
    while (capacity <= count * 2 + 2) {
        ++digits;
        capacity *= ORDER_KEY_BASE;
    }

    Vector<String> keys;
    keys.ensure_capacity(count);
    for (size_t i = 0; i < count; ++i) {
        auto value = capacity * (i + 1) / (count + 1);
        StringBuilder builder;
        for (size_t d = 0; d < digits; ++d) {
            u64 place = 1;
            for (size_t p = d + 1; p < digits; ++p)
                place *= ORDER_KEY_BASE;
            builder.append(digit_character(static_cast<int>((value / place) % ORDER_KEY_BASE)));
        }
        // A key never ends in the lowest digit.
        auto key = builder.to_byte_string();
        while (key.ends_with('0'))
            key = key.substring(0, key.length() - 1);
        if (key.is_empty())
            key = "1";
        keys.append(MUST(String::from_byte_string(key)));
    }
    return keys;
}

ByteString serialize(Record const& record)
{
    JsonObject object;
    object.set("id"sv, record.id);
    if (record.deleted) {
        object.set("deleted"sv, true);
    } else {
        object.set("type"sv, record.is_folder ? "folder"sv : "bookmark"sv);
        if (record.title.has_value())
            object.set("title"sv, *record.title);
        if (!record.is_folder && record.url.has_value())
            object.set("url"sv, record.url->serialize());
        object.set("date_added"sv, record.date_added.milliseconds_since_epoch());
        if (record.parent_id.has_value())
            object.set("parent"sv, *record.parent_id);
        object.set("order"sv, record.order_key);
    }
    JsonArray revision;
    revision.must_append(record.revision.counter);
    revision.must_append(record.revision.device);
    object.set("revision"sv, move(revision));
    return object.serialized().to_byte_string();
}

static bool is_valid_device(StringView device)
{
    return device.length() <= MAXIMUM_DEVICE_LENGTH && all_of(device, [](char c) { return is_ascii_digit(c) || (c >= 'a' && c <= 'f'); });
}

Optional<Record> parse(StringView item_id, StringView payload)
{
    auto json = JsonValue::from_string(payload);
    if (json.is_error() || !json.value().is_object())
        return {};
    auto const& object = json.value().as_object();

    auto id = object.get_string("id"sv);
    if (!id.has_value() || *id != item_id || !is_valid_item_id(*id))
        return {};

    auto revision = object.get_array("revision"sv);
    if (!revision.has_value() || revision->size() != 2 || !revision->at(0).is_integer<i64>() || !revision->at(1).is_string())
        return {};
    auto counter = revision->at(0).as_integer<i64>();
    auto const& device = revision->at(1).as_string();
    if (counter < 0 || counter > MAXIMUM_REVISION_COUNTER || !is_valid_device(device))
        return {};

    Record record;
    record.id = id.release_value();
    record.revision = { .counter = counter, .device = device };

    if (object.get_bool("deleted"sv) == true) {
        record.deleted = true;
        return record;
    }

    auto type = object.get_string("type"sv);
    if (!type.has_value() || !type->is_one_of("bookmark"sv, "folder"sv))
        return {};
    record.is_folder = *type == "folder"sv;

    if (auto title = object.get_string("title"sv); title.has_value()) {
        if (title->bytes().size() > MAXIMUM_TITLE_LENGTH)
            return {};
        record.title = title.release_value();
    }

    if (!record.is_folder) {
        auto url_string = object.get_string("url"sv);
        if (!url_string.has_value())
            return {};
        auto url = URL::Parser::basic_parse(*url_string);
        if (!url.has_value() || !is_syncable_url(*url))
            return {};
        record.url = url.release_value();
    }

    auto date_added = object.get_integer<i64>("date_added"sv);
    if (!date_added.has_value())
        return {};
    record.date_added = UnixDateTime::from_milliseconds_since_epoch(*date_added);
    record.last_modified = record.date_added;

    if (auto parent = object.get_string("parent"sv); parent.has_value()) {
        if (!is_valid_item_id(*parent))
            return {};
        record.parent_id = parent.release_value();
    }

    auto order = object.get_string("order"sv);
    if (!order.has_value() || !is_valid_order_key(*order))
        return {};
    record.order_key = order.release_value();
    return record;
}

bool wins_over(Record const& incoming, Record const& existing)
{
    if (incoming.deleted != existing.deleted)
        return incoming.deleted;
    if (incoming.revision.counter != existing.revision.counter)
        return incoming.revision.counter > existing.revision.counter;
    if (auto comparison = compare_order_keys(incoming.revision.device, existing.revision.device); comparison != 0)
        return comparison > 0;
    auto incoming_payload = serialize(incoming);
    auto existing_payload = serialize(existing);
    auto incoming_hash = WebView::SyncCrypto::sha256(incoming_payload.bytes());
    auto existing_hash = WebView::SyncCrypto::sha256(existing_payload.bytes());
    return compare_order_keys(StringView { incoming_hash.bytes() }, StringView { existing_hash.bytes() }) > 0;
}

static BookmarkItem item_for(Record const& record)
{
    if (record.is_folder) {
        return {
            .id = record.id,
            .date_added = record.date_added,
            .last_modified = record.last_modified,
            .data = BookmarkItem::Folder { .title = record.title, .children = {} },
        };
    }
    return {
        .id = record.id,
        .date_added = record.date_added,
        .last_modified = record.last_modified,
        .data = BookmarkItem::Bookmark {
            .url = *record.url,
            .title = record.title,
            .favicon_hash = record.favicon_hash,
            .favicon_is_site_fallback = record.favicon_is_site_fallback,
        },
    };
}

Vector<BookmarkItem> build_tree(HashMap<String, Record> const& records)
{
    // Each item's parent as the tree shows it: its own, if that's a live folder, and otherwise the root.
    HashMap<String, Optional<String>> shown_parent;
    for (auto const& [id, record] : records) {
        if (!record.is_live() || (!record.is_folder && !record.url.has_value()))
            continue;
        Optional<String> parent;
        if (record.parent_id.has_value()) {
            auto parent_record = records.get(*record.parent_id);
            if (parent_record.has_value() && parent_record->is_live() && parent_record->is_folder)
                parent = record.parent_id;
        }
        shown_parent.set(id, move(parent));
    }

    // The root's children are listed under the empty ID, which no item has.
    auto key_of = [](Optional<String> const& parent) { return parent.value_or(String {}); };
    auto is_less = [](String const& a, String const& b) { return compare_order_keys(a, b) < 0; };

    HashMap<String, Vector<String>> children;
    for (auto const& [id, parent] : shown_parent)
        children.ensure(key_of(parent)).append(id);

    HashTable<String> reached;
    auto reach = [&](String const& start) {
        Vector<String> stack { start };
        while (!stack.is_empty()) {
            auto id = stack.take_last();
            if (reached.set(id) != HashSetResult::InsertedNewEntry)
                continue;
            if (auto list = children.get(id); list.has_value())
                stack.extend(*list);
        }
    };
    if (auto roots = children.get(String {}); roots.has_value()) {
        for (auto const& id : Vector<String> { *roots })
            reach(id);
    }

    // What's left hangs from a cycle of folders. The member of each cycle with the lowest ID moves to the root.
    while (reached.size() < shown_parent.size()) {
        Optional<String> start;
        for (auto const& [id, parent] : shown_parent) {
            if (!reached.contains(id) && (!start.has_value() || is_less(id, *start)))
                start = id;
        }
        HashTable<String> path;
        auto current = *start;
        while (path.set(current) == HashSetResult::InsertedNewEntry)
            current = *shown_parent.get(current).value();
        // `current` is on the cycle. Find its lowest member.
        auto lowest = current;
        for (auto member = *shown_parent.get(current).value(); member != current; member = *shown_parent.get(member).value()) {
            if (is_less(member, lowest))
                lowest = member;
        }
        children.ensure(key_of(shown_parent.get(lowest).value())).remove_first_matching([&](auto const& id) { return id == lowest; });
        shown_parent.set(lowest, Optional<String> {});
        children.ensure(String {}).append(lowest);
        reach(lowest);
    }

    // The children of a folder at the deepest level show at the root instead, and so on down.
    Vector<String> level;
    if (auto roots = children.get(String {}); roots.has_value())
        level = *roots;
    for (size_t depth = 1; !level.is_empty(); ++depth) {
        Vector<String> next_level;
        for (auto const& id : level) {
            auto list = children.get(id);
            if (!list.has_value())
                continue;
            if (depth < MAXIMUM_DEPTH) {
                next_level.extend(*list);
                continue;
            }
            auto moved = children.take(id).release_value();
            for (auto const& child : moved)
                shown_parent.set(child, Optional<String> {});
            children.ensure(String {}).extend(moved);
            // They start again at the top.
            next_level.extend(moved);
        }
        if (depth >= MAXIMUM_DEPTH)
            depth = 0;
        level = move(next_level);
    }

    auto build = [&](auto& self, String const& parent) -> Vector<BookmarkItem> {
        Vector<BookmarkItem> items;
        auto list = children.get(parent);
        if (!list.has_value())
            return items;
        auto ids = *list;
        quick_sort(ids, [&](String const& a, String const& b) {
            auto comparison = compare_order_keys(records.get(a)->order_key, records.get(b)->order_key);
            return comparison != 0 ? comparison < 0 : is_less(a, b);
        });
        for (auto const& id : ids) {
            auto item = item_for(*records.get(id));
            if (item.is_folder())
                item.folder().children = self(self, id);
            items.append(move(item));
        }
        return items;
    };
    return build(build, String {});
}

static void collect_descendants(Vector<BookmarkItem> const& items, Vector<String>& ids)
{
    for (auto const& item : items) {
        ids.append(item.id);
        if (item.is_folder())
            collect_descendants(item.folder().children, ids);
    }
}

static BookmarkItem const* find_in_tree(Vector<BookmarkItem> const& items, StringView id)
{
    for (auto const& item : items) {
        if (item.id == id)
            return &item;
        if (item.is_folder()) {
            if (auto const* found = find_in_tree(item.folder().children, id))
                return found;
        }
    }
    return nullptr;
}

Vector<String> descendants_of(Vector<BookmarkItem> const& tree, StringView folder_id)
{
    Vector<String> ids;
    if (auto const* folder = find_in_tree(tree, folder_id); folder && folder->is_folder())
        collect_descendants(folder->folder().children, ids);
    return ids;
}

Vector<Record> default_records()
{
    // Fixed IDs, dates and keys, and counter 0, so that every device's untouched defaults are the same records, and any
    // change to one wins over them.
    auto date_added = UnixDateTime::from_milliseconds_since_epoch(1'767'225'600'000);
    auto make = [&](StringView id, StringView url, StringView title, StringView order_key) {
        return Record {
            .id = MUST(String::from_utf8(id)),
            .deleted = false,
            .is_folder = false,
            .title = MUST(String::from_utf8(title)),
            .url = URL::Parser::basic_parse(url).release_value(),
            .date_added = date_added,
            .last_modified = date_added,
            .parent_id = {},
            .order_key = MUST(String::from_utf8(order_key)),
            .revision = { .counter = 0, .device = {} },
            .favicon_hash = {},
            .pending = false,
        };
    };
    return {
        make("00000000-0000-4000-8000-000000000001"sv, "https://ladybird.org/"sv, "Ladybird"sv, "V"sv),
        make("00000000-0000-4000-8000-000000000002"sv, "https://github.com/LadybirdBrowser/ladybird"sv, "Ladybird GitHub"sv, "W"sv),
        make("00000000-0000-4000-8000-000000000003"sv, "https://discord.com/invite/nvfjVJ4Svh"sv, "Ladybird Discord"sv, "X"sv),
    };
}

}
