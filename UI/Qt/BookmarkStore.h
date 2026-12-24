/*
 * Copyright (c) 2026, Tim Flynn <trflynn89@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonValue.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefPtr.h>
#include <AK/Span.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Variant.h>
#include <AK/Vector.h>
#include <AK/WeakPtr.h>
#include <AK/Weakable.h>
#include <LibDatabase/Database.h>
#include <LibURL/URL.h>
#include <LibWebView/Forward.h>
#include <UI/Qt/BookmarkItem.h>
#include <UI/Qt/BookmarkRecords.h>

namespace Ladybird {

class BookmarkStore;

class BookmarkStoreObserver {
public:
    explicit BookmarkStoreObserver(BookmarkStore&);
    virtual ~BookmarkStoreObserver();

    virtual void bookmarks_changed() { }

private:
    WeakPtr<BookmarkStore> m_bookmark_store;
};

class BookmarkStore : public Weakable<BookmarkStore> {
public:
    AK_ALLOC_WITH_KMALLOC;

    // Bookmarks live in a database, which takes over from the JSON file of older versions once. Without a database that
    // this version can use, they live in the JSON file, or only in memory if the database took over already. Only
    // bookmarks in a database sync.
    static NonnullOwnPtr<BookmarkStore> create(ByteString legacy_json_path, WebView::FaviconStore&, RefPtr<Database::Database> = {});
    ~BookmarkStore();

    Vector<BookmarkItem> const& root_items() const { return m_items; }

    bool is_bookmarked(URL::URL const&) const;

    Optional<BookmarkItem const&> find_bookmark_by_url(URL::URL const&) const;
    Optional<BookmarkItem const&> find_item_by_id(StringView id) const;

    void import_items(JsonArray const& items_array);

    void add_bookmark(URL::URL url, Optional<String> title, Optional<String> favicon_hash, Optional<String const&> target_folder_id = {}, bool favicon_is_site_fallback = false);
    String add_folder(Optional<String> title, Optional<String const&> target_folder_id = {});

    // Returns the bookmark's ID afterwards, which changes when it stops being one that syncs.
    String edit_bookmark(StringView id, URL::URL url, Optional<String> title, Optional<String> favicon_hash = {}, bool favicon_is_site_fallback = false);
    void edit_folder(StringView id, Optional<String> title);

    // Moved items stay in the order they are given in. The index is one into the target folder as it was before the move.
    void move_item(StringView id, Optional<String const&> target_folder_id, size_t index);
    void move_items(ReadonlySpan<String> ids, Optional<String const&> target_folder_id, size_t index);
    void remove_item(StringView id);
    void remove_items(ReadonlySpan<String> ids);

    void update_favicon(URL::URL const& page_url, String const& favicon_hash, Optional<URL::URL const&> icon_url, ReadonlySpan<URL::URL> redirect_sources);
    Optional<ByteBuffer> favicon_png(String const& favicon_hash) const;

    using FaviconReader = Function<Optional<ByteBuffer>(String const& favicon_hash)>;
    JsonValue serialize_items(FaviconReader const& read_favicon = {}) const;
    HashTable<String> favicon_hashes() const;
    // Whether favicon_hashes() names every favicon the bookmarks use, so that the others may go.
    bool knows_every_favicon() const { return m_persistence != Persistence::Memory; }

    void add_observer(Badge<BookmarkStoreObserver>, BookmarkStoreObserver&);
    void remove_observer(Badge<BookmarkStoreObserver>, BookmarkStoreObserver&);

    // Sync.
    bool can_sync() const { return m_persistence == Persistence::Database; }
    Optional<String> const& reason_it_cannot_sync() const { return m_reason_it_cannot_sync; }

    // How far this profile has read a group's bookmarks: the group's generation, and the version of its collection.
    struct SyncPosition {
        i64 generation { 0 };
        i64 version { 0 };
    };
    Optional<SyncPosition> sync_position(StringView group_id) const;
    ErrorOr<void> forget_sync_positions();

    // The changes that a group's sync server doesn't have yet, apart from bookmarks that only this device keeps.
    Vector<BookmarkRecords::Record> pending_records() const;

    // Merges what a pull found, and reads the collection up to `version`. A full pull finds every record, so whatever
    // this profile has that the server lacks or holds an older revision of goes up next. Records that this device
    // couldn't read stay as the server has them.
    ErrorOr<void> apply_pull(StringView group_id, SyncPosition, Vector<BookmarkRecords::Record>, bool is_full_pull, Vector<String> const& unreadable_ids = {});
    // The server took these revisions, and the collection is at `version` now.
    ErrorOr<void> acknowledge(StringView group_id, SyncPosition, Vector<BookmarkRecords::Record> const& sent);

    struct Statements;

private:
    enum class Persistence {
        Database,
        Json,
        Memory,
    };

    BookmarkStore(ByteString legacy_json_path, WebView::FaviconStore&);

    ErrorOr<void> open_database(NonnullRefPtr<Database::Database>);
    ErrorOr<void> migrate_legacy_bookmarks();
    void load_without_database();
    void set_aside_unmerged_json();
    // Whether migration finished.
    ErrorOr<bool> read_meta();
    ErrorOr<void> read_records();

    BookmarkRecords::Record& stamp(BookmarkRecords::Record&);
    BookmarkRecords::Record make_record(bool is_folder, Optional<String> const& parent_id, Optional<String> title, Optional<URL::URL> url);
    Vector<BookmarkItem> const* children_of(Optional<String> const& folder_id) const;
    size_t child_count(Optional<String> const& folder_id) const;
    // The folder's ID if it shows as a folder, and otherwise none, for the root.
    Optional<String> live_folder_id(Optional<String> const& folder_id) const;
    void add_items(Vector<BookmarkItem> const&, Optional<String> const& parent_id, Vector<String>& changed);
    // A key for the place `index` among a folder's children, apart from `excluded_id`. Siblings with tied keys around
    // that place get new ones, which `changed` gains.
    String order_key_for(Optional<String> const& folder_id, size_t index, Optional<StringView> excluded_id, Vector<String>& changed);

    // Saves the records with these IDs, and shows the new tree.
    void commit(Vector<String> const& changed);
    ErrorOr<void> write_records(Vector<String> const& changed);
    ErrorOr<void> write_record(BookmarkRecords::Record const&);
    ErrorOr<void> write_meta(bool migrated);
    ErrorOr<void> write_position(StringView group_id, SyncPosition);
    void rebuild_tree();
    void persist_json();

    void read_missing_favicons();
    bool cache_favicon(String const& favicon_hash);

    JsonValue serialize_store() const;
    void notify_observers();

    ByteString m_legacy_json_path;
    Persistence m_persistence { Persistence::Memory };
    Optional<String> m_reason_it_cannot_sync;

    RefPtr<Database::Database> m_database;
    OwnPtr<Statements> m_statements;

    String m_device;
    i64 m_counter { 0 };
    HashMap<String, BookmarkRecords::Record> m_records;
    HashTable<String> m_unreadable_ids;
    Vector<BookmarkItem> m_items;

    WebView::FaviconStore& m_favicon_store;
    HashMap<String, ByteBuffer> m_favicons;

    Vector<BookmarkStoreObserver&> m_observers;
};

}
