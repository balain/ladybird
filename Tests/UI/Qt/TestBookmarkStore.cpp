/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibDatabase/Database.h>
#include <LibFileSystem/FileSystem.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/FaviconStore.h>
#include <LibWebView/Utilities.h>
#include <UI/Qt/BookmarkRecords.h>
#include <UI/Qt/BookmarkStore.h>

#include <QTemporaryDir>

#if !defined(AK_OS_WINDOWS)
#    include <errno.h>
#    include <poll.h>
#    include <signal.h>
#    include <sqlite3.h>
#    include <sys/wait.h>
#    include <unistd.h>
#endif

using namespace Ladybird;
using BookmarkRecords::Record;

static URL::URL parse_url(StringView url)
{
    return URL::Parser::basic_parse(url).release_value();
}

static ByteString describe(Vector<BookmarkItem> const& items)
{
    StringBuilder builder;
    auto append = [&](auto& self, Vector<BookmarkItem> const& items) -> void {
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0)
                builder.append(' ');
            auto const& item = items[i];
            if (item.is_folder()) {
                builder.append(item.folder().title.value_or({}));
                builder.append('[');
                self(self, item.folder().children);
                builder.append(']');
            } else {
                builder.append(item.bookmark().title.value_or({}));
            }
        }
    };
    append(append, items);
    return builder.to_byte_string();
}

static constexpr auto DEFAULT_BOOKMARKS = "Ladybird Ladybird GitHub Ladybird Discord"sv;

TEST_CASE(order_keys_always_leave_room)
{
    // Keys for the end of a list keep growing in order.
    Vector<String> keys;
    Optional<String> previous;
    for (int i = 0; i < 200; ++i) {
        auto key = BookmarkRecords::order_key_between(previous.map([](auto const& key) { return key.bytes_as_string_view(); }), {});
        EXPECT(BookmarkRecords::is_valid_order_key(key));
        if (previous.has_value())
            EXPECT(BookmarkRecords::compare_order_keys(*previous, key) < 0);
        previous = key;
        keys.append(key);
    }

    // Inserting again and again at the front of a list, or between the same two keys, never runs out of room.
    auto low = keys[0];
    auto high = keys[1];
    for (int i = 0; i < 200; ++i) {
        auto front = BookmarkRecords::order_key_between({}, low.bytes_as_string_view());
        EXPECT(BookmarkRecords::is_valid_order_key(front));
        EXPECT(BookmarkRecords::compare_order_keys(front, low) < 0);
        low = front;

        auto middle = BookmarkRecords::order_key_between(keys[0].bytes_as_string_view(), high.bytes_as_string_view());
        EXPECT(BookmarkRecords::is_valid_order_key(middle));
        EXPECT(BookmarkRecords::compare_order_keys(keys[0], middle) < 0);
        EXPECT(BookmarkRecords::compare_order_keys(middle, high) < 0);
        high = middle;
    }

    EXPECT(!BookmarkRecords::is_valid_order_key(""sv));
    EXPECT(!BookmarkRecords::is_valid_order_key("A0"sv));
    EXPECT(!BookmarkRecords::is_valid_order_key("A-"sv));
}

static Record record(StringView id, Optional<StringView> parent, StringView order_key, bool is_folder = false)
{
    return {
        .id = MUST(String::from_utf8(id)),
        .deleted = false,
        .is_folder = is_folder,
        .title = MUST(String::from_utf8(id)),
        .url = is_folder ? Optional<URL::URL> {} : Optional<URL::URL> { parse_url("https://example.com/"sv) },
        .date_added = UnixDateTime::from_milliseconds_since_epoch(1),
        .last_modified = UnixDateTime::from_milliseconds_since_epoch(1),
        .parent_id = parent.map([](auto parent) { return MUST(String::from_utf8(parent)); }),
        .order_key = MUST(String::from_utf8(order_key)),
        .revision = { .counter = 1, .device = "aa"_string },
        .favicon_hash = {},
        .pending = false,
    };
}

TEST_CASE(the_tree_shows_whatever_the_records_add_up_to)
{
    HashMap<String, Record> records;
    auto add = [&](Record record) { records.set(record.id, move(record)); };

    add(record("a"sv, {}, "V"sv, true));
    add(record("b"sv, "a"sv, "V"sv));
    // Ties sort by ID.
    add(record("c"sv, "a"sv, "V"sv));
    // An item whose parent is missing, deleted or not a folder shows at the root.
    add(record("d"sv, "0"sv, "W"sv));
    add(record("e"sv, {}, "X"sv, true));
    records.find("e"sv)->value.deleted = true;
    add(record("f"sv, "e"sv, "Y"sv));
    add(record("1"sv, "b"sv, "Z"sv));
    EXPECT_EQ(describe(BookmarkRecords::build_tree(records)), "a[b c] d f 1"sv);

    // A cycle of folders shows its member with the lowest ID at the root, with the rest of the cycle inside it.
    add(record("7"sv, "8"sv, "V"sv, true));
    add(record("8"sv, "9"sv, "V"sv, true));
    add(record("9"sv, "7"sv, "V"sv, true));
    add(record("ab"sv, "8"sv, "V"sv));
    EXPECT_EQ(describe(BookmarkRecords::build_tree(records)), "7[9[8[ab]]] a[b c] d f 1"sv);
}

TEST_CASE(records_merge_by_revision)
{
    auto older = record("a"sv, {}, "V"sv);
    auto newer = older;
    newer.revision.counter = 2;
    newer.title = "Newer"_string;
    EXPECT(BookmarkRecords::wins_over(newer, older));
    EXPECT(!BookmarkRecords::wins_over(older, newer));

    // A tombstone wins over any live record, and ties break by device, then by content.
    auto tombstone = older;
    tombstone.deleted = true;
    EXPECT(BookmarkRecords::wins_over(tombstone, newer));
    auto other_device = newer;
    other_device.revision.device = "bb"_string;
    EXPECT(BookmarkRecords::wins_over(other_device, newer));
    auto other_content = newer;
    other_content.title = "Other"_string;
    EXPECT_NE(BookmarkRecords::wins_over(other_content, newer), BookmarkRecords::wins_over(newer, other_content));

    // A record survives the trip through its payload, and a payload for another ID is refused.
    auto payload = BookmarkRecords::serialize(newer);
    auto parsed = BookmarkRecords::parse("a"sv, payload);
    EXPECT(parsed.has_value());
    EXPECT_EQ(BookmarkRecords::serialize(*parsed), payload);
    EXPECT(!BookmarkRecords::parse("b"sv, payload).has_value());
    EXPECT(!BookmarkRecords::parse("a"sv, "{}"sv).has_value());
}

struct Profile {
    QTemporaryDir directory;
    NonnullOwnPtr<WebView::FaviconStore> favicon_store { WebView::FaviconStore::create() };

    Profile() { VERIFY(directory.isValid()); }

    ByteString path() const { return ByteString { directory.path().toUtf8().constData() }; }
    ByteString json_path() const { return ByteString::formatted("{}/Bookmarks.json", path()); }

    NonnullOwnPtr<BookmarkStore> open(bool with_database = true)
    {
        RefPtr<Database::Database> database;
        if (with_database)
            database = MUST(Database::Database::create(path(), "Bookmarks"sv));
        return BookmarkStore::create(json_path(), *favicon_store, move(database));
    }

    void write_json(StringView json)
    {
        MUST(WebView::write_json_file(json_path(), MUST(JsonValue::from_string(json))));
    }
};

TEST_CASE(a_new_profile_gets_the_default_bookmarks)
{
    Core::EventLoop event_loop;
    Profile profile;
    auto store = profile.open();
    EXPECT(store->can_sync());
    EXPECT_EQ(describe(store->root_items()), DEFAULT_BOOKMARKS);
    EXPECT(store->pending_records().is_empty());
    EXPECT(!FileSystem::exists(profile.json_path()));
}

TEST_CASE(the_database_takes_over_from_the_json_file_once)
{
    Core::EventLoop event_loop;
    Profile profile;
    profile.write_json(R"({"version":2,"items":[
        {"type":"bookmark","id":"x1","url":"https://ladybird.org/","title":"Ladybird","dateAdded":5},
        {"type":"folder","id":"11111111-1111-4111-8111-111111111111","title":"Folder","children":[
            {"type":"bookmark","id":"11111111-1111-4111-8111-111111111111","url":"https://example.com/","title":"Duplicate ID"},
            {"type":"bookmark","id":"22222222-2222-4222-8222-222222222222","url":"file:///notes","title":"Local"}
        ]},
        {"type":"bookmark","id":"33333333-3333-4333-8333-333333333333","url":"https://example.org/","title":"Org"}
    ]})"sv);

    {
        auto store = profile.open();
        EXPECT(store->can_sync());
        EXPECT_EQ(describe(store->root_items()), "Ladybird Folder[Duplicate ID Local] Org"sv);
        // The bookmark that matches a default takes the default's ID, so devices that migrate agree on it.
        EXPECT_EQ(store->root_items()[0].id, "00000000-0000-4000-8000-000000000001"sv);
        EXPECT_EQ(store->root_items()[0].date_added.milliseconds_since_epoch(), 5);
        // The duplicate ID got one of its own.
        auto const& folder = store->root_items()[1];
        EXPECT_NE(folder.folder().children[0].id, folder.id);
        EXPECT(!FileSystem::exists(profile.json_path()));
        EXPECT(FileSystem::exists(ByteString::formatted("{}.migrated", profile.json_path())));

        store->add_bookmark(parse_url("https://new.example/"sv), "New"_string, {});
    }

    // The next launch reads the database, and leaves the old file alone.
    profile.write_json(R"({"version":2,"items":[]})"sv);
    auto store = profile.open();
    EXPECT_EQ(describe(store->root_items()), "Ladybird Folder[Duplicate ID Local] Org New"sv);
    EXPECT(FileSystem::exists(ByteString::formatted("{}.migrated", profile.json_path())));
}

TEST_CASE(without_a_database_bookmarks_stay_in_the_json_file)
{
    Core::EventLoop event_loop;
    Profile profile;
    {
        auto store = profile.open(false);
        EXPECT(!store->can_sync());
        EXPECT(store->reason_it_cannot_sync().has_value());
        EXPECT(store->knows_every_favicon());
        store->add_bookmark(parse_url("https://new.example/"sv), "New"_string, {});
    }
    {
        auto store = profile.open(false);
        EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord New"sv);
    }

    // Once the database has taken over, a run without it changes nothing that lasts.
    {
        auto store = profile.open();
        EXPECT(store->can_sync());
        EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord New"sv);
    }
    {
        auto store = profile.open(false);
        EXPECT(!store->can_sync());
        EXPECT(!store->knows_every_favicon());
        EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord New"sv);
        store->add_bookmark(parse_url("https://lost.example/"sv), "Lost"_string, {});
        EXPECT(!FileSystem::exists(profile.json_path()));
    }
    auto store = profile.open();
    EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord New"sv);
}

TEST_CASE(changes_keep_their_order_and_last)
{
    Core::EventLoop event_loop;
    Profile profile;
    String folder;
    {
        auto store = profile.open();
        folder = store->add_folder("Folder"_string);
        store->add_bookmark(parse_url("https://a.example/"sv), "A"_string, {}, folder);
        store->add_bookmark(parse_url("https://b.example/"sv), "B"_string, {}, folder);
        store->add_bookmark(parse_url("https://c.example/"sv), "C"_string, {}, folder);
        EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord Folder[A B C]"sv);

        // Moving within a list counts the index from before the move.
        auto c = store->find_bookmark_by_url(parse_url("https://c.example/"sv))->id;
        store->move_item(c, folder, 0);
        auto a = store->find_bookmark_by_url(parse_url("https://a.example/"sv))->id;
        store->move_item(a, folder, 3);
        EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord Folder[C B A]"sv);

        // A folder can't move into itself or what it holds.
        store->move_item(folder, folder, 0);
        store->move_item("00000000-0000-4000-8000-000000000001"sv, {}, 4);
        EXPECT_EQ(describe(store->root_items()), "Ladybird GitHub Ladybird Discord Folder[C B A] Ladybird"sv);

        store->edit_folder(folder, "Renamed"_string);
        store->remove_item("00000000-0000-4000-8000-000000000002"sv);
        EXPECT(!store->pending_records().is_empty());
    }

    auto store = profile.open();
    EXPECT_EQ(describe(store->root_items()), "Ladybird Discord Renamed[C B A] Ladybird"sv);

    // Removing a folder removes what it holds.
    store->remove_item(folder);
    EXPECT_EQ(describe(store->root_items()), "Ladybird Discord Ladybird"sv);
    EXPECT(!store->find_bookmark_by_url(parse_url("https://a.example/"sv)).has_value());

    // An import gets IDs of its own.
    auto items = MUST(JsonValue::from_string(R"([{"type":"bookmark","id":"00000000-0000-4000-8000-000000000001","url":"https://i.example/","title":"I"}])"sv));
    store->import_items(items.as_array());
    EXPECT_EQ(describe(store->root_items()), "Ladybird Discord Ladybird Imported Bookmarks[I]"sv);
}

TEST_CASE(tied_order_keys_get_room_before_an_insert)
{
    Core::EventLoop event_loop;
    Profile profile;
    auto store = profile.open();

    // Two devices put bookmarks at the same place with the same key.
    auto tied = record("aaaa"sv, {}, "W"sv);
    tied.title = "Tied"_string;
    tied.revision = { .counter = 5, .device = "bb"_string };
    MUST(store->apply_pull("ab"sv, { .generation = 1, .version = 1 }, { tied }, false));
    EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Tied Ladybird Discord"sv);

    // Moving between them still lands between them.
    store->move_item("00000000-0000-4000-8000-000000000003"sv, {}, 2);
    EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord Tied"sv);
}

TEST_CASE(a_tree_too_deep_shows_its_lower_folders_at_the_root)
{
    // A chain of folders, each inside the one before, deeper than a tree may be.
    HashMap<String, Record> records;
    size_t const count = BookmarkRecords::MAXIMUM_DEPTH * 2 + 5;
    auto id_of = [](size_t i) { return MUST(String::formatted("{:x}", i + 1)); };
    for (size_t i = 0; i < count; ++i) {
        auto id = id_of(i);
        auto parent = i == 0 ? String {} : id_of(i - 1);
        auto folder = record(id, i == 0 ? Optional<StringView> {} : Optional<StringView> { parent }, "V"sv, true);
        records.set(folder.id, move(folder));
    }

    auto tree = BookmarkRecords::build_tree(records);
    size_t deepest = 0;
    size_t shown = 0;
    auto walk = [&](auto& self, Vector<BookmarkItem> const& items, size_t depth) -> void {
        for (auto const& item : items) {
            ++shown;
            deepest = max(deepest, depth);
            self(self, item.folder().children, depth + 1);
        }
    };
    walk(walk, tree, 1);
    EXPECT_EQ(shown, count);
    EXPECT_EQ(deepest, BookmarkRecords::MAXIMUM_DEPTH);
    // The chain breaks into three, each starting at the root.
    EXPECT_EQ(tree.size(), 3u);
}

TEST_CASE(titles_and_keys_stay_within_what_a_record_may_hold)
{
    Core::EventLoop event_loop;
    Profile profile;
    auto store = profile.open();

    // A long title is cut at a character boundary.
    StringBuilder long_title;
    long_title.append('a');
    for (size_t i = 0; i < BookmarkRecords::MAXIMUM_TITLE_LENGTH; ++i)
        long_title.append("é"sv);
    store->add_bookmark(parse_url("https://long.example/"sv), long_title.to_string_without_validation(), {});
    auto title = *store->find_bookmark_by_url(parse_url("https://long.example/"sv))->bookmark().title;
    EXPECT(title.bytes().size() <= BookmarkRecords::MAXIMUM_TITLE_LENGTH);
    EXPECT(Utf8View { title }.validate());
    EXPECT(all_of(store->pending_records(), [](auto const& record) { return BookmarkRecords::is_syncable(record); }));

    // Inserting between the same two bookmarks again and again keeps keys short.
    for (int i = 0; i < 600; ++i) {
        store->add_bookmark(parse_url("https://between.example/"sv), "Between"_string, {});
        store->move_item(store->root_items().last().id, {}, 1);
    }
    for (auto const& record : store->pending_records())
        EXPECT(record.order_key.bytes().size() <= BookmarkRecords::REBALANCE_ORDER_KEY_LENGTH);
    EXPECT_EQ(store->root_items().first().bookmark().title, "Ladybird"_string);
    EXPECT_EQ(store->root_items().size(), 604u);
    EXPECT_EQ(store->root_items()[601].bookmark().title, "Ladybird GitHub"_string);

    // Imports and migrations spread their keys out.
    auto keys = BookmarkRecords::spread_order_keys(5000);
    for (size_t i = 0; i < keys.size(); ++i) {
        EXPECT(BookmarkRecords::is_valid_order_key(keys[i]));
        EXPECT(keys[i].bytes().size() <= 3);
        if (i > 0)
            EXPECT(BookmarkRecords::compare_order_keys(keys[i - 1], keys[i]) < 0);
    }
}

TEST_CASE(bookmarks_saved_without_the_database_after_it_took_over_are_kept_aside)
{
    Core::EventLoop event_loop;
    Profile profile;
    auto migrated_path = ByteString::formatted("{}.migrated", profile.json_path());
    auto unmerged_path = ByteString::formatted("{}.unmerged", profile.json_path());

    // A new profile's database takes over without a JSON file, and leaves a mark that it did.
    {
        auto store = profile.open();
        EXPECT(FileSystem::exists(migrated_path));
    }
    // So a run without the database doesn't start a JSON file that the next run would drop.
    {
        auto store = profile.open(false);
        EXPECT(!store->knows_every_favicon());
        store->add_bookmark(parse_url("https://lost.example/"sv), "Lost"_string, {});
        EXPECT(!FileSystem::exists(profile.json_path()));
    }

    // A JSON file that turns up anyway, beside the mark, isn't the one that the database took over from.
    profile.write_json(R"({"version":2,"items":[{"type":"bookmark","id":"x","url":"https://kept.example/","title":"Kept"}]})"sv);
    {
        auto store = profile.open();
        EXPECT_EQ(describe(store->root_items()), DEFAULT_BOOKMARKS);
        EXPECT(!FileSystem::exists(profile.json_path()));
        EXPECT(FileSystem::exists(unmerged_path));
    }

    // Another one doesn't replace the first.
    profile.write_json(R"({"version":2,"items":[]})"sv);
    auto store = profile.open();
    EXPECT(FileSystem::exists(ByteString::formatted("{}.unmerged-2", profile.json_path())));
    EXPECT(MUST(WebView::read_json_file(unmerged_path)).serialized().contains("kept.example"sv));
}

TEST_CASE(pending_changes_put_tombstones_first_and_leave_unreadable_records_alone)
{
    Core::EventLoop event_loop;
    Profile profile;
    auto store = profile.open();

    store->add_bookmark(parse_url("https://a.example/"sv), "A"_string, {});
    store->remove_item("00000000-0000-4000-8000-000000000001"sv);
    auto pending = store->pending_records();
    EXPECT_EQ(pending.size(), 2u);
    EXPECT(pending[0].deleted);

    // A record that a newer version wrote, and this one can't read, keeps what the server has, even after a later edit
    // here, and a later launch.
    auto github = "00000000-0000-4000-8000-000000000002"_string;
    auto is_github = [&](auto const& record) { return record.id == github; };
    store->edit_bookmark(github, parse_url("https://github.com/LadybirdBrowser/ladybird"sv), "Edited"_string);
    MUST(store->apply_pull("ab"sv, { .generation = 1, .version = 1 }, {}, false, { github }));
    EXPECT(!any_of(store->pending_records(), is_github));
    store->edit_bookmark(github, parse_url("https://github.com/LadybirdBrowser/ladybird"sv), "Edited again"_string);
    MUST(store->apply_pull("ab"sv, { .generation = 1, .version = 2 }, {}, false));
    store = profile.open();
    EXPECT(!any_of(store->pending_records(), is_github));

    // Once a readable record replaces it, changes here go up again.
    auto readable = record(github, {}, "W"sv);
    readable.revision = { .counter = 1000, .device = "bb"_string };
    MUST(store->apply_pull("ab"sv, { .generation = 1, .version = 3 }, { readable }, false));
    store->edit_bookmark(github, parse_url("https://github.com/LadybirdBrowser/ladybird"sv), "Edited at last"_string);
    EXPECT(any_of(store->pending_records(), is_github));
}

TEST_CASE(a_folder_never_moves_into_a_folder_that_it_holds)
{
    Core::EventLoop event_loop;
    Profile profile;
    auto store = profile.open();

    // A chain of folders deep enough that its lowest folder shows at the root.
    Vector<String> folders;
    for (size_t i = 0; i <= BookmarkRecords::MAXIMUM_DEPTH; ++i)
        folders.append(store->add_folder("Folder"_string, folders.is_empty() ? Optional<String const&> {} : Optional<String const&> { folders.last() }));
    EXPECT(any_of(store->root_items(), [&](auto const& item) { return item.id == folders.last(); }));

    auto tree = describe(store->root_items());
    store->move_item(folders.first(), folders.last(), 0);
    EXPECT_EQ(describe(store->root_items()), tree);

    // Two devices that each moved a folder into the other leave a cycle, and moves into it still go through.
    auto a = record("aaaa"sv, "bbbb"sv, "V"sv, true);
    auto b = record("bbbb"sv, "aaaa"sv, "V"sv, true);
    a.revision.counter = b.revision.counter = 5000;
    MUST(store->apply_pull("ab"sv, { .generation = 1, .version = 1 }, { a, b }, false));
    store->move_item("00000000-0000-4000-8000-000000000001"sv, "bbbb"_string, 0);
    EXPECT(store->find_item_by_id("bbbb"sv)->folder().children.first().id == "00000000-0000-4000-8000-000000000001"sv);
}

TEST_CASE(a_new_database_beside_one_that_took_over_starts_from_its_file)
{
    Core::EventLoop event_loop;
    Profile profile;
    auto migrated_path = ByteString::formatted("{}.migrated", profile.json_path());
    profile.write_json(R"({"version":2,"items":[{"type":"bookmark","id":"x","url":"https://kept.example/","title":"Kept"}]})"sv);
    {
        auto store = profile.open();
        EXPECT_EQ(describe(store->root_items()), "Kept"sv);
    }
    auto migrated = MUST(WebView::read_json_file(migrated_path)).serialized();

    // The database goes, and the next one starts from the file that the first took over from, which stays as it was,
    // even beside a JSON file that a run without the database left.
    MUST(FileSystem::remove(ByteString::formatted("{}/Bookmarks.db", profile.path()), FileSystem::RecursionMode::Disallowed));
    profile.write_json(R"({"version":2,"items":[]})"sv);
    auto store = profile.open();
    EXPECT_EQ(describe(store->root_items()), "Kept"sv);
    EXPECT_EQ(MUST(WebView::read_json_file(migrated_path)).serialized(), migrated);
    EXPECT(!FileSystem::exists(profile.json_path()));
    EXPECT(FileSystem::exists(ByteString::formatted("{}.unmerged", profile.json_path())));
}

TEST_CASE(a_bookmark_that_stops_syncing_gets_a_new_id)
{
    Core::EventLoop event_loop;
    Profile profile;
    auto store = profile.open();

    auto id = "00000000-0000-4000-8000-000000000001"_string;
    EXPECT_EQ(store->edit_bookmark(id, parse_url("https://ladybird.org/"sv), "Same"_string), id);
    auto local_id = store->edit_bookmark(id, parse_url("file:///home/ladybird.html"sv), "Local"_string);
    EXPECT_NE(local_id, id);
    EXPECT(store->find_item_by_id(local_id).has_value());
    EXPECT(!store->find_item_by_id(id).has_value());
}

#if !defined(AK_OS_WINDOWS)
static int s_stall_signal_fd = -1;

// Tells the test process that the transaction got this far, and never returns.
static void stall_here(sqlite3_context*, int, sqlite3_value**)
{
    VERIFY(write(s_stall_signal_fd, "!", 1) == 1);
    for (;;)
        pause();
}

static int register_stall_here(sqlite3* database, char**, sqlite3_api_routines const*)
{
    return sqlite3_create_function(database, "stall_here", 0, SQLITE_UTF8, nullptr, stall_here, nullptr, nullptr);
}

// Runs `change` in another process, and kills that process once its transaction has written to `table`, before it
// commits.
static void kill_before_commit(Profile& profile, StringView table, Function<void(BookmarkStore&)> change)
{
    {
        auto database = MUST(Database::Database::create(profile.path(), "Bookmarks"sv));
        MUST(database->execute_raw(ByteString::formatted("CREATE TRIGGER StallWrites AFTER INSERT ON {} BEGIN SELECT stall_here(); END;", table)));
    }

    int pipe_fds[2];
    VERIFY(pipe(pipe_fds) == 0);
    auto child = fork();
    VERIFY(child >= 0);
    if (child == 0) {
        close(pipe_fds[0]);
        s_stall_signal_fd = pipe_fds[1];
        VERIFY(sqlite3_auto_extension(reinterpret_cast<void (*)()>(register_stall_here)) == SQLITE_OK);
        auto store = profile.open();
        VERIFY(write(pipe_fds[1], "o", 1) == 1);
        change(*store);
        _exit(0);
    }
    close(pipe_fds[1]);

    // The child opens the store, and then its change reaches the trigger. A child that ends first closes the pipe.
    auto read_signal = [&] {
        pollfd poll_fd { .fd = pipe_fds[0], .events = POLLIN, .revents = 0 };
        if (poll(&poll_fd, 1, 10'000) != 1)
            return '\0';
        char byte = 0;
        return read(pipe_fds[0], &byte, 1) == 1 ? byte : '\0';
    };
    auto opened = read_signal();
    auto stalled = read_signal();
    close(pipe_fds[0]);

    int status = 0;
    VERIFY(kill(child, SIGKILL) == 0 || errno == ESRCH);
    VERIFY(waitpid(child, &status, 0) == child);
    EXPECT_EQ(opened, 'o');
    EXPECT_EQ(stalled, '!');
    EXPECT(WIFSIGNALED(status));

    auto database = MUST(Database::Database::create(profile.path(), "Bookmarks"sv));
    MUST(database->execute_raw("DROP TRIGGER StallWrites;"));
}

static ByteString describe_pending(BookmarkStore const& store)
{
    StringBuilder builder;
    for (auto const& record : store.pending_records())
        builder.appendff("{}:{}:{} ", record.id, record.deleted, record.revision.counter);
    return builder.to_byte_string();
}

TEST_CASE(a_change_killed_before_it_commits_leaves_the_bookmarks_as_they_were)
{
    Core::EventLoop event_loop;
    Profile profile;
    String folder;
    ByteString tree;
    ByteString pending;
    {
        auto store = profile.open();
        folder = store->add_folder("Folder"_string);
        store->add_bookmark(parse_url("https://a.example/"sv), "A"_string, {}, folder);
        store->add_bookmark(parse_url("https://b.example/"sv), "B"_string, {}, folder);
        MUST(store->apply_pull("ab"sv, { .generation = 1, .version = 4 }, {}, false));
        tree = describe(store->root_items());
        pending = describe_pending(*store);
    }

    // Removing the folder writes a tombstone for it and for each bookmark that it holds, and then the counter, and the
    // process dies before they commit.
    kill_before_commit(profile, "BookmarkMeta"sv, [&](BookmarkStore& store) { store.remove_item(folder); });

    // The next launch finds the bookmarks, the changes still to go up, and how far sync read, as they were.
    auto store = profile.open();
    EXPECT_EQ(describe(store->root_items()), tree);
    EXPECT_EQ(describe_pending(*store), pending);
    EXPECT_EQ(store->sync_position("ab"sv)->version, 4);

    // The same change goes through now, and stays.
    store->remove_item(folder);
    EXPECT_EQ(describe(store->root_items()), DEFAULT_BOOKMARKS);
    auto tombstones = store->pending_records();
    EXPECT_EQ(tombstones.size(), 3u);
    EXPECT(all_of(tombstones, [](auto const& record) { return record.deleted; }));
    store = profile.open();
    EXPECT_EQ(describe(store->root_items()), DEFAULT_BOOKMARKS);
    EXPECT_EQ(store->pending_records().size(), 3u);
}

TEST_CASE(a_pull_killed_before_it_commits_leaves_the_bookmarks_and_the_position_as_they_were)
{
    Core::EventLoop event_loop;
    Profile profile;
    ByteString tree;
    ByteString pending;
    {
        auto store = profile.open();
        store->add_bookmark(parse_url("https://local.example/"sv), "Local"_string, {});
        MUST(store->apply_pull("ab"sv, { .generation = 1, .version = 1 }, {}, false));
        tree = describe(store->root_items());
        pending = describe_pending(*store);
    }

    // Another device's batch adds a bookmark and renames a default. Its records, the counter, and the position that the
    // batch reached are written, and the process dies before they commit.
    auto incoming = record("aaaa"sv, {}, "z"sv);
    incoming.revision = { .counter = 7000, .device = "bb"_string };
    auto rename = BookmarkRecords::default_records()[0];
    rename.title = "Renamed"_string;
    rename.revision = { .counter = 7001, .device = "bb"_string };
    Vector<Record> batch { incoming, rename };
    // The batch also holds a record that this version can't read, which is the last thing written.
    Vector<String> unreadable { "cccc"_string };
    kill_before_commit(profile, "BookmarkUnreadableRecords"sv, [&](BookmarkStore& store) {
        MUST(store.apply_pull("ab"sv, { .generation = 1, .version = 3 }, batch, false, unreadable));
    });

    auto store = profile.open();
    EXPECT_EQ(describe(store->root_items()), tree);
    EXPECT_EQ(describe_pending(*store), pending);
    EXPECT_EQ(store->sync_position("ab"sv)->version, 1);

    // Reading on from the position that the last launch saved brings the batch in.
    MUST(store->apply_pull("ab"sv, { .generation = 1, .version = 3 }, batch, false, unreadable));
    store = profile.open();
    EXPECT(describe(store->root_items()).starts_with("Renamed "sv));
    EXPECT(store->find_item_by_id("aaaa"sv).has_value());
    EXPECT_EQ(describe_pending(*store), pending);
    EXPECT_EQ(store->sync_position("ab"sv)->version, 3);
}
#endif

static Optional<String> bookmark_favicon(Ladybird::BookmarkStore const& bookmarks, URL::URL const& url)
{
    return bookmarks.find_bookmark_by_url(url).value().bookmark().favicon_hash;
}

TEST_CASE(loaded_and_imported_items_get_ids_of_their_own)
{
    QTemporaryDir directory;
    VERIFY(directory.isValid());
    ByteString path = qPrintable(directory.filePath("Bookmarks.json"));

    auto items = R"~~~([
        {"id":"a","type":"folder","title":"A","children":[{"id":"b","type":"bookmark","url":"https://one.example/"}]},
        {"id":"b","type":"folder","title":"B","children":[{"id":"a","type":"bookmark","url":"https://two.example/"}]},
        {"id":"","type":"folder","title":"C","children":[]}
    ])~~~"sv;
    auto json = MUST(String::formatted(R"~~~({{"version":2,"items":{}}})~~~", items));
    auto file = MUST(Core::File::open(path, Core::File::OpenMode::Write));
    MUST(file->write_until_depleted(json.bytes()));

    auto favicons = WebView::FaviconStore::create();
    auto bookmarks = Ladybird::BookmarkStore::create(path, *favicons);

    HashTable<String> ids;
    auto collect_ids = [&](auto& self, ReadonlySpan<Ladybird::BookmarkItem> items) -> void {
        for (auto const& item : items) {
            ids.set(item.id);
            if (item.is_folder())
                self(self, item.folder().children);
        }
    };
    collect_ids(collect_ids, bookmarks->root_items());
    EXPECT_EQ(ids.size(), 5u);
    EXPECT(!ids.contains(String {}));

    // The first item with an ID keeps it, so an import does not change the IDs of the items that were there before.
    EXPECT_EQ(bookmarks->find_item_by_id("a"sv)->folder().title, "A"_string);
    EXPECT_EQ(bookmarks->find_item_by_id("b"sv)->bookmark().url, parse_url("https://one.example/"sv));

    auto ids_before_import = move(ids);
    auto imported_items = MUST(JsonValue::from_string(items));
    bookmarks->import_items(imported_items.as_array());
    collect_ids(collect_ids, bookmarks->root_items());
    EXPECT_EQ(ids.size(), 11u);
    EXPECT(!ids.contains(String {}));
    for (auto const& id : ids_before_import)
        EXPECT(ids.contains(id));
}

TEST_CASE(editing_a_bookmark_replaces_the_favicon_for_a_new_page)
{
    auto favicons = WebView::FaviconStore::create();
    auto old_hash = favicons->add_favicon(MUST(ByteBuffer::copy("old site icon"sv.bytes()))).release_value();
    auto new_hash = favicons->add_favicon(MUST(ByteBuffer::copy("new page icon"sv.bytes()))).release_value();
    auto bookmarks = Ladybird::BookmarkStore::create({}, *favicons);

    auto old_page = parse_url("https://example.com/page"sv);
    auto old_page_fragment = parse_url("https://example.com/page#section"sv);
    auto old_icon_url = parse_url("https://example.com/favicon.ico"sv);
    auto new_page = parse_url("https://example.com/other"sv);
    auto uncached_page = parse_url("https://example.org/uncached"sv);

    bookmarks->add_bookmark(old_page, {}, {});
    bookmarks->update_favicon(old_page, old_hash, old_icon_url, {});
    auto id = bookmarks->find_bookmark_by_url(old_page).value().id;

    bookmarks->edit_bookmark(id, old_page_fragment, "Updated title"_string, {});
    EXPECT_EQ(bookmark_favicon(*bookmarks, old_page_fragment), old_hash);
    EXPECT(bookmarks->find_item_by_id(id).value().bookmark().favicon_is_site_fallback);

    bookmarks->edit_bookmark(id, new_page, {}, new_hash);
    EXPECT_EQ(bookmark_favicon(*bookmarks, new_page), new_hash);
    EXPECT(bookmarks->favicon_png(new_hash).has_value());
    EXPECT(!bookmarks->find_item_by_id(id).value().bookmark().favicon_is_site_fallback);

    bookmarks->edit_bookmark(id, uncached_page, {}, {});
    EXPECT(!bookmark_favicon(*bookmarks, uncached_page).has_value());
}

TEST_CASE(bookmark_favicons_match_all_page_and_redirect_urls)
{
    auto favicons = WebView::FaviconStore::create();
    auto hash = favicons->add_favicon(MUST(ByteBuffer::copy("page icon"sv.bytes()))).release_value();
    auto bookmarks = Ladybird::BookmarkStore::create({}, *favicons);

    auto page = parse_url("https://www.example.com/page?q=1"sv);
    auto fragment = parse_url("https://www.example.com/page?q=1#section"sv);
    auto redirect = parse_url("http://example.com/start"sv);
    auto bookmark_with_credentials = parse_url("https://user:password@www.example.com/page?q=1"sv);
    auto other_query = parse_url("https://www.example.com/page?q=2"sv);
    auto other_path = parse_url("https://www.example.com/other"sv);

    for (auto const& url : { page, fragment, redirect, bookmark_with_credentials, other_query, other_path })
        bookmarks->add_bookmark(url, {}, {});
    auto folder = bookmarks->add_folder("Folder"_string);
    bookmarks->add_bookmark(page, {}, {}, folder);

    auto icon_url = parse_url("https://www.example.com/page-icon.png"sv);
    Array redirect_sources { redirect };
    bookmarks->update_favicon(page, hash, icon_url, redirect_sources);

    for (auto const& url : { page, fragment, redirect, bookmark_with_credentials })
        EXPECT_EQ(bookmark_favicon(*bookmarks, url), hash);
    EXPECT_EQ(bookmarks->find_item_by_id(folder).value().folder().children[0].bookmark().favicon_hash, hash);
    EXPECT(!bookmark_favicon(*bookmarks, other_query).has_value());
    EXPECT(!bookmark_favicon(*bookmarks, other_path).has_value());
}

TEST_CASE(bookmark_root_favicons_are_refreshed_and_preserve_page_favicons)
{
    QTemporaryDir directory;
    VERIFY(directory.isValid());
    ByteString path = qPrintable(directory.filePath("Bookmarks.json"));
    auto favicons = WebView::FaviconStore::create();
    auto root_hash = favicons->add_favicon(MUST(ByteBuffer::copy("root icon"sv.bytes()))).release_value();
    auto new_root_hash = favicons->add_favicon(MUST(ByteBuffer::copy("new root icon"sv.bytes()))).release_value();
    auto page_hash = favicons->add_favicon(MUST(ByteBuffer::copy("page icon"sv.bytes()))).release_value();

    auto page = parse_url("https://www.example.com/page"sv);
    auto fallback_page = parse_url("http://example.com/fallback"sv);
    auto page_with_own_icon = parse_url("https://example.com/specific"sv);
    auto page_added_with_cached_root_icon = parse_url("https://example.com/added"sv);
    auto page_edited_with_cached_root_icon = parse_url("https://example.com/edited"sv);
    auto original_page_to_edit = parse_url("https://example.org/"sv);
    auto different_port = parse_url("https://example.com:8443/fallback"sv);
    auto different_host = parse_url("https://sub.example.com/fallback"sv);
    auto root_icon_url = parse_url("https://www.example.com/favicon.ico"sv);
    {
        auto bookmarks = Ladybird::BookmarkStore::create(path, *favicons);
        for (auto const& url : { fallback_page, different_port, different_host })
            bookmarks->add_bookmark(url, {}, {});
        bookmarks->add_bookmark(page_with_own_icon, {}, page_hash);

        auto parameterized_root_url = parse_url("https://www.example.com/favicon.ico?v=1"sv);
        bookmarks->update_favicon(page, root_hash, parameterized_root_url, {});
        EXPECT(!bookmark_favicon(*bookmarks, fallback_page).has_value());

        bookmarks->update_favicon(page, root_hash, root_icon_url, {});
        EXPECT_EQ(bookmark_favicon(*bookmarks, fallback_page), root_hash);

        bookmarks->add_bookmark(page_added_with_cached_root_icon, {}, root_hash, {}, true);
        bookmarks->add_bookmark(original_page_to_edit, {}, {});
        auto id = bookmarks->find_bookmark_by_url(original_page_to_edit)->id;
        bookmarks->edit_bookmark(id, page_edited_with_cached_root_icon, {}, root_hash, true);
    }

    auto bookmarks = Ladybird::BookmarkStore::create(path, *favicons);
    bookmarks->update_favicon(page, new_root_hash, root_icon_url, {});
    EXPECT_EQ(bookmark_favicon(*bookmarks, fallback_page), new_root_hash);
    EXPECT_EQ(bookmark_favicon(*bookmarks, page_added_with_cached_root_icon), new_root_hash);
    EXPECT_EQ(bookmark_favicon(*bookmarks, page_edited_with_cached_root_icon), new_root_hash);
    EXPECT_EQ(bookmark_favicon(*bookmarks, page_with_own_icon), page_hash);
    EXPECT(!bookmark_favicon(*bookmarks, different_port).has_value());
    EXPECT(!bookmark_favicon(*bookmarks, different_host).has_value());
}

static NonnullOwnPtr<Ladybird::BookmarkStore> create_store_with_nested_folders(QTemporaryDir const& directory, WebView::FaviconStore& favicons)
{
    VERIFY(directory.isValid());
    ByteString path = qPrintable(directory.filePath("Bookmarks.json"));

    auto bookmark = [](StringView id) {
        return MUST(String::formatted(R"~~~({{"id":"{}","type":"bookmark","url":"https://{}.example/"}})~~~", id, id));
    };
    auto folder = [](StringView id, String const& children) {
        return MUST(String::formatted(R"~~~({{"id":"{}","type":"folder","title":"{}","children":[{}]}})~~~", id, id, children));
    };
    auto bb = folder("bb"sv, bookmark("d"sv));
    auto aa = folder("aa"sv, MUST(String::formatted("{},{},{}", bookmark("b"sv), bb, bookmark("c"sv))));
    auto json = MUST(String::formatted(R"~~~({{"version":2,"items":[{},{},{},{}]}})~~~", bookmark("a"sv), aa, bookmark("e"sv), bookmark("f"sv)));

    auto file = MUST(Core::File::open(path, Core::File::OpenMode::Write));
    MUST(file->write_until_depleted(json.bytes()));
    return Ladybird::BookmarkStore::create(path, favicons);
}

static String describe_ids(ReadonlySpan<Ladybird::BookmarkItem> items)
{
    Vector<String> descriptions;
    for (auto const& item : items)
        descriptions.append(item.is_folder() ? MUST(String::formatted("{}({})", item.id, describe_ids(item.folder().children))) : item.id);
    return MUST(String::join(' ', descriptions));
}

class ChangeCounter final : public Ladybird::BookmarkStoreObserver {
public:
    using BookmarkStoreObserver::BookmarkStoreObserver;

    size_t count { 0 };

private:
    virtual void bookmarks_changed() override { ++count; }
};

TEST_CASE(moving_several_items_keeps_the_given_order_and_notifies_once)
{
    QTemporaryDir directory;
    auto favicons = WebView::FaviconStore::create();
    auto bookmarks = create_store_with_nested_folders(directory, *favicons);
    ChangeCounter changes { *bookmarks };
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "a aa(b bb(d) c) e f"sv);

    // The items come from different folders, and the index counts the ones that are moved from before it.
    bookmarks->move_items(Array { "a"_string, "d"_string, "f"_string }, {}, 3);
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "aa(b bb() c) e a d f"sv);
    EXPECT_EQ(changes.count, 1u);

    bookmarks->move_items(Array { "e"_string, "bb"_string }, "aa"_string, NumericLimits<size_t>::max());
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "aa(b c e bb()) a d f"sv);
    EXPECT_EQ(changes.count, 2u);

    auto reloaded = Ladybird::BookmarkStore::create(qPrintable(directory.filePath("Bookmarks.json")), *favicons);
    EXPECT_EQ(describe_ids(reloaded->root_items()), "aa(b c e bb()) a d f"sv);
}

TEST_CASE(moving_a_folder_along_with_items_in_it_keeps_them_in_it)
{
    QTemporaryDir directory;
    auto favicons = WebView::FaviconStore::create();
    auto bookmarks = create_store_with_nested_folders(directory, *favicons);

    bookmarks->move_items(Array { "b"_string, "bb"_string, "d"_string }, {}, 0);
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "b bb(d) a aa(c) e f"sv);
}

TEST_CASE(items_can_move_by_the_ids_that_the_store_returns)
{
    QTemporaryDir directory;
    auto favicons = WebView::FaviconStore::create();
    auto bookmarks = create_store_with_nested_folders(directory, *favicons);

    bookmarks->move_item(bookmarks->root_items()[0].id, {}, NumericLimits<size_t>::max());
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "aa(b bb(d) c) e f a"sv);

    bookmarks->move_item(bookmarks->root_items()[1].id, {}, 0);
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "e aa(b bb(d) c) f a"sv);
    bookmarks->move_item(bookmarks->root_items()[0].id, bookmarks->root_items()[1].id, 0);
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "aa(e b bb(d) c) f a"sv);
}

TEST_CASE(folders_cannot_move_into_themselves)
{
    QTemporaryDir directory;
    auto favicons = WebView::FaviconStore::create();
    auto bookmarks = create_store_with_nested_folders(directory, *favicons);
    ChangeCounter changes { *bookmarks };

    // None of the items move, rather than only the ones that could.
    bookmarks->move_items(Array { "a"_string, "aa"_string }, "bb"_string, 0);
    bookmarks->move_items(Array { "a"_string, "aa"_string }, "aa"_string, 0);
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "a aa(b bb(d) c) e f"sv);
    EXPECT_EQ(changes.count, 0u);
}

TEST_CASE(items_do_not_move_into_a_folder_that_no_longer_exists)
{
    QTemporaryDir directory;
    auto favicons = WebView::FaviconStore::create();
    auto bookmarks = create_store_with_nested_folders(directory, *favicons);
    bookmarks->remove_item("bb"_string);
    ChangeCounter changes { *bookmarks };

    bookmarks->move_item("b"_string, "bb"_string, 0);
    bookmarks->move_items(Array { "b"_string, "e"_string }, "bb"_string, 0);
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "a aa(b c) e f"sv);
    EXPECT_EQ(changes.count, 0u);
}

TEST_CASE(removing_several_items_notifies_once)
{
    QTemporaryDir directory;
    auto favicons = WebView::FaviconStore::create();
    auto bookmarks = create_store_with_nested_folders(directory, *favicons);
    ChangeCounter changes { *bookmarks };

    bookmarks->remove_items(Array { "a"_string, "bb"_string, "d"_string, "f"_string });
    EXPECT_EQ(describe_ids(bookmarks->root_items()), "aa(b c) e"sv);
    EXPECT_EQ(changes.count, 1u);

    bookmarks->remove_items(Array { "unknown"_string });
    EXPECT_EQ(changes.count, 1u);
}

TEST_CASE(batched_changes_persist_the_records_that_sync_needs)
{
    Core::EventLoop event_loop;
    Profile profile;
    String folder;
    Vector<String> ids;
    {
        auto store = profile.open();
        folder = store->add_folder("Folder"_string);
        for (auto name : Array { "A"sv, "B"sv, "C"sv }) {
            auto url = parse_url(MUST(String::formatted("https://{}.example/", name)));
            store->add_bookmark(url, MUST(String::from_utf8(name)), {});
            ids.append(store->find_bookmark_by_url(url)->id);
        }
        auto pending = store->pending_records();
        MUST(store->acknowledge("ab"sv, { .generation = 1, .version = 1 }, pending));
        EXPECT(store->pending_records().is_empty());

        ChangeCounter changes { *store };
        store->move_items(Array { ids[2], ids[0] }, folder, 0);
        EXPECT_EQ(changes.count, 1u);
        EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord Folder[C A] B"sv);
        EXPECT_EQ(store->pending_records().size(), 2u);
        for (auto const& record : store->pending_records()) {
            EXPECT_EQ(record.parent_id, folder);
            EXPECT(!record.deleted);
        }
    }
    {
        auto store = profile.open();
        EXPECT_EQ(describe(store->root_items()), "Ladybird Ladybird GitHub Ladybird Discord Folder[C A] B"sv);
        ChangeCounter changes { *store };
        store->remove_items(Array { folder, ids[0], ids[1] });
        EXPECT_EQ(changes.count, 1u);
        EXPECT_EQ(describe(store->root_items()), DEFAULT_BOOKMARKS);
        EXPECT_EQ(store->pending_records().size(), 4u);
        for (auto const& record : store->pending_records())
            EXPECT(record.deleted);
    }
    auto store = profile.open();
    EXPECT_EQ(describe(store->root_items()), DEFAULT_BOOKMARKS);
    EXPECT_EQ(store->pending_records().size(), 4u);
}
