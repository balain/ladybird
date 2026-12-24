/*
 * Copyright (c) 2026, Tim Flynn <trflynn89@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/AnyOf.h>
#include <AK/Base64.h>
#include <AK/Enumerate.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/QuickSort.h>
#include <AK/Random.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibDatabase/ResultRow.h>
#include <LibFileSystem/FileSystem.h>
#include <LibURL/Parser.h>
#include <LibWebView/FaviconStore.h>
#include <LibWebView/SyncCrypto.h>
#include <LibWebView/URL.h>
#include <LibWebView/Utilities.h>
#include <UI/Qt/BookmarkStore.h>

namespace Ladybird {

static constexpr auto VERSION_KEY = "version"sv;
static constexpr auto ITEMS_KEY = "items"sv;
static constexpr auto TYPE_KEY = "type"sv;
static constexpr auto ID_KEY = "id"sv;
static constexpr auto URL_KEY = "url"sv;
static constexpr auto TITLE_KEY = "title"sv;
static constexpr auto FAVICON_KEY = "favicon"sv;
static constexpr auto FAVICON_HASH_KEY = "faviconHash"sv;
static constexpr auto FAVICON_IS_SITE_FALLBACK_KEY = "faviconIsSiteFallback"sv;
static constexpr auto CHILDREN_KEY = "children"sv;
static constexpr auto DATE_ADDED_KEY = "dateAdded"sv;
static constexpr auto LAST_MODIFIED_KEY = "lastModified"sv;

static constexpr auto TYPE_BOOKMARK = "bookmark"sv;
static constexpr auto TYPE_FOLDER = "folder"sv;

static Vector<BookmarkItem> parse_bookmark_items(JsonArray const& array)
{
    Vector<BookmarkItem> items;
    items.ensure_capacity(array.size());

    array.for_each([&](JsonValue const& value) {
        if (!value.is_object())
            return;
        auto const& object = value.as_object();

        auto id = object.get_string(ID_KEY);
        if (!id.has_value())
            return;

        auto type = object.get_string(TYPE_KEY);
        auto title = object.get_string(TITLE_KEY);

        auto date_added = UnixDateTime {};
        if (auto date_added_ms = object.get_integer<i64>(DATE_ADDED_KEY); date_added_ms.has_value())
            date_added = UnixDateTime::from_milliseconds_since_epoch(*date_added_ms);

        auto last_modified = UnixDateTime {};
        if (auto last_modified_ms = object.get_integer<i64>(LAST_MODIFIED_KEY); last_modified_ms.has_value())
            last_modified = UnixDateTime::from_milliseconds_since_epoch(*last_modified_ms);

        if (type == TYPE_BOOKMARK) {
            auto url_string = object.get_string(URL_KEY);
            if (!url_string.has_value())
                return;

            auto url = URL::Parser::basic_parse(*url_string);
            if (!url.has_value())
                return;

            auto favicon_hash = object.get_string(FAVICON_HASH_KEY).map([](auto hash) { return hash; });

            items.empend(
                id.release_value(),
                date_added,
                last_modified,
                BookmarkItem::Bookmark {
                    .url = url.release_value(),
                    .title = title.map([](auto title) { return title; }),
                    .favicon_hash = move(favicon_hash),
                    .favicon_is_site_fallback = object.get_bool(FAVICON_IS_SITE_FALLBACK_KEY).value_or(false),
                });
        } else if (type == TYPE_FOLDER) {
            Vector<BookmarkItem> children;
            if (auto children_array = object.get_array(CHILDREN_KEY); children_array.has_value())
                children = parse_bookmark_items(*children_array);

            items.empend(
                id.release_value(),
                date_added,
                last_modified,
                BookmarkItem::Folder {
                    .title = title.map([](auto title) { return title; }),
                    .children = move(children),
                });
        }
    });

    return items;
}

static JsonObject serialize_bookmark_item(BookmarkItem const& item, BookmarkStore::FaviconReader const& read_favicon)
{
    JsonObject object;
    object.set(ID_KEY, item.id);
    object.set(DATE_ADDED_KEY, item.date_added.milliseconds_since_epoch());
    object.set(LAST_MODIFIED_KEY, item.last_modified.milliseconds_since_epoch());

    item.data.visit(
        [&](BookmarkItem::Bookmark const& bookmark) {
            object.set(TYPE_KEY, TYPE_BOOKMARK);
            object.set(URL_KEY, bookmark.url.serialize());

            if (bookmark.title.has_value())
                object.set(TITLE_KEY, *bookmark.title);

            if (bookmark.favicon_hash.has_value()) {
                object.set(FAVICON_HASH_KEY, *bookmark.favicon_hash);
                if (bookmark.favicon_is_site_fallback)
                    object.set(FAVICON_IS_SITE_FALLBACK_KEY, true);

                if (read_favicon) {
                    if (auto favicon_png = read_favicon(*bookmark.favicon_hash); favicon_png.has_value()) {
                        if (auto favicon_base64_png = encode_base64(favicon_png->bytes()); !favicon_base64_png.is_error())
                            object.set(FAVICON_KEY, favicon_base64_png.release_value());
                    }
                }
            }
        },
        [&](BookmarkItem::Folder const& folder) {
            object.set(TYPE_KEY, TYPE_FOLDER);

            if (folder.title.has_value())
                object.set(TITLE_KEY, *folder.title);

            JsonArray children;
            children.ensure_capacity(folder.children.size());

            for (auto const& child : folder.children)
                children.must_append(serialize_bookmark_item(child, read_favicon));

            object.set(CHILDREN_KEY, move(children));
        });

    return object;
}

using BookmarkRecords::Record;

static constexpr u32 BOOKMARKS_SCHEMA_VERSION = 3u;
static constexpr size_t MAXIMUM_RECORDS = 1'000'000;
static constexpr size_t MAXIMUM_TEXT_LENGTH = 64 * KiB;
// Titles and URLs that only this device keeps may be longer than a record that syncs may hold.
static constexpr size_t MAXIMUM_LONG_TEXT_LENGTH = 32 * MiB;

struct BookmarkStore::Statements {
    AK_ALLOC_WITH_KMALLOC;

    Database::StatementID select_meta { 0 };
    Database::StatementID upsert_meta { 0 };
    Database::StatementID select_records { 0 };
    Database::StatementID upsert_record { 0 };
    Database::StatementID select_position { 0 };
    Database::StatementID upsert_position { 0 };
    Database::StatementID delete_positions { 0 };
    Database::StatementID select_unreadable { 0 };
    Database::StatementID insert_unreadable { 0 };
    Database::StatementID delete_unreadable { 0 };
    Database::StatementID delete_all_unreadable { 0 };
};

static ErrorOr<Database::MigrationOutcome> migrate_schema(Database::Database& database, Database::MigrationMode mode)
{
    auto migrations = to_array<Database::Migration>({
        {
            .version = 1u,
            .sql = R"#(
                CREATE TABLE IF NOT EXISTS BookmarkMeta (
                    singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
                    device TEXT NOT NULL,
                    counter INTEGER NOT NULL,
                    migrated INTEGER NOT NULL
                );
                CREATE TABLE IF NOT EXISTS BookmarkRecords (
                    item_id TEXT PRIMARY KEY,
                    deleted INTEGER NOT NULL,
                    is_folder INTEGER NOT NULL,
                    title TEXT,
                    url TEXT,
                    date_added INTEGER NOT NULL,
                    last_modified INTEGER NOT NULL,
                    parent_id TEXT,
                    order_key TEXT NOT NULL,
                    revision_counter INTEGER NOT NULL,
                    revision_device TEXT NOT NULL,
                    favicon_hash TEXT,
                    pending INTEGER NOT NULL
                );
                CREATE TABLE IF NOT EXISTS BookmarkSyncPositions (
                    group_id TEXT PRIMARY KEY,
                    generation INTEGER NOT NULL,
                    version INTEGER NOT NULL
                );
            )#"sv,
        },
        {
            .version = 2u,
            .sql = R"#(
                CREATE TABLE IF NOT EXISTS BookmarkUnreadableRecords (
                    item_id TEXT PRIMARY KEY
                );
            )#"sv,
        },
        {
            .version = BOOKMARKS_SCHEMA_VERSION,
            .sql = "ALTER TABLE BookmarkRecords ADD COLUMN favicon_is_site_fallback INTEGER NOT NULL DEFAULT 0;"sv,
        },
    });
    return database.migrate("Bookmarks"sv, migrations, mode);
}

static ErrorOr<BookmarkStore::Statements> prepare_statements(Database::Database& database)
{
    BookmarkStore::Statements statements;
    statements.select_meta = TRY(database.prepare_statement("SELECT device, counter, migrated FROM BookmarkMeta WHERE singleton = 1;"sv));
    statements.upsert_meta = TRY(database.prepare_statement(
        "INSERT OR REPLACE INTO BookmarkMeta (singleton, device, counter, migrated) VALUES (1, :device, :counter, :migrated);"sv));
    statements.select_records = TRY(database.prepare_statement(R"#(
        SELECT item_id, deleted, is_folder, title, url, date_added, last_modified, parent_id, order_key, revision_counter,
            revision_device, favicon_hash, favicon_is_site_fallback, pending
        FROM BookmarkRecords;
    )#"sv));
    statements.upsert_record = TRY(database.prepare_statement(R"#(
        INSERT OR REPLACE INTO BookmarkRecords (item_id, deleted, is_folder, title, url, date_added, last_modified, parent_id,
            order_key, revision_counter, revision_device, favicon_hash, favicon_is_site_fallback, pending)
        VALUES (:item_id, :deleted, :is_folder, :title, :url, :date_added, :last_modified, :parent_id, :order_key,
            :revision_counter, :revision_device, :favicon_hash, :favicon_is_site_fallback, :pending);
    )#"sv));
    statements.select_position = TRY(database.prepare_statement(
        "SELECT generation, version FROM BookmarkSyncPositions WHERE group_id = :group_id;"sv));
    statements.upsert_position = TRY(database.prepare_statement(
        "INSERT OR REPLACE INTO BookmarkSyncPositions (group_id, generation, version) VALUES (:group_id, :generation, :version);"sv));
    statements.delete_positions = TRY(database.prepare_statement("DELETE FROM BookmarkSyncPositions;"sv));
    statements.select_unreadable = TRY(database.prepare_statement("SELECT item_id FROM BookmarkUnreadableRecords;"sv));
    statements.insert_unreadable = TRY(database.prepare_statement("INSERT OR IGNORE INTO BookmarkUnreadableRecords (item_id) VALUES (:item_id);"sv));
    statements.delete_unreadable = TRY(database.prepare_statement("DELETE FROM BookmarkUnreadableRecords WHERE item_id = :item_id;"sv));
    statements.delete_all_unreadable = TRY(database.prepare_statement("DELETE FROM BookmarkUnreadableRecords;"sv));
    return statements;
}

static ByteString migrated_json_path(ByteString const& legacy_json_path)
{
    return ByteString::formatted("{}.migrated", legacy_json_path);
}

NonnullOwnPtr<BookmarkStore> BookmarkStore::create(ByteString legacy_json_path, WebView::FaviconStore& favicon_store, RefPtr<Database::Database> database)
{
    auto store = adopt_own(*new BookmarkStore(move(legacy_json_path), favicon_store));

    if (database) {
        if (auto result = store->open_database(*database); result.is_error()) {
            warnln("Unable to keep bookmarks in the database: {}", result.error());
            store->m_reason_it_cannot_sync = MUST(String::formatted("Bookmarks can't sync: {}", result.error()));
            store->m_database = nullptr;
            store->m_statements = nullptr;
            store->m_records.clear();
            store->load_without_database();
        }
    } else {
        store->m_reason_it_cannot_sync = "Bookmarks can't sync without the profile's database."_string;
        store->load_without_database();
    }

    store->rebuild_tree();
    store->read_missing_favicons();
    if (store->m_persistence == Persistence::Json && !FileSystem::exists(store->m_legacy_json_path))
        store->persist_json();
    return store;
}

BookmarkStore::BookmarkStore(ByteString legacy_json_path, WebView::FaviconStore& favicon_store)
    : m_legacy_json_path(move(legacy_json_path))
    , m_favicon_store(favicon_store)
{
}

BookmarkStore::~BookmarkStore() = default;

static ErrorOr<Record> read_record(Database::ResultRow& row)
{
    Record record;
    record.id = TRY(row.read_text("item_id"sv, MAXIMUM_TEXT_LENGTH));
    record.deleted = TRY(row.read_integer<i64>("deleted"sv)) != 0;
    record.is_folder = TRY(row.read_integer<i64>("is_folder"sv)) != 0;
    record.title = TRY(row.read_optional_text("title"sv, MAXIMUM_LONG_TEXT_LENGTH));
    if (auto url = TRY(row.read_optional_text("url"sv, MAXIMUM_LONG_TEXT_LENGTH)); url.has_value())
        record.url = URL::Parser::basic_parse(*url);
    record.date_added = UnixDateTime::from_milliseconds_since_epoch(TRY(row.read_integer<i64>("date_added"sv)));
    record.last_modified = UnixDateTime::from_milliseconds_since_epoch(TRY(row.read_integer<i64>("last_modified"sv)));
    record.parent_id = TRY(row.read_optional_text("parent_id"sv, MAXIMUM_TEXT_LENGTH));
    record.order_key = TRY(row.read_text("order_key"sv, MAXIMUM_TEXT_LENGTH));
    record.revision = {
        .counter = TRY(row.read_integer<i64>("revision_counter"sv)),
        .device = TRY(row.read_text("revision_device"sv, MAXIMUM_TEXT_LENGTH)),
    };
    record.favicon_hash = TRY(row.read_optional_text("favicon_hash"sv, MAXIMUM_TEXT_LENGTH));
    record.favicon_is_site_fallback = TRY(row.read_integer<i64>("favicon_is_site_fallback"sv)) != 0;
    record.pending = TRY(row.read_integer<i64>("pending"sv)) != 0;
    return record;
}

ErrorOr<void> BookmarkStore::open_database(NonnullRefPtr<Database::Database> database)
{
    // A database that a newer version made stays as it is.
    if (TRY(migrate_schema(database, Database::MigrationMode::CheckOnly)) == Database::MigrationOutcome::DatabaseTooNew)
        return Error::from_string_literal("The bookmarks database is newer than this version of Ladybird");
    if (TRY(migrate_schema(database, Database::MigrationMode::Apply)) != Database::MigrationOutcome::Success)
        return Error::from_string_literal("Unable to update the bookmarks database");

    m_database = database;
    m_statements = make<Statements>(TRY(prepare_statements(*database)));

    auto migrated = TRY(read_meta());
    if (!migrated) {
        TRY(migrate_legacy_bookmarks());
    } else {
        TRY(read_records());

        if (FileSystem::exists(m_legacy_json_path)) {
            auto migrated_path = migrated_json_path(m_legacy_json_path);
            if (!FileSystem::exists(migrated_path)) {
                // The database took over, but a crash came before the JSON file could step aside.
                if (auto result = Core::System::rename(m_legacy_json_path, migrated_path); result.is_error())
                    warnln("Unable to set the old bookmarks file aside: {}", result.error());
            } else {
                set_aside_unmerged_json();
            }
        }
    }

    m_persistence = Persistence::Database;
    return {};
}

void BookmarkStore::set_aside_unmerged_json()
{
    // A run that couldn't use the database kept its bookmarks in a new JSON file. They aren't in the database, so they
    // stay where someone can find them.
    auto unmerged_path = ByteString::formatted("{}.unmerged", m_legacy_json_path);
    for (size_t i = 2; FileSystem::exists(unmerged_path); ++i)
        unmerged_path = ByteString::formatted("{}.unmerged-{}", m_legacy_json_path, i);
    warnln("Bookmarks that were saved while the bookmarks database was unavailable are in {}", unmerged_path);
    if (auto result = Core::System::rename(m_legacy_json_path, unmerged_path); result.is_error())
        warnln("Unable to set the unmerged bookmarks file aside: {}", result.error());
}

ErrorOr<bool> BookmarkStore::read_meta()
{
    bool has_meta = false;
    bool migrated = false;
    TRY(m_database->try_execute_bound_statement(
        m_statements->select_meta,
        [](auto&) -> ErrorOr<void> { return {}; },
        [&](Database::ResultRow& row) -> ErrorOr<void> {
            has_meta = true;
            m_device = TRY(row.read_text("device"sv, MAXIMUM_TEXT_LENGTH));
            m_counter = TRY(row.read_integer<i64>("counter"sv));
            migrated = TRY(row.read_integer<i64>("migrated"sv)) != 0;
            return {};
        }));
    if (!has_meta)
        m_device = TRY(WebView::SyncCrypto::generate_id());
    return migrated;
}

ErrorOr<void> BookmarkStore::read_records()
{
    HashMap<String, Record> records;
    TRY(m_database->try_execute_bound_statement(
        m_statements->select_records,
        [](auto&) -> ErrorOr<void> { return {}; },
        [&](Database::ResultRow& row) -> ErrorOr<void> {
            if (records.size() >= MAXIMUM_RECORDS)
                return Error::from_string_literal("There are too many bookmarks");
            // One record that can't be read costs only that record.
            auto record = read_record(row);
            if (record.is_error()) {
                warnln("Unable to read a bookmark: {}", record.error());
                return {};
            }
            auto id = record.value().id;
            records.set(move(id), record.release_value());
            return {};
        }));
    HashTable<String> unreadable_ids;
    TRY(m_database->try_execute_bound_statement(
        m_statements->select_unreadable,
        [](auto&) -> ErrorOr<void> { return {}; },
        [&](Database::ResultRow& row) -> ErrorOr<void> {
            unreadable_ids.set(TRY(row.read_text("item_id"sv, MAXIMUM_TEXT_LENGTH)));
            return {};
        }));

    m_records = move(records);
    m_unreadable_ids = move(unreadable_ids);
    return {};
}

static Vector<BookmarkItem> read_legacy_items(ByteString const& path)
{
    auto json = WebView::read_json_file(path);
    if (json.is_error()) {
        warnln("Unable to read Ladybird bookmarks: {}", json.error());
        return {};
    }
    if (auto items = json.value().get_array(ITEMS_KEY); items.has_value())
        return parse_bookmark_items(*items);
    return {};
}

// The records of a tree of bookmarks from a JSON file, in its order. IDs that aren't valid, or that came before, get
// replaced. The first bookmark at the root that matches a default bookmark takes on that default's ID.
static HashMap<String, Record> records_from_tree(Vector<BookmarkItem> const& tree, String const& device)
{
    HashMap<String, Record> records;
    auto defaults = BookmarkRecords::default_records();

    HashMap<size_t, String> default_ids_by_index;
    for (auto const& default_record : defaults) {
        for (size_t i = 0; i < tree.size(); ++i) {
            auto const& item = tree[i];
            if (item.is_bookmark() && !default_ids_by_index.contains(i) && item.bookmark().url == default_record.url && item.bookmark().title == default_record.title) {
                default_ids_by_index.set(i, default_record.id);
                break;
            }
        }
    }
    auto is_default_id = [&](StringView id) { return any_of(defaults, [&](auto const& record) { return record.id == id; }); };

    auto add = [&](auto& self, Vector<BookmarkItem> const& items, Optional<String> const& parent_id, bool is_root) -> void {
        auto keys = BookmarkRecords::spread_order_keys(items.size());
        for (size_t i = 0; i < items.size(); ++i) {
            auto const& item = items[i];
            auto id = item.id;
            if (auto default_id = default_ids_by_index.get(i); is_root && default_id.has_value())
                id = *default_id;
            else if (!BookmarkRecords::is_valid_item_id(id) || records.contains(id) || is_default_id(id))
                id = generate_random_uuid();

            Record record {
                .id = id,
                .deleted = false,
                .is_folder = item.is_folder(),
                .title = BookmarkRecords::clamp_title(item.is_folder() ? item.folder().title : item.bookmark().title),
                .url = item.is_folder() ? Optional<URL::URL> {} : Optional<URL::URL> { item.bookmark().url },
                .date_added = item.date_added,
                .last_modified = item.last_modified,
                .parent_id = parent_id,
                .order_key = move(keys[i]),
                .revision = { .counter = 1, .device = device },
                .favicon_hash = item.is_folder() ? Optional<String> {} : item.bookmark().favicon_hash,
                .favicon_is_site_fallback = item.is_bookmark() && item.bookmark().favicon_is_site_fallback,
                .pending = false,
            };
            records.set(id, move(record));
            if (item.is_folder())
                self(self, item.folder().children, id, false);
        }
    };
    add(add, tree, {}, true);

    // Every profile started out with the defaults, so one that lacks a default removed it. Other devices learn that
    // from a tombstone, which wins over the default that they have.
    for (auto& default_record : defaults) {
        if (records.contains(default_record.id))
            continue;
        default_record.deleted = true;
        default_record.title = {};
        default_record.url = {};
        default_record.revision = { .counter = 1, .device = device };
        records.set(default_record.id, move(default_record));
    }
    return records;
}

ErrorOr<void> BookmarkStore::migrate_legacy_bookmarks()
{
    auto had_json = FileSystem::exists(m_legacy_json_path);
    auto migrated_path = migrated_json_path(m_legacy_json_path);
    // A database that's new beside a file that an earlier one took over from lost the bookmarks it had. That file is the
    // best copy left, so it stays, and the bookmarks start from it.
    auto recovers_from_migrated = !m_legacy_json_path.is_empty() && FileSystem::exists(migrated_path);
    if (recovers_from_migrated) {
        warnln("The bookmarks database is new, so bookmarks start again from {}", migrated_path);
        // A JSON file beside it came later, from a run that couldn't use the database.
        if (had_json)
            set_aside_unmerged_json();
        m_counter = max<i64>(m_counter, 1);
        m_records = records_from_tree(read_legacy_items(migrated_path), m_device);
    } else if (had_json) {
        auto json = TRY(WebView::read_json_file(m_legacy_json_path));
        Vector<BookmarkItem> tree;
        if (auto items = json.get_array(ITEMS_KEY); items.has_value())
            tree = parse_bookmark_items(*items);
        m_counter = max<i64>(m_counter, 1);
        m_records = records_from_tree(tree, m_device);
    } else {
        for (auto& record : BookmarkRecords::default_records())
            m_records.set(record.id, move(record));
    }

    // The records and the mark that migration finished commit together, which makes the database authoritative.
    TRY(m_database->transaction([&]() -> ErrorOr<void> {
        for (auto const& [id, record] : m_records)
            TRY(write_record(record));
        TRY(write_meta(true));
        return {};
    }));

    if (had_json && !recovers_from_migrated) {
        if (auto result = Core::System::rename(m_legacy_json_path, migrated_json_path(m_legacy_json_path)); result.is_error())
            warnln("Unable to set the old bookmarks file aside: {}", result.error());
    } else if (!m_legacy_json_path.is_empty() && !recovers_from_migrated) {
        // A file in place of the one the database would have taken over, so that a run that can't use the database
        // knows not to keep bookmarks in a JSON file that the next run would set aside.
        rebuild_tree();
        if (auto result = WebView::write_json_file(migrated_path, serialize_store()); result.is_error())
            warnln("Unable to mark the bookmarks as migrated: {}", result.error());
    }
    return {};
}

void BookmarkStore::load_without_database()
{
    m_device = MUST(WebView::SyncCrypto::generate_id());

    if (FileSystem::exists(m_legacy_json_path)) {
        m_records = records_from_tree(read_legacy_items(m_legacy_json_path), m_device);
        m_persistence = Persistence::Json;
        return;
    }

    // The database has the bookmarks, but this run can't use it. The file it took over from is better than nothing,
    // but writing to it would go nowhere.
    if (auto migrated_path = migrated_json_path(m_legacy_json_path); FileSystem::exists(migrated_path)) {
        m_records = records_from_tree(read_legacy_items(migrated_path), m_device);
        m_persistence = Persistence::Memory;
        return;
    }

    for (auto& record : BookmarkRecords::default_records())
        m_records.set(record.id, move(record));
    m_persistence = Persistence::Json;
}

ErrorOr<void> BookmarkStore::write_record(Record const& record)
{
    return m_database->try_execute_bound_statement(m_statements->upsert_record, [&](auto& bind) -> ErrorOr<void> {
        TRY(bind("item_id"sv, record.id));
        TRY(bind("deleted"sv, static_cast<i64>(record.deleted)));
        TRY(bind("is_folder"sv, static_cast<i64>(record.is_folder)));
        TRY(bind("title"sv, record.title));
        Optional<String> url;
        if (record.url.has_value())
            url = record.url->serialize();
        TRY(bind("url"sv, url));
        TRY(bind("date_added"sv, record.date_added));
        TRY(bind("last_modified"sv, record.last_modified));
        TRY(bind("parent_id"sv, record.parent_id));
        TRY(bind("order_key"sv, record.order_key));
        TRY(bind("revision_counter"sv, record.revision.counter));
        TRY(bind("revision_device"sv, record.revision.device));
        TRY(bind("favicon_hash"sv, record.favicon_hash));
        TRY(bind("favicon_is_site_fallback"sv, static_cast<i64>(record.favicon_is_site_fallback)));
        TRY(bind("pending"sv, static_cast<i64>(record.pending)));
        return {};
    });
}

ErrorOr<void> BookmarkStore::write_meta(bool migrated)
{
    return m_database->try_execute_bound_statement(m_statements->upsert_meta, [&](auto& bind) -> ErrorOr<void> {
        TRY(bind("device"sv, m_device));
        TRY(bind("counter"sv, m_counter));
        TRY(bind("migrated"sv, static_cast<i64>(migrated)));
        return {};
    });
}

ErrorOr<void> BookmarkStore::write_records(Vector<String> const& changed)
{
    return m_database->transaction([&]() -> ErrorOr<void> {
        for (auto const& id : changed) {
            if (auto record = m_records.get(id); record.has_value())
                TRY(write_record(*record));
        }
        TRY(write_meta(true));
        return {};
    });
}

void BookmarkStore::commit(Vector<String> const& changed)
{
    if (m_persistence == Persistence::Database) {
        if (auto result = write_records(changed); result.is_error()) {
            warnln("Unable to persist Ladybird bookmarks: {}", result.error());
            // Show what the database has, rather than a change that the next run wouldn't.
            auto reload = [&]() -> ErrorOr<void> {
                TRY(read_meta());
                return read_records();
            };
            if (auto reloaded = reload(); reloaded.is_error())
                warnln("Unable to read the bookmarks again: {}", reloaded.error());
        }
    }
    rebuild_tree();
    read_missing_favicons();
    if (m_persistence == Persistence::Json)
        persist_json();
    notify_observers();
}

void BookmarkStore::rebuild_tree()
{
    m_items = BookmarkRecords::build_tree(m_records);
}

Record& BookmarkStore::stamp(Record& record)
{
    // Counters stop where the records that hold them can still sync.
    m_counter = min(m_counter + 1, BookmarkRecords::MAXIMUM_REVISION_COUNTER);
    record.revision = { .counter = m_counter, .device = m_device };
    record.last_modified = UnixDateTime::now();
    record.pending = true;
    return record;
}

Record BookmarkStore::make_record(bool is_folder, Optional<String> const& parent_id, Optional<String> title, Optional<URL::URL> url)
{
    auto now = UnixDateTime::now();
    return {
        .id = generate_random_uuid(),
        .deleted = false,
        .is_folder = is_folder,
        .title = BookmarkRecords::clamp_title(move(title)),
        .url = move(url),
        .date_added = now,
        .last_modified = now,
        .parent_id = parent_id,
        .order_key = {},
        .revision = {},
        .favicon_hash = {},
        .pending = false,
    };
}

Vector<BookmarkItem> const* BookmarkStore::children_of(Optional<String> const& folder_id) const
{
    if (!folder_id.has_value())
        return &m_items;
    auto folder = find_item_by_id(*folder_id);
    if (!folder.has_value() || !folder->is_folder())
        return nullptr;
    return &folder->folder().children;
}

Optional<String> BookmarkStore::live_folder_id(Optional<String> const& folder_id) const
{
    if (!folder_id.has_value())
        return {};
    auto folder = find_item_by_id(*folder_id);
    if (!folder.has_value() || !folder->is_folder())
        return {};
    return folder->id;
}

String BookmarkStore::order_key_for(Optional<String> const& folder_id, size_t index, Optional<StringView> excluded_id, Vector<String>& changed)
{
    Vector<String> ids;
    if (auto const* siblings = children_of(folder_id)) {
        for (auto const& sibling : *siblings) {
            if (!excluded_id.has_value() || sibling.id != *excluded_id)
                ids.append(sibling.id);
        }
    }
    index = min(index, ids.size());

    auto key_at = [&](size_t i) -> String const& { return m_records.find(ids[i])->value.order_key; };
    auto view_at = [&](size_t i) -> Optional<StringView> {
        if (i >= ids.size())
            return {};
        return key_at(i).bytes_as_string_view();
    };

    // Siblings whose keys tie leave no room between them.
    auto is_tied = index > 0 && index < ids.size() && BookmarkRecords::compare_order_keys(key_at(index - 1), key_at(index)) >= 0;
    if (!is_tied) {
        auto key = BookmarkRecords::order_key_between(index > 0 ? view_at(index - 1) : Optional<StringView> {}, view_at(index));
        if (key.bytes().size() <= BookmarkRecords::REBALANCE_ORDER_KEY_LENGTH)
            return key;
    }

    // Keys grow as items go between the same two siblings again and again. Spread the siblings out instead.
    auto keys = BookmarkRecords::spread_order_keys(ids.size() + 1);
    for (size_t i = 0; i < ids.size(); ++i) {
        auto& record = m_records.find(ids[i])->value;
        auto const& new_key = keys[i < index ? i : i + 1];
        if (record.order_key == new_key)
            continue;
        record.order_key = new_key;
        stamp(record);
        if (!changed.contains_slow(ids[i]))
            changed.append(ids[i]);
    }
    return keys[index];
}

bool BookmarkStore::is_bookmarked(URL::URL const& url) const
{
    return find_bookmark_by_url(url).has_value();
}

static Optional<String> to_owned(Optional<String const&> id)
{
    if (!id.has_value())
        return {};
    return String { *id };
}

static Optional<BookmarkItem const&> find_bookmark_by_url_impl(ReadonlySpan<BookmarkItem> items, URL::URL const& url)
{
    for (auto const& item : items) {
        if (item.is_bookmark() && item.bookmark().url == url)
            return item;

        if (item.is_folder()) {
            if (auto found = find_bookmark_by_url_impl(item.folder().children, url); found.has_value())
                return found;
        }
    }

    return {};
}

Optional<BookmarkItem const&> BookmarkStore::find_bookmark_by_url(URL::URL const& url) const
{
    return find_bookmark_by_url_impl(m_items, url);
}

static Optional<BookmarkItem const&> find_item_by_id_impl(ReadonlySpan<BookmarkItem> items, StringView id)
{
    for (auto const& item : items) {
        if (item.id == id)
            return item;

        if (item.is_folder()) {
            if (auto found = find_item_by_id_impl(item.folder().children, id); found.has_value())
                return found;
        }
    }

    return {};
}

Optional<BookmarkItem const&> BookmarkStore::find_item_by_id(StringView id) const
{
    return find_item_by_id_impl(m_items, id);
}

size_t BookmarkStore::child_count(Optional<String> const& folder_id) const
{
    auto const* children = children_of(folder_id);
    return children ? children->size() : 0;
}

void BookmarkStore::add_bookmark(URL::URL url, Optional<String> title, Optional<String> favicon_hash, Optional<String const&> target_folder_id, bool favicon_is_site_fallback)
{
    if (favicon_hash.has_value())
        cache_favicon(*favicon_hash);

    Vector<String> changed;
    auto parent_id = live_folder_id(to_owned(target_folder_id));
    auto record = make_record(false, parent_id, move(title), move(url));
    record.favicon_hash = move(favicon_hash);
    record.favicon_is_site_fallback = record.favicon_hash.has_value() && favicon_is_site_fallback;
    record.order_key = order_key_for(parent_id, child_count(parent_id), {}, changed);
    stamp(record);

    changed.append(record.id);
    m_records.set(record.id, move(record));
    commit(changed);
}

String BookmarkStore::add_folder(Optional<String> title, Optional<String const&> target_folder_id)
{
    Vector<String> changed;
    auto parent_id = live_folder_id(to_owned(target_folder_id));
    auto record = make_record(true, parent_id, move(title), {});
    record.order_key = order_key_for(parent_id, child_count(parent_id), {}, changed);
    stamp(record);

    auto id = record.id;
    changed.append(id);
    m_records.set(id, move(record));
    commit(changed);
    return id;
}

void BookmarkStore::add_items(Vector<BookmarkItem> const& items, Optional<String> const& parent_id, Vector<String>& changed)
{
    auto keys = BookmarkRecords::spread_order_keys(items.size());
    for (auto [i, item] : enumerate(items)) {
        auto record = make_record(item.is_folder(), parent_id, item.is_folder() ? item.folder().title : item.bookmark().title,
            item.is_folder() ? Optional<URL::URL> {} : Optional<URL::URL> { item.bookmark().url });
        if (item.date_added.milliseconds_since_epoch() != 0)
            record.date_added = item.date_added;
        if (item.is_bookmark()) {
            record.favicon_hash = item.bookmark().favicon_hash;
            record.favicon_is_site_fallback = item.bookmark().favicon_is_site_fallback;
        }
        record.order_key = move(keys[i]);
        stamp(record);

        auto id = record.id;
        changed.append(id);
        m_records.set(id, move(record));
        if (item.is_folder())
            add_items(item.folder().children, id, changed);
    }
}

void BookmarkStore::import_items(JsonArray const& items_array)
{
    auto imported_items = parse_bookmark_items(items_array);
    if (imported_items.is_empty())
        return;

    // Imported items get IDs of their own, so that importing the same file twice gives two copies.
    Vector<String> changed;
    auto folder = make_record(true, {}, "Imported Bookmarks"_string, {});
    folder.order_key = order_key_for({}, m_items.size(), {}, changed);
    stamp(folder);
    auto folder_id = folder.id;
    changed.append(folder_id);
    m_records.set(folder_id, move(folder));
    add_items(imported_items, folder_id, changed);

    commit(changed);
}

String BookmarkStore::edit_bookmark(StringView id, URL::URL url, Optional<String> title, Optional<String> favicon_hash, bool favicon_is_site_fallback)
{
    auto it = m_records.find(id);
    if (it == m_records.end() || !it->value.is_live() || it->value.is_folder)
        return String::from_utf8_without_validation(id.bytes());
    auto& record = it->value;

    Vector<String> changed;
    auto was_syncable = BookmarkRecords::is_syncable(record);
    if (!record.url.has_value() || !record.url->equals(url, URL::ExcludeFragment::Yes)) {
        if (favicon_hash.has_value())
            cache_favicon(*favicon_hash);
        record.favicon_hash = move(favicon_hash);
        record.favicon_is_site_fallback = record.favicon_hash.has_value() && favicon_is_site_fallback;
    }
    record.url = move(url);
    record.title = BookmarkRecords::clamp_title(move(title));

    if (was_syncable && !BookmarkRecords::is_syncable(record)) {
        // Other devices can't have the bookmark as it is now, so they lose it, and it stays here under a new ID.
        auto local = record;
        local.id = generate_random_uuid();
        stamp(local);
        changed.append(local.id);

        record.deleted = true;
        record.title = {};
        record.url = {};
        record.favicon_hash = {};
        record.favicon_is_site_fallback = false;
        stamp(record);
        changed.append(record.id);

        auto local_id = local.id;
        m_records.set(local_id, move(local));
        commit(changed);
        return local_id;
    }
    stamp(record);
    changed.append(record.id);
    auto record_id = record.id;
    commit(changed);
    return record_id;
}

void BookmarkStore::edit_folder(StringView id, Optional<String> title)
{
    auto it = m_records.find(id);
    if (it == m_records.end() || !it->value.is_live() || !it->value.is_folder)
        return;

    it->value.title = BookmarkRecords::clamp_title(move(title));
    stamp(it->value);
    commit({ it->value.id });
}

// Takes the items with the given IDs out of the tree. An item inside of a folder that is taken stays in that folder.
static HashMap<String, BookmarkItem> take_items(Vector<BookmarkItem>& items, OrderedHashTable<String> const& ids)
{
    HashMap<String, BookmarkItem> taken_items;

    auto take_items_from = [&](auto& self, Vector<BookmarkItem>& list) -> void {
        list.remove_all_matching([&](BookmarkItem& item) {
            if (!ids.contains(item.id))
                return false;
            auto id = item.id;
            taken_items.set(move(id), move(item));
            return true;
        });

        for (auto& item : list) {
            if (item.is_folder())
                self(self, item.folder().children);
        }
    };
    take_items_from(take_items_from, items);

    return taken_items;
}

static OrderedHashTable<String> to_id_set(ReadonlySpan<String> ids)
{
    OrderedHashTable<String> id_set;
    for (auto const& id : ids)
        id_set.set(id);
    return id_set;
}

void BookmarkStore::remove_item(StringView id)
{
    auto owned_id = String::from_utf8_without_validation(id.bytes());
    remove_items({ &owned_id, 1 });
}

void BookmarkStore::remove_items(ReadonlySpan<String> ids)
{
    Vector<String> removed;
    for (auto const& id : ids) {
        if (!find_item_by_id(id).has_value())
            continue;
        if (!removed.contains_slow(id))
            removed.append(id);
        for (auto const& descendant : BookmarkRecords::descendants_of(m_items, id)) {
            if (!removed.contains_slow(descendant))
                removed.append(descendant);
        }
    }
    if (removed.is_empty())
        return;

    for (auto const& id : removed) {
        auto& record = m_records.find(id)->value;
        record.deleted = true;
        record.title = {};
        record.url = {};
        record.favicon_hash = {};
        record.favicon_is_site_fallback = false;
        stamp(record);
    }
    commit(removed);
}

static bool is_descendant_of(BookmarkItem const& ancestor, StringView descendant_id)
{
    if (!ancestor.is_folder())
        return false;

    for (auto const& child : ancestor.folder().children) {
        if (child.id == descendant_id)
            return true;
        if (is_descendant_of(child, descendant_id))
            return true;
    }

    return false;
}

void BookmarkStore::move_item(StringView id, Optional<String const&> target_folder_id, size_t index)
{
    auto owned_id = String::from_utf8_without_validation(id.bytes());
    move_items({ &owned_id, 1 }, target_folder_id, index);
}

void BookmarkStore::move_items(ReadonlySpan<String> ids, Optional<String const&> target_folder_id, size_t index)
{
    // IDs can refer to items in the tree, which is rebuilt during the move.
    auto id_set = to_id_set(ids);
    auto parent_id = to_owned(target_folder_id);
    if (parent_id.has_value()) {
        auto target = find_item_by_id(*parent_id);
        if (!target.has_value() || !target->is_folder())
            return;
        for (auto const& id : id_set) {
            if (id == *parent_id)
                return;
            if (auto item = find_item_by_id(id); item.has_value() && is_descendant_of(*item, *parent_id))
                return;
        }
    }

    // Stored parents can differ from the visible tree after a depth limit or a concurrent move.
    HashTable<String> visited;
    for (auto ancestor = parent_id; ancestor.has_value() && visited.set(*ancestor) == HashSetResult::InsertedNewEntry;) {
        if (id_set.contains(*ancestor))
            return;
        auto record = m_records.get(*ancestor);
        if (!record.has_value())
            break;
        ancestor = record->parent_id;
    }

    auto const* original_list = children_of(parent_id);
    VERIFY(original_list);
    index = min(index, original_list->size());
    for (auto const& item : original_list->span().trim(index)) {
        if (id_set.contains(item.id))
            --index;
    }

    // Taking a folder keeps any selected descendants inside it.
    auto moved_items = take_items(m_items, id_set);
    if (moved_items.is_empty())
        return;
    Vector<String> moved_ids;
    for (auto const& id : id_set) {
        if (moved_items.contains(id))
            moved_ids.append(id);
    }

    // Reserve positions for the entire batch. Rebalancing also stamps any existing siblings whose keys change.
    Vector<String> sibling_ids;
    for (auto const& item : *children_of(parent_id))
        sibling_ids.append(item.id);
    index = min(index, sibling_ids.size());
    Vector<String> changed;
    Optional<StringView> before;
    Optional<StringView> after;
    if (index > 0)
        before = m_records.find(sibling_ids[index - 1])->value.order_key.bytes_as_string_view();
    if (index < sibling_ids.size())
        after = m_records.find(sibling_ids[index])->value.order_key.bytes_as_string_view();

    Vector<String> keys;
    bool rebalance = before.has_value() && after.has_value() && BookmarkRecords::compare_order_keys(*before, *after) >= 0;
    if (!rebalance) {
        for (size_t i = 0; i < moved_ids.size(); ++i) {
            auto key = BookmarkRecords::order_key_between(before, after);
            if (key.bytes().size() > BookmarkRecords::REBALANCE_ORDER_KEY_LENGTH) {
                rebalance = true;
                break;
            }
            keys.append(move(key));
            before = keys.last().bytes_as_string_view();
        }
    }
    if (rebalance) {
        auto spread = BookmarkRecords::spread_order_keys(sibling_ids.size() + moved_ids.size());
        for (size_t i = 0; i < sibling_ids.size(); ++i) {
            auto& record = m_records.find(sibling_ids[i])->value;
            auto const& key = spread[i < index ? i : i + moved_ids.size()];
            if (record.order_key == key)
                continue;
            record.order_key = key;
            stamp(record);
            changed.append(record.id);
        }
        keys.clear();
        for (size_t i = 0; i < moved_ids.size(); ++i)
            keys.append(spread[index + i]);
    }
    for (size_t i = 0; i < moved_ids.size(); ++i) {
        auto& record = m_records.find(moved_ids[i])->value;
        record.parent_id = parent_id;
        record.order_key = move(keys[i]);
        stamp(record);
        changed.append(record.id);
    }
    commit(changed);
}

void BookmarkStore::update_favicon(URL::URL const& page_url, String const& favicon_hash, Optional<URL::URL const&> icon_url, ReadonlySpan<URL::URL> redirect_sources)
{
    auto normalized_page_url = WebView::favicon_page_url(page_url);
    Optional<String> root_site;
    if (icon_url.has_value() && WebView::is_root_favicon(page_url, *icon_url))
        root_site = WebView::favicon_site_key(page_url);

    Vector<String> changed;
    bool favicon_is_referenced = false;
    for (auto& [id, record] : m_records) {
        if (!record.is_live() || record.is_folder || !record.url.has_value())
            continue;

        favicon_is_referenced |= record.favicon_hash == favicon_hash;
        auto normalized_bookmark_url = WebView::favicon_page_url(*record.url);
        auto matches_page = normalized_bookmark_url.equals(normalized_page_url, URL::ExcludeFragment::Yes)
            || any_of(redirect_sources, [&](auto const& source) {
                   return normalized_bookmark_url.equals(WebView::favicon_page_url(source), URL::ExcludeFragment::Yes);
               });
        auto matches_site = root_site.has_value() && root_site == WebView::favicon_site_key(*record.url);
        if (!matches_page) {
            if (!matches_site)
                continue;
            if (!record.favicon_is_site_fallback && record.favicon_hash.has_value() && m_favicons.contains(*record.favicon_hash))
                continue;
        }

        favicon_is_referenced = true;
        if (record.favicon_hash == favicon_hash && record.favicon_is_site_fallback == matches_site)
            continue;

        // A favicon is local to this device, so the record keeps its sync revision.
        record.favicon_hash = favicon_hash;
        record.favicon_is_site_fallback = matches_site;
        changed.append(id);
    }

    if (!favicon_is_referenced)
        return;

    auto favicon_became_available = cache_favicon(favicon_hash);
    if (!changed.is_empty())
        commit(changed);
    else if (favicon_became_available)
        notify_observers();
}

Optional<ByteBuffer> BookmarkStore::favicon_png(String const& favicon_hash) const
{
    if (auto favicon = m_favicons.get(favicon_hash); favicon.has_value())
        return *favicon;
    return {};
}

JsonValue BookmarkStore::serialize_items(FaviconReader const& read_favicon) const
{
    JsonArray items;
    items.ensure_capacity(m_items.size());

    for (auto const& item : m_items)
        items.must_append(serialize_bookmark_item(item, read_favicon));

    return items;
}

static void collect_favicon_hashes(ReadonlySpan<BookmarkItem> items, HashTable<String>& hashes)
{
    for (auto const& item : items) {
        if (item.is_bookmark()) {
            if (item.bookmark().favicon_hash.has_value())
                hashes.set(*item.bookmark().favicon_hash);
        } else if (item.is_folder()) {
            collect_favicon_hashes(item.folder().children, hashes);
        }
    }
}

HashTable<String> BookmarkStore::favicon_hashes() const
{
    HashTable<String> hashes;
    collect_favicon_hashes(m_items, hashes);
    return hashes;
}

void BookmarkStore::read_missing_favicons()
{
    for (auto const& hash : favicon_hashes())
        cache_favicon(hash);
}

bool BookmarkStore::cache_favicon(String const& favicon_hash)
{
    if (m_favicons.contains(favicon_hash))
        return false;

    auto favicon = m_favicon_store.favicon_png(favicon_hash);
    if (!favicon.has_value())
        return false;

    m_favicons.set(favicon_hash, favicon.release_value());
    return true;
}

JsonValue BookmarkStore::serialize_store() const
{
    JsonObject root;
    root.set(VERSION_KEY, 2);
    root.set(ITEMS_KEY, serialize_items());
    return root;
}

void BookmarkStore::persist_json()
{
    if (m_legacy_json_path.is_empty())
        return;
    if (auto result = WebView::write_json_file(m_legacy_json_path, serialize_store()); result.is_error())
        warnln("Unable to persist Ladybird bookmarks: {}", result.error());
}

Optional<BookmarkStore::SyncPosition> BookmarkStore::sync_position(StringView group_id) const
{
    if (!can_sync())
        return {};

    Optional<SyncPosition> position;
    auto result = m_database->try_execute_bound_statement(
        m_statements->select_position,
        [&](auto& bind) -> ErrorOr<void> {
            TRY(bind("group_id"sv, String::from_utf8_without_validation(group_id.bytes())));
            return {};
        },
        [&](Database::ResultRow& row) -> ErrorOr<void> {
            position = SyncPosition {
                .generation = TRY(row.read_integer<i64>("generation"sv)),
                .version = TRY(row.read_integer<i64>("version"sv)),
            };
            return {};
        });
    if (result.is_error()) {
        warnln("Unable to read how far bookmarks have synced: {}", result.error());
        return {};
    }
    return position;
}

ErrorOr<void> BookmarkStore::forget_sync_positions()
{
    if (!can_sync())
        return {};
    TRY(m_database->transaction([&]() -> ErrorOr<void> {
        TRY(m_database->try_execute_bound_statement(m_statements->delete_positions, [](auto&) -> ErrorOr<void> { return {}; }));
        TRY(m_database->try_execute_bound_statement(m_statements->delete_all_unreadable, [](auto&) -> ErrorOr<void> { return {}; }));
        return {};
    }));
    m_unreadable_ids.clear();
    return {};
}

Vector<Record> BookmarkStore::pending_records() const
{
    Vector<Record> records;
    for (auto const& [id, record] : m_records) {
        // A record that a newer version wrote, and this one can't read, isn't this one to overwrite.
        if (record.pending && BookmarkRecords::is_syncable(record) && !m_unreadable_ids.contains(id))
            records.append(record);
    }
    // Tombstones go first, since they're small and make room, and then the oldest changes.
    quick_sort(records, [](auto const& a, auto const& b) {
        if (a.deleted != b.deleted)
            return a.deleted;
        return a.revision.counter < b.revision.counter;
    });
    return records;
}

ErrorOr<void> BookmarkStore::write_position(StringView group_id, SyncPosition position)
{
    return m_database->try_execute_bound_statement(m_statements->upsert_position, [&](auto& bind) -> ErrorOr<void> {
        TRY(bind("group_id"sv, String::from_utf8_without_validation(group_id.bytes())));
        TRY(bind("generation"sv, position.generation));
        TRY(bind("version"sv, position.version));
        return {};
    });
}

ErrorOr<void> BookmarkStore::apply_pull(StringView group_id, SyncPosition position, Vector<Record> incoming, bool is_full_pull, Vector<String> const& unreadable_ids)
{
    if (!can_sync())
        return Error::from_string_literal("Bookmarks can't sync");

    // Work on a copy, so that a failure to save leaves the bookmarks as they were.
    auto records = m_records;
    auto counter = m_counter;
    HashTable<String> changed;
    bool tree_changed = false;

    // A full pull finds out again what the server lacks.
    if (is_full_pull) {
        for (auto& [id, record] : records) {
            if (record.pending) {
                record.pending = false;
                changed.set(id);
            }
        }
    }

    // Records that a newer version of Ladybird wrote, which this one can't read, until a readable one replaces them.
    auto unreadable = is_full_pull ? HashTable<String> {} : m_unreadable_ids;
    HashTable<String> found;
    for (auto const& id : unreadable_ids) {
        found.set(id);
        unreadable.set(id);
    }
    for (auto const& record : incoming)
        unreadable.remove(record.id);
    for (auto& record : incoming) {
        found.set(record.id);
        counter = max(counter, record.revision.counter);

        auto existing = records.find(record.id);
        if (existing == records.end()) {
            record.pending = false;
            changed.set(record.id);
            tree_changed = true;
            records.set(record.id, move(record));
            continue;
        }

        auto& local = existing->value;
        if (BookmarkRecords::serialize(local) == BookmarkRecords::serialize(record)) {
            if (local.pending) {
                local.pending = false;
                changed.set(local.id);
            }
            continue;
        }

        if (BookmarkRecords::wins_over(record, local)) {
            // The favicon stays with the bookmark while its page does.
            if (!record.deleted && !record.is_folder && record.url.has_value() && local.url.has_value()
                && record.url->equals(*local.url, URL::ExcludeFragment::Yes)) {
                record.favicon_hash = local.favicon_hash;
                record.favicon_is_site_fallback = local.favicon_is_site_fallback;
            }
            record.pending = false;
            local = move(record);
        } else {
            // This profile's revision wins, so the server needs it.
            local.pending = true;
        }
        changed.set(local.id);
        tree_changed = true;
    }

    if (is_full_pull) {
        for (auto& [id, record] : records) {
            // Records that every device makes alike needn't go up until someone changes them.
            if (!found.contains(id) && record.revision.counter > 0 && BookmarkRecords::is_syncable(record) && !record.pending) {
                record.pending = true;
                changed.set(id);
            }
        }
    }

    swap(m_records, records);
    swap(m_counter, counter);
    auto result = m_database->transaction([&]() -> ErrorOr<void> {
        for (auto const& id : changed)
            TRY(write_record(m_records.get(id).value()));
        TRY(write_meta(true));
        TRY(write_position(group_id, position));
        for (auto const& id : m_unreadable_ids) {
            if (!unreadable.contains(id)) {
                TRY(m_database->try_execute_bound_statement(m_statements->delete_unreadable, [&](auto& bind) { return bind("item_id"sv, id); }));
            }
        }
        for (auto const& id : unreadable) {
            if (!m_unreadable_ids.contains(id)) {
                TRY(m_database->try_execute_bound_statement(m_statements->insert_unreadable, [&](auto& bind) { return bind("item_id"sv, id); }));
            }
        }
        return {};
    });
    if (result.is_error()) {
        swap(m_records, records);
        swap(m_counter, counter);
        return result.release_error();
    }
    m_unreadable_ids = move(unreadable);

    if (tree_changed) {
        rebuild_tree();
        read_missing_favicons();
        notify_observers();
    }
    return {};
}

ErrorOr<void> BookmarkStore::acknowledge(StringView group_id, SyncPosition position, Vector<Record> const& sent)
{
    if (!can_sync())
        return Error::from_string_literal("Bookmarks can't sync");

    Vector<String> changed;
    for (auto const& record : sent) {
        // A change made while the upload was on its way is still pending.
        auto local = m_records.find(record.id);
        if (local != m_records.end() && local->value.pending && BookmarkRecords::serialize(local->value) == BookmarkRecords::serialize(record)) {
            local->value.pending = false;
            changed.append(record.id);
        }
    }

    auto result = m_database->transaction([&]() -> ErrorOr<void> {
        for (auto const& id : changed)
            TRY(write_record(m_records.get(id).value()));
        TRY(write_position(group_id, position));
        return {};
    });
    if (result.is_error()) {
        for (auto const& id : changed)
            m_records.find(id)->value.pending = true;
        return result.release_error();
    }
    return {};
}

void BookmarkStore::notify_observers()
{
    for (auto& observer : m_observers)
        observer.bookmarks_changed();
}

void BookmarkStore::add_observer(Badge<BookmarkStoreObserver>, BookmarkStoreObserver& observer)
{
    m_observers.append(observer);
}

void BookmarkStore::remove_observer(Badge<BookmarkStoreObserver>, BookmarkStoreObserver& observer)
{
    auto was_removed = m_observers.remove_first_matching([&](auto const& candidate) {
        return &candidate == &observer;
    });
    VERIFY(was_removed);
}

BookmarkStoreObserver::BookmarkStoreObserver(BookmarkStore& bookmark_store)
    : m_bookmark_store(bookmark_store)
{
    m_bookmark_store->add_observer({}, *this);
}

BookmarkStoreObserver::~BookmarkStoreObserver()
{
    if (m_bookmark_store)
        m_bookmark_store->remove_observer({}, *this);
}

}
