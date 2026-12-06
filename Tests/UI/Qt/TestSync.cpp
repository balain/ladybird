/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Base64.h>
#include <AK/HashMap.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/OwnPtr.h>
#include <LibCore/Directory.h>
#include <LibCore/EventLoop.h>
#include <LibCore/System.h>
#include <LibDatabase/Database.h>
#include <LibDatabase/ResultRow.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/FaviconStore.h>
#include <LibWebView/Utilities.h>
#include <UI/Qt/BookmarkStore.h>
#include <UI/Qt/SyncCoordinator.h>
#include <UI/Qt/SyncSnapshot.h>
#include <UI/Qt/SyncState.h>

#include <QTemporaryDir>

#include <sys/stat.h>

using namespace Ladybird;

static URL::URL parse_url(StringView url)
{
    return URL::Parser::basic_parse(url).release_value();
}

static SyncSnapshot::Tab tab(StringView url, StringView title, bool pinned = false)
{
    return { .url = parse_url(url), .title = MUST(String::from_utf8(title)), .pinned = pinned };
}

TEST_CASE(snapshots_share_only_the_web_pages_of_regular_windows)
{
    Vector<SyncSnapshot::Window> windows;
    windows.append({
        .tabs = { tab("about:newtab"sv, "New Tab"sv), tab("https://example.com/"sv, "Example"sv, true), tab("file:///etc/passwd"sv, "passwd"sv), tab("http://example.org/"sv, "Org"sv) },
        .active_tab_index = 3,
        .is_private = false,
        .is_popup = false,
    });
    windows.append({ .tabs = { tab("https://secret.example/"sv, "Secret"sv) }, .active_tab_index = 0, .is_private = true, .is_popup = false });
    windows.append({ .tabs = { tab("https://popup.example/"sv, "Popup"sv) }, .active_tab_index = 0, .is_private = false, .is_popup = true });
    windows.append({ .tabs = { tab("about:settings"sv, "Settings"sv) }, .active_tab_index = 0, .is_private = false, .is_popup = false });

    auto snapshot = MUST(SyncSnapshot::serialize("Laptop"sv, UnixDateTime::from_milliseconds_since_epoch(1234), windows));
    EXPECT(!snapshot.contains("secret"sv));
    EXPECT(!snapshot.contains("popup"sv));
    EXPECT(!snapshot.contains("passwd"sv));
    EXPECT(!snapshot.contains("about:"sv));

    auto parsed = SyncSnapshot::parse(snapshot);
    EXPECT(parsed.has_value());
    EXPECT_EQ(parsed->get_string("device_name"sv).value(), "Laptop"sv);
    EXPECT_EQ(parsed->get_integer<i64>("captured_at"sv).value(), 1234);

    auto parsed_windows = parsed->get_array("windows"sv).value();
    EXPECT_EQ(parsed_windows.size(), 1u);
    auto const& tabs = parsed_windows.at(0).as_object().get_array("tabs"sv).value();
    EXPECT_EQ(tabs.size(), 2u);
    EXPECT_EQ(tabs.at(0).as_object().get_string("url"sv).value(), "https://example.com/"sv);
    EXPECT_EQ(tabs.at(0).as_object().get_bool("pinned"sv).value(), true);

    // The active tab moves along with the tabs before it that were left out.
    auto raw = MUST(JsonValue::from_string(snapshot));
    auto active = raw.as_object().get_array("windows"sv)->at(0).as_object().get_integer<i64>("active_tab_index"sv);
    EXPECT_EQ(active.value(), 1);
}

TEST_CASE(snapshots_compare_by_their_windows_not_their_time)
{
    Vector<SyncSnapshot::Window> windows;
    windows.append({ .tabs = { tab("https://example.com/"sv, "Example"sv) }, .active_tab_index = 0, .is_private = false, .is_popup = false });
    auto first = MUST(SyncSnapshot::serialize("Laptop"sv, UnixDateTime::from_milliseconds_since_epoch(1), windows));
    auto second = MUST(SyncSnapshot::serialize("Laptop"sv, UnixDateTime::from_milliseconds_since_epoch(2), windows));
    EXPECT(SyncSnapshot::have_same_windows(first, second));

    windows[0].tabs.append(tab("https://example.org/"sv, "Org"sv));
    auto third = MUST(SyncSnapshot::serialize("Laptop"sv, UnixDateTime::from_milliseconds_since_epoch(2), windows));
    EXPECT(!SyncSnapshot::have_same_windows(first, third));

    EXPECT(!SyncSnapshot::parse(SyncSnapshot::withdrawn()).has_value());
    EXPECT(!SyncSnapshot::parse("not json"sv).has_value());
}

TEST_CASE(snapshots_keep_their_active_tab_and_age)
{
    Vector<SyncSnapshot::Window> windows;
    windows.append({
        .tabs = { tab("about:newtab"sv, "New Tab"sv), tab("https://example.com/"sv, "Example"sv), tab("about:settings"sv, "Settings"sv), tab("https://example.org/"sv, "Org"sv) },
        .active_tab_index = 3,
        .is_private = false,
        .is_popup = false,
    });
    auto captured_at = UnixDateTime::from_milliseconds_since_epoch(1'000'000);
    auto snapshot = MUST(SyncSnapshot::serialize("Laptop"sv, captured_at, windows));
    auto parsed = SyncSnapshot::parse(snapshot).value();
    EXPECT_EQ(parsed.get_array("windows"sv)->at(0).as_object().get_integer<i64>("active_tab_index"sv).value(), 1);
    EXPECT(!SyncSnapshot::has_no_windows(snapshot));

    // A device hides another's snapshot once it's 30 days old.
    EXPECT(!SyncSnapshot::is_too_old(parsed, captured_at + SyncSnapshot::MAXIMUM_AGE));
    EXPECT(SyncSnapshot::is_too_old(parsed, captured_at + SyncSnapshot::MAXIMUM_AGE + AK::Duration::from_seconds(1)));

    // A snapshot of windows without web pages, or a withdrawal, has no windows to show.
    windows[0].tabs = { tab("about:newtab"sv, "New Tab"sv) };
    EXPECT(SyncSnapshot::has_no_windows(MUST(SyncSnapshot::serialize("Laptop"sv, captured_at, windows))));
    EXPECT(SyncSnapshot::has_no_windows(SyncSnapshot::withdrawn()));
}

static WebView::SyncCrypto::GroupCredentials credentials()
{
    return {
        .server_url = parse_url("http://127.0.0.1:8787/"sv),
        .group_id = MUST(WebView::SyncCrypto::generate_id()),
        .group_key = MUST(WebView::SyncCrypto::generate_group_key()),
    };
}

TEST_CASE(sync_state_keeps_the_device_and_the_group_in_their_places)
{
    QTemporaryDir directory;
    VERIFY(directory.isValid());
    auto config = ByteString::formatted("{}/config", ByteString { directory.path().toUtf8().constData() });
    auto data = ByteString::formatted("{}/data", ByteString { directory.path().toUtf8().constData() });

    String device_id;
    auto group = credentials();
    {
        auto state = MUST(SyncState::create(config, data));
        device_id = state->device_id();
        EXPECT(WebView::SyncCrypto::is_valid_id(device_id));
        EXPECT(!state->enrollment().has_value());

        MUST(state->save_enrollment({ .credentials = group, .group_confirmed = true }));
        MUST(state->save_window_state({ .generation = 3, .etag = "\"7\""_string, .acknowledged_snapshot = ByteString { "{}" }, .acknowledged_at = UnixDateTime::from_milliseconds_since_epoch(99), .held_snapshot = {} }));
        MUST(state->save_remote_windows({ { .device_id = "0123456789abcdef0123456789abcdef"_string, .snapshot = ByteString { "{\"windows\":[]}" } } }));
    }

    // The group key lives apart from the database, in a file that only the user may read.
    struct stat file_status {};
    VERIFY(stat(ByteString::formatted("{}/Sync.json", config).characters(), &file_status) == 0);
    EXPECT_EQ(static_cast<unsigned>(file_status.st_mode & 0777), 0600u);

    {
        auto state = MUST(SyncState::create(config, data));
        EXPECT_EQ(state->device_id(), device_id);
        EXPECT(state->enrollment().has_value());
        EXPECT_EQ(state->enrollment()->credentials.group_id, group.group_id);
        EXPECT_EQ(state->enrollment()->credentials.group_key, group.group_key);
        EXPECT_EQ(state->window_state().generation, 3);
        EXPECT_EQ(state->window_state().etag, "\"7\""_string);
        EXPECT_EQ(state->remote_windows().size(), 1u);

        MUST(state->clear_enrollment());
        EXPECT(!state->enrollment().has_value());
    }

    {
        // Leaving a group keeps the device, but nothing of the group.
        auto state = MUST(SyncState::create(config, data));
        EXPECT_EQ(state->device_id(), device_id);
        EXPECT(!state->enrollment().has_value());
        EXPECT(stat(ByteString::formatted("{}/Sync.json", config).characters(), &file_status) != 0);
    }
}

// An in-memory sync server that speaks the same protocol as Meta/SyncServer.
class FakeSyncServer {
public:
    struct Record {
        ByteString etag;
        ByteString payload;
    };
    struct BookmarkRecord {
        i64 version { 0 };
        ByteString payload;
    };
    struct Group {
        ByteString token;
        i64 generation { 1 };
        u64 version { 0 };
        HashMap<ByteString, Record> records;
        i64 bookmarks_version { 0 };
        HashMap<ByteString, BookmarkRecord> bookmarks;
    };

    size_t request_count { 0 };
    // The request with this number is carried out, but its response is lost.
    Optional<size_t> lose_response_of;
    // The request with this number gets this response instead, as from a proxy, and isn't carried out.
    Optional<size_t> replace_response_of;
    Optional<u32> replacement_status;
    ByteString replacement_body { "Not Found" };
    // Runs before the request with this number, as another device would.
    Optional<size_t> interfere_before;
    Function<void()> interference;

    HashMap<ByteString, Group> groups;
    size_t bookmark_uploads { 0 };
    bool refuses_windows_as_too_large { false };

    SyncCoordinator::SendRequest transport()
    {
        return [this](ByteString method, URL::URL const& url, Vector<HTTP::Header> headers, ByteString body, Function<void(SyncCoordinator::Response)> on_response) -> Function<void()> {
            ++request_count;
            // The Hub relays only requests to a valid server URL.
            if (!WebView::SyncCrypto::is_valid_server_url(url)) {
                on_response({ .had_network_error = true, .response_code = {}, .body = {} });
                return {};
            }
            if (interfere_before == request_count)
                interference();
            if (replace_response_of == request_count) {
                on_response({ .had_network_error = false, .response_code = replacement_status, .body = replacement_body });
                return {};
            }
            auto response = handle(method, ByteString { url.serialize_path() }, headers, body);
            if (lose_response_of == request_count)
                response = { .had_network_error = true, .response_code = {}, .body = {} };
            on_response(move(response));
            return {};
        };
    }

private:
    static Optional<ByteString> header(Vector<HTTP::Header> const& headers, StringView name)
    {
        for (auto const& header : headers) {
            if (header.name.equals_ignoring_ascii_case(name))
                return header.value;
        }
        return {};
    }

    static SyncCoordinator::Response respond(u32 status, JsonObject body)
    {
        return { .had_network_error = false, .response_code = status, .body = body.serialized().to_byte_string() };
    }

    static SyncCoordinator::Response error(u32 status, StringView code)
    {
        JsonObject body;
        body.set("error"sv, code);
        return respond(status, move(body));
    }

    SyncCoordinator::Response handle(ByteString const& method, ByteString const& path, Vector<HTTP::Header> const& headers, ByteString const& body)
    {
        auto token = header(headers, "Authorization"sv);
        if (!token.has_value() || !token->starts_with("Bearer "sv))
            return error(401, "unauthorized"sv);
        auto bearer = token->substring(7);

        auto segments = path.split_view('/');
        if (segments.size() < 3 || segments[0] != "v1"sv || segments[1] != "groups"sv)
            return error(404, "not_found"sv);
        ByteString group_id = segments[2];

        if (segments.size() == 3 && method == "PUT"sv) {
            if (auto group = groups.get(group_id); group.has_value())
                return group->token == bearer ? respond(200, {}) : error(409, "group_exists"sv);
            groups.set(group_id, Group { .token = bearer, .generation = 1, .version = 0, .records = {}, .bookmarks_version = 0, .bookmarks = {} });
            return respond(201, {});
        }

        auto group = groups.find(group_id);
        if (group == groups.end())
            return error(404, "group_not_found"sv);
        if (group->value.token != bearer)
            return error(401, "unauthorized"sv);

        if (segments.size() == 3 && method == "DELETE"sv) {
            groups.remove(group);
            return respond(200, {});
        }

        if (segments.size() == 4 && segments[3] == "windows"sv && method == "GET"sv) {
            JsonArray records;
            for (auto const& [device_id, record] : group->value.records) {
                JsonObject object;
                object.set("device_id"sv, MUST(String::from_byte_string(device_id)));
                object.set("etag"sv, MUST(String::from_byte_string(record.etag)));
                object.set("payload"sv, MUST(encode_base64url(record.payload.bytes(), AK::OmitPadding::Yes)));
                MUST(records.append(move(object)));
            }
            JsonObject response;
            response.set("generation"sv, group->value.generation);
            response.set("records"sv, move(records));
            return respond(200, move(response));
        }

        if (segments.size() == 5 && segments[3] == "windows"sv && method == "PUT"sv) {
            if (refuses_windows_as_too_large)
                return { .had_network_error = false, .response_code = 413, .body = R"({"error":"too_large"})" };
            ByteString device_id = segments[4];
            if (header(headers, "X-Group-Generation"sv) != ByteString::number(group->value.generation))
                return error(412, "generation_mismatch"sv);

            auto existing = group->value.records.get(device_id);
            auto if_match = header(headers, "If-Match"sv);
            auto if_none_match = header(headers, "If-None-Match"sv);
            if (if_match.has_value() == if_none_match.has_value())
                return error(400, "bad_request"sv);
            if (if_match.has_value() && (!existing.has_value() || existing->etag != *if_match))
                return error(412, "version_mismatch"sv);
            if (if_none_match.has_value() && existing.has_value())
                return error(412, "version_mismatch"sv);

            auto json = MUST(JsonValue::from_string(body));
            auto payload = MUST(decode_base64url(json.as_object().get_string("payload"sv).value()));
            auto etag = ByteString::formatted("\"{}\"", ++group->value.version);
            group->value.records.set(device_id, { .etag = etag, .payload = ByteString { payload.bytes() } });

            JsonObject response;
            response.set("etag"sv, MUST(String::from_byte_string(etag)));
            return respond(200, move(response));
        }

        if (segments.size() >= 4 && segments[3] == "bookmarks"sv && method == "GET"sv) {
            i64 since = 0;
            if (segments.size() == 6 && segments[4] == "after"sv)
                since = segments[5].to_number<i64>().value();
            else if (segments.size() != 4)
                return error(404, "not_found"sv);
            JsonArray records;
            for (auto const& [record_id, record] : group->value.bookmarks) {
                if (record.version <= since)
                    continue;
                JsonObject object;
                object.set("record_id"sv, MUST(String::from_byte_string(record_id)));
                object.set("payload"sv, MUST(encode_base64url(record.payload.bytes(), AK::OmitPadding::Yes)));
                MUST(records.append(move(object)));
            }
            JsonObject response;
            response.set("generation"sv, group->value.generation);
            response.set("version"sv, group->value.bookmarks_version);
            response.set("records"sv, move(records));
            return respond(200, move(response));
        }

        if (segments.size() == 4 && segments[3] == "bookmarks"sv && method == "POST"sv) {
            if (header(headers, "X-Group-Generation"sv) != ByteString::number(group->value.generation))
                return error(412, "generation_mismatch"sv);
            if (header(headers, "If-Match"sv) != ByteString::formatted("\"{}\"", group->value.bookmarks_version))
                return error(412, "version_mismatch"sv);
            auto json = MUST(JsonValue::from_string(body));
            auto version = ++group->value.bookmarks_version;
            json.as_object().get_array("records"sv)->for_each([&](JsonValue const& record) {
                auto payload = MUST(decode_base64url(record.as_object().get_string("payload"sv).value()));
                group->value.bookmarks.set(record.as_object().get_string("record_id"sv)->to_byte_string(), { .version = version, .payload = ByteString { payload.bytes() } });
            });
            ++bookmark_uploads;
            JsonObject response;
            response.set("version"sv, version);
            return respond(200, move(response));
        }

        return error(404, "not_found"sv);
    }
};

struct Device {
    QTemporaryDir directory;
    FakeSyncServer& server;
    ByteString name;
    Vector<SyncSnapshot::Window> windows;
    OwnPtr<WebView::FaviconStore> favicon_store { WebView::FaviconStore::create() };
    OwnPtr<BookmarkStore> bookmarks;
    OwnPtr<SyncCoordinator> coordinator;
    bool fails_to_capture_windows { false };

    // A profile from before bookmarks moved into a database can start with the JSON file of that time.
    Device(FakeSyncServer& server, StringView name, Optional<StringView> legacy_bookmarks_json = {})
        : server(server)
        , name(name)
    {
        VERIFY(directory.isValid());
        if (legacy_bookmarks_json.has_value()) {
            auto config = ByteString::formatted("{}/config", directory.path().toUtf8().constData());
            MUST(Core::Directory::create(config, Core::Directory::CreateDirectories::Yes));
            MUST(WebView::write_json_file(ByteString::formatted("{}/Bookmarks.json", config), MUST(JsonValue::from_string(*legacy_bookmarks_json))));
        }
        start();
    }

    void start()
    {
        auto path = ByteString { directory.path().toUtf8().constData() };
        auto state = MUST(SyncState::create(ByteString::formatted("{}/config", path), ByteString::formatted("{}/data", path)));
        coordinator = SyncCoordinator::create(move(state), server.transport(), [this]() -> ErrorOr<ByteString> {
            if (fails_to_capture_windows)
                return Error::from_string_literal("No windows");
            return SyncSnapshot::serialize(name, UnixDateTime::now(), windows);
        });
        auto database = MUST(Database::Database::create(ByteString::formatted("{}/data", path), "Bookmarks"sv));
        bookmarks = BookmarkStore::create(ByteString::formatted("{}/config/Bookmarks.json", path), *favicon_store, move(database));
        coordinator->set_bookmark_store(bookmarks.ptr());
    }

    // Ladybird quits and launches again, with the windows that the launch opens.
    void restart(Vector<SyncSnapshot::Window> launch_windows = {})
    {
        coordinator = nullptr;
        bookmarks = nullptr;
        windows = move(launch_windows);
        start();
    }

    bool has_saved_enrollment() const
    {
        struct stat file_status {};
        return stat(ByteString::formatted("{}/config/Sync.json", directory.path().toUtf8().constData()).characters(), &file_status) == 0;
    }

    void open(StringView url)
    {
        windows.append({ .tabs = { tab(url, "Page"sv) }, .active_tab_index = 0, .is_private = false, .is_popup = false });
    }

    // The bookmarks as they show: titles, with a folder's contents in brackets after it.
    ByteString bookmark_tree() const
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
        append(append, bookmarks->root_items());
        return builder.to_byte_string();
    }

    // Every record that this profile keeps, tombstones too, as the next launch would read them. Only what syncs counts:
    // a tombstone is its ID and revision, and whether a change is still to go up, and favicons, are this device's own.
    ByteString stored_bookmark_records() const
    {
        auto database = MUST(Database::Database::create(ByteString::formatted("{}/data", directory.path().toUtf8().constData()), "Bookmarks"sv));
        auto statement = MUST(database->prepare_statement(R"#(
            SELECT item_id, deleted, is_folder, title, url, date_added, parent_id, order_key, revision_counter, revision_device
            FROM BookmarkRecords ORDER BY item_id;
        )#"sv));
        StringBuilder builder;
        MUST(database->try_execute_bound_statement(
            statement, [](auto&) -> ErrorOr<void> { return {}; },
            [&](Database::ResultRow& row) -> ErrorOr<void> {
                auto id = TRY(row.read_text("item_id"sv, 256));
                auto revision = ByteString::formatted("{}:{}", TRY(row.read_integer<i64>("revision_counter"sv)), TRY(row.read_text("revision_device"sv, 256)));
                if (TRY(row.read_integer<i64>("deleted"sv)) != 0) {
                    builder.appendff("{} deleted {}\n", id, revision);
                    return {};
                }
                builder.appendff("{} {} {} {} {} {} {} {}\n", id,
                    TRY(row.read_integer<i64>("is_folder"sv)),
                    TRY(row.read_optional_text("title"sv, 4096)),
                    TRY(row.read_optional_text("url"sv, 8192)),
                    TRY(row.read_integer<i64>("date_added"sv)),
                    TRY(row.read_optional_text("parent_id"sv, 256)),
                    TRY(row.read_text("order_key"sv, 256)),
                    revision);
                return {};
            }));
        return builder.to_byte_string();
    }

    Vector<ByteString> remote_urls() const
    {
        Vector<ByteString> urls;
        for (auto const& remote : coordinator->state().remote_windows()) {
            auto snapshot = SyncSnapshot::parse(remote.snapshot).value();
            snapshot.get_array("windows"sv)->for_each([&](JsonValue const& window) {
                window.as_object().get_array("tabs"sv)->for_each([&](JsonValue const& tab) {
                    urls.append(tab.as_object().get_string("url"sv)->to_byte_string());
                });
            });
        }
        return urls;
    }
};

TEST_CASE(devices_in_a_group_see_each_others_windows)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    laptop.open("https://laptop.example/"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    EXPECT_EQ(server.groups.size(), 1u);

    // The server holds ciphertext only.
    auto const& group = server.groups.begin()->value;
    EXPECT_EQ(group.records.size(), 1u);
    EXPECT(!group.records.begin()->value.payload.contains("laptop.example"sv));

    Device desktop(server, "Desktop"sv);
    desktop.open("https://desktop.example/"sv);
    MUST(desktop.coordinator->join_group(MUST(laptop.coordinator->pairing_string())));
    EXPECT_EQ(desktop.coordinator->status(), SyncCoordinator::Status::Idle);
    EXPECT_EQ(desktop.remote_urls(), Vector<ByteString> { "https://laptop.example/" });
    // A join is saved once the server accepts it.
    EXPECT(desktop.has_saved_enrollment());

    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.remote_urls(), Vector<ByteString> { "https://desktop.example/" });

    // An unchanged snapshot isn't sent again.
    auto requests = server.request_count;
    laptop.coordinator->sync_now();
    EXPECT_EQ(server.request_count, requests + 1);

    laptop.open("https://second.example/"sv);
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    auto urls = desktop.remote_urls();
    EXPECT_EQ(urls.size(), 2u);
    EXPECT(urls.contains_slow("https://second.example/"sv));

    // A device that leaves withdraws its windows from the others.
    laptop.coordinator->leave_group();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::NotEnrolled);
    EXPECT(!laptop.coordinator->state().enrollment().has_value());
    desktop.coordinator->sync_now();
    EXPECT(desktop.remote_urls().is_empty());
}

TEST_CASE(a_lost_response_or_a_conflict_is_resolved_by_looking_again)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    laptop.open("https://laptop.example/"sv);

    // The group is made, but the response is lost; making it again with the same token succeeds.
    server.lose_response_of = server.request_count + 1;
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Failed);
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);

    // The snapshot lands, but the response is lost. Looking again finds it there.
    laptop.open("https://second.example/"sv);
    auto version_before = server.groups.begin()->value.version;
    // The GET goes through; the PUT is the request after it.
    server.lose_response_of = server.request_count + 2;
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    EXPECT_EQ(server.groups.begin()->value.version, version_before + 1);

    // The record changes between the GET and the PUT, so the PUT's ETag is stale. The retry uses the new one.
    server.interfere_before = server.request_count + 2;
    server.interference = [&] { server.groups.begin()->value.records.begin()->value.etag = "\"changed\""; };
    auto requests = server.request_count;
    laptop.open("https://third.example/"sv);
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    // GET, a refused PUT, GET, and the PUT that lands.
    EXPECT_EQ(server.request_count, requests + 4);

    // A server restored from a backup starts a new generation, and the device publishes again.
    server.groups.begin()->value.generation = 2;
    server.groups.begin()->value.records.clear();
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    EXPECT_EQ(server.groups.begin()->value.records.size(), 1u);
}

TEST_CASE(a_wrong_key_or_a_deleted_group_stops_sync)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    auto pairing_string = MUST(laptop.coordinator->pairing_string());

    server.groups.begin()->value.token = "someone else";
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::KeyRejected);

    // Sync stays stopped until the user leaves the group.
    auto requests = server.request_count;
    laptop.coordinator->sync_now();
    EXPECT_EQ(server.request_count, requests);
    laptop.coordinator->leave_group();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::NotEnrolled);

    Device desktop(server, "Desktop"sv);
    server.groups.clear();
    MUST(desktop.coordinator->join_group(pairing_string));
    // Joining never makes a group, and a join that fails is forgotten, so the user can join another group.
    EXPECT(server.groups.is_empty());
    EXPECT_EQ(desktop.coordinator->status(), SyncCoordinator::Status::NotEnrolled);
    EXPECT(!desktop.coordinator->state().enrollment().has_value());
    EXPECT(!desktop.has_saved_enrollment());
    EXPECT(desktop.coordinator->message().contains("no longer exists"sv));
}

TEST_CASE(deleting_a_group_removes_it_from_the_server)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    EXPECT_EQ(server.groups.size(), 1u);

    // A 404 that doesn't come from the sync server, such as from a proxy, doesn't say that the group is gone.
    server.replace_response_of = server.request_count + 1;
    server.replacement_status = 404;
    laptop.coordinator->delete_group();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Failed);
    EXPECT(laptop.coordinator->state().enrollment().has_value());

    // Nor does a 200 that carries an error.
    server.replace_response_of = server.request_count + 1;
    server.replacement_status = 200;
    server.replacement_body = R"({"error":"internal"})";
    laptop.coordinator->delete_group();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Failed);
    EXPECT(laptop.coordinator->state().enrollment().has_value());

    laptop.coordinator->delete_group();
    EXPECT(server.groups.is_empty());
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::NotEnrolled);
    EXPECT(!laptop.coordinator->state().enrollment().has_value());
}

TEST_CASE(a_withdrawal_that_meets_a_conflict_looks_again)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    laptop.open("https://laptop.example/"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    Device desktop(server, "Desktop"sv);
    MUST(desktop.coordinator->join_group(MUST(laptop.coordinator->pairing_string())));
    EXPECT_EQ(desktop.remote_urls().size(), 1u);

    // An earlier write lands between the withdrawal's GET and PUT.
    server.interfere_before = server.request_count + 2;
    server.interference = [&] {
        for (auto& [device_id, record] : server.groups.begin()->value.records)
            record.etag = "\"changed\"";
    };
    laptop.coordinator->leave_group();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::NotEnrolled);
    EXPECT(laptop.coordinator->message().is_empty());

    desktop.coordinator->sync_now();
    EXPECT(desktop.remote_urls().is_empty());
}

TEST_CASE(a_withdrawal_that_a_proxy_answers_is_reported)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    laptop.open("https://laptop.example/"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));

    // The withdrawal's PUT gets a page that isn't the sync server's acknowledgment.
    server.replace_response_of = server.request_count + 2;
    server.replacement_status = 200;
    laptop.coordinator->leave_group();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::NotEnrolled);
    EXPECT(laptop.coordinator->message().contains("couldn't withdraw"sv));
}

TEST_CASE(the_last_windows_stay_shared_until_a_regular_window_opens)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    laptop.open("https://laptop.example/"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    laptop.coordinator->finish_launching();
    Device desktop(server, "Desktop"sv);
    MUST(desktop.coordinator->join_group(MUST(laptop.coordinator->pairing_string())));
    EXPECT_EQ(desktop.remote_urls(), Vector<ByteString> { "https://laptop.example/" });

    // The last regular window closes. Its tabs stand for the laptop's windows, so the others still see them.
    laptop.coordinator->hold_windows();
    laptop.windows.clear();
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT_EQ(desktop.remote_urls(), Vector<ByteString> { "https://laptop.example/" });

    // Quitting with no regular window open keeps them too.
    laptop.coordinator->hold_windows();
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT_EQ(desktop.remote_urls(), Vector<ByteString> { "https://laptop.example/" });

    // A regular window that the user opens stands for itself, even with no web pages in it.
    laptop.coordinator->regular_window_opened();
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT(desktop.remote_urls().is_empty());
}

TEST_CASE(a_launch_never_replaces_shared_windows_with_none)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    laptop.open("https://first.example/"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    Device desktop(server, "Desktop"sv);
    MUST(desktop.coordinator->join_group(MUST(laptop.coordinator->pairing_string())));

    // A tab opens, and Ladybird quits before it's shared. The quit keeps it for the next launch to share.
    laptop.open("https://second.example/"sv);
    laptop.coordinator->hold_windows();

    // The launch restores no tabs, and opens a window of its own, which doesn't stand for the user's windows.
    laptop.restart();
    laptop.coordinator->regular_window_opened();
    laptop.coordinator->finish_launching();
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT_EQ(desktop.remote_urls(), (Vector<ByteString> { "https://first.example/", "https://second.example/" }));

    // Once the user opens a web page, it's shared.
    laptop.open("https://third.example/"sv);
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT_EQ(desktop.remote_urls(), Vector<ByteString> { "https://third.example/" });

    // After a crash, nothing was held, and the launch still leaves the shared windows be.
    laptop.restart();
    laptop.coordinator->finish_launching();
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT_EQ(desktop.remote_urls(), Vector<ByteString> { "https://third.example/" });
}

TEST_CASE(a_device_that_stops_sharing_withdraws_until_the_server_acknowledges_it)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    laptop.open("https://laptop.example/"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    Device desktop(server, "Desktop"sv);
    desktop.open("https://desktop.example/"sv);
    MUST(desktop.coordinator->join_group(MUST(laptop.coordinator->pairing_string())));
    EXPECT_EQ(desktop.remote_urls().size(), 1u);

    // The withdrawal fails, so it's sent again, from the next launch on if need be.
    server.replace_response_of = server.request_count + 2;
    server.replacement_status = 500;
    MUST(laptop.coordinator->set_shares_windows(false));
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Failed);
    laptop.restart(laptop.windows);
    EXPECT(!laptop.coordinator->state().shares_windows());
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    desktop.coordinator->sync_now();
    EXPECT(desktop.remote_urls().is_empty());

    // Once acknowledged, the withdrawal isn't sent again, and the laptop still sees the others' windows.
    auto requests = server.request_count;
    laptop.coordinator->sync_now();
    EXPECT_EQ(server.request_count, requests + 1);
    EXPECT_EQ(laptop.remote_urls(), Vector<ByteString> { "https://desktop.example/" });

    // A server restored from a backup has no record for the laptop, which is as good as withdrawn.
    server.groups.begin()->value.generation = 2;
    server.groups.begin()->value.records.remove(laptop.coordinator->state().device_id().to_byte_string());
    requests = server.request_count;
    laptop.coordinator->sync_now();
    EXPECT_EQ(server.request_count, requests + 1);

    MUST(laptop.coordinator->set_shares_windows(true));
    desktop.coordinator->sync_now();
    EXPECT_EQ(desktop.remote_urls(), Vector<ByteString> { "https://laptop.example/" });

    // Sharing again after a launch that opened no web pages shares the windows as they are, not as the quit held them.
    laptop.coordinator->hold_windows();
    laptop.restart();
    laptop.coordinator->finish_launching();
    MUST(laptop.coordinator->set_shares_windows(false));
    MUST(laptop.coordinator->set_shares_windows(true));
    desktop.coordinator->sync_now();
    EXPECT(desktop.remote_urls().is_empty());
}

static constexpr auto DEFAULT_BOOKMARKS = "Ladybird Ladybird GitHub Ladybird Discord"sv;

static void join(Device& device, Device& other)
{
    MUST(device.coordinator->join_group(MUST(other.coordinator->pairing_string())));
    EXPECT_EQ(device.coordinator->status(), SyncCoordinator::Status::Idle);
}

TEST_CASE(bookmarks_sync_between_devices_that_choose_to)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);

    // Nothing syncs until a device chooses to.
    laptop.bookmarks->add_bookmark(parse_url("https://one.example/"sv), "One"_string, {});
    laptop.coordinator->sync_now();
    EXPECT(server.groups.begin()->value.bookmarks.is_empty());

    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    // The defaults are alike everywhere, so only the new bookmark goes up, as ciphertext.
    auto const& group = server.groups.begin()->value;
    EXPECT_EQ(group.bookmarks.size(), 1u);
    EXPECT(!group.bookmarks.begin()->value.payload.contains("one.example"sv));

    desktop.bookmarks->add_bookmark(parse_url("https://two.example/"sv), "Two"_string, {});
    MUST(desktop.coordinator->set_syncs_bookmarks(true));
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.bookmark_tree(), desktop.bookmark_tree());
    EXPECT(laptop.bookmark_tree().contains("One"sv));
    EXPECT(laptop.bookmark_tree().contains("Two"sv));

    // Changes of every kind arrive, and the trees stay the same.
    auto folder = laptop.bookmarks->add_folder("Folder"_string);
    auto one_id = laptop.bookmarks->find_bookmark_by_url(parse_url("https://one.example/"sv))->id;
    laptop.bookmarks->move_item(one_id, folder, 0);
    laptop.bookmarks->edit_folder(folder, "Renamed"_string);
    laptop.bookmarks->remove_item("00000000-0000-4000-8000-000000000003"sv);
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT_EQ(desktop.bookmark_tree(), laptop.bookmark_tree());
    EXPECT(desktop.bookmark_tree().contains("Renamed[One]"sv));
    EXPECT(!desktop.bookmark_tree().contains("Discord"sv));

    // Removing a folder removes what it held, everywhere.
    desktop.bookmarks->remove_item(folder);
    desktop.coordinator->sync_now();
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.bookmark_tree(), "Ladybird Ladybird GitHub Two"sv);
    EXPECT_EQ(desktop.bookmark_tree(), laptop.bookmark_tree());
    EXPECT(laptop.bookmarks->pending_records().is_empty());

    // A pull that finds nothing new sends nothing.
    auto uploads = server.bookmark_uploads;
    laptop.coordinator->sync_now();
    EXPECT_EQ(server.bookmark_uploads, uploads);
}

TEST_CASE(bookmarks_that_only_this_device_can_open_stay_on_it)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));

    laptop.bookmarks->add_bookmark(parse_url("file:///home/notes.txt"sv), "Notes"_string, {});
    laptop.bookmarks->add_bookmark(parse_url("https://web.example/"sv), "Web"_string, {});
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT(desktop.bookmark_tree().contains("Web"sv));
    EXPECT(!desktop.bookmark_tree().contains("Notes"sv));

    // A bookmark that moves off the web leaves the other devices, and stays on this one.
    auto web_id = laptop.bookmarks->find_bookmark_by_url(parse_url("https://web.example/"sv))->id;
    laptop.bookmarks->edit_bookmark(web_id, parse_url("file:///home/web.html"sv), "Web"_string);
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT(laptop.bookmark_tree().contains("Web"sv));
    EXPECT(!desktop.bookmark_tree().contains("Web"sv));
}

TEST_CASE(concurrent_bookmark_changes_converge)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));

    auto first = "00000000-0000-4000-8000-000000000001"_string;
    auto second = "00000000-0000-4000-8000-000000000002"_string;

    // Both rename the same bookmark, and both add at the same place, before either syncs.
    laptop.bookmarks->edit_bookmark(first, parse_url("https://ladybird.org/"sv), "Laptop's"_string);
    desktop.bookmarks->edit_bookmark(first, parse_url("https://ladybird.org/"sv), "Desktop's"_string);
    laptop.bookmarks->add_bookmark(parse_url("https://a.example/"sv), "A"_string, {});
    desktop.bookmarks->add_bookmark(parse_url("https://b.example/"sv), "B"_string, {});
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.bookmark_tree(), desktop.bookmark_tree());
    EXPECT(laptop.bookmark_tree().contains("A"sv) && laptop.bookmark_tree().contains("B"sv));

    // A folder moved into another on one device, while the other moves that one into it, shows the lowest ID at the
    // root on both.
    auto x = laptop.bookmarks->add_folder("X"_string);
    auto y = laptop.bookmarks->add_folder("Y"_string);
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    laptop.bookmarks->move_item(x, y, 0);
    desktop.bookmarks->move_item(y, x, 0);
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.bookmark_tree(), desktop.bookmark_tree());
    auto tree = laptop.bookmark_tree();
    EXPECT(tree.contains("X[Y[]]"sv) || tree.contains("Y[X[]]"sv));

    // A delete wins over an edit made meanwhile.
    laptop.bookmarks->remove_item(second);
    desktop.bookmarks->edit_bookmark(second, parse_url("https://github.com/LadybirdBrowser/ladybird"sv), "Edited"_string);
    desktop.coordinator->sync_now();
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();
    EXPECT_EQ(laptop.bookmark_tree(), desktop.bookmark_tree());
    EXPECT(!laptop.bookmark_tree().contains("GitHub"sv) && !laptop.bookmark_tree().contains("Edited"sv));
}

TEST_CASE(a_lost_bookmark_upload_or_a_conflict_is_resolved_by_looking_again)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));

    // The upload lands, but its response is lost. Looking again finds it there, and sends nothing more.
    laptop.bookmarks->add_bookmark(parse_url("https://one.example/"sv), "One"_string, {});
    // Windows GET, bookmarks GET, then the POST.
    server.lose_response_of = server.request_count + 3;
    auto uploads = server.bookmark_uploads;
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    EXPECT_EQ(server.bookmark_uploads, uploads + 1);
    EXPECT(laptop.bookmarks->pending_records().is_empty());

    // Another device writes between the pull and the upload. The retry merges its change, and keeps this one's.
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));
    desktop.bookmarks->add_bookmark(parse_url("https://two.example/"sv), "Two"_string, {});
    laptop.bookmarks->add_bookmark(parse_url("https://three.example/"sv), "Three"_string, {});
    server.interfere_before = server.request_count + 3;
    server.interference = [&] { desktop.coordinator->sync_now(); };
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    desktop.coordinator->sync_now();
    EXPECT_EQ(laptop.bookmark_tree(), desktop.bookmark_tree());
    EXPECT(laptop.bookmark_tree().contains("Two"sv) && laptop.bookmark_tree().contains("Three"sv));
}

TEST_CASE(a_restored_server_gets_back_the_bookmarks_it_lost)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    laptop.bookmarks->add_bookmark(parse_url("https://one.example/"sv), "One"_string, {});
    laptop.coordinator->sync_now();

    // A backup from before the bookmark comes back, with a new generation.
    auto& group = server.groups.begin()->value;
    group.bookmarks.clear();
    group.bookmarks_version = 0;
    ++group.generation;

    laptop.restart();
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
    EXPECT_EQ(server.groups.begin()->value.bookmarks.size(), 1u);

    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));
    EXPECT_EQ(desktop.bookmark_tree(), laptop.bookmark_tree());
}

TEST_CASE(leaving_a_group_keeps_the_bookmarks)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));
    laptop.bookmarks->add_bookmark(parse_url("https://one.example/"sv), "One"_string, {});
    laptop.coordinator->sync_now();
    desktop.coordinator->sync_now();

    desktop.coordinator->leave_group();
    EXPECT(desktop.bookmark_tree().contains("One"sv));
    EXPECT(!desktop.bookmarks->sync_position(server.groups.begin()->key).has_value());
    // Syncing bookmarks is a choice that the next group asks for again.
    EXPECT(!desktop.coordinator->state().syncs_bookmarks());
    desktop.restart();
    EXPECT(!desktop.coordinator->state().syncs_bookmarks());
    EXPECT(desktop.bookmark_tree().contains("One"sv));
    EXPECT_NE(desktop.bookmark_tree(), DEFAULT_BOOKMARKS);
}

TEST_CASE(a_profile_that_loses_its_group_asks_again_to_sync_bookmarks)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));

    // The file that names the group goes, but the choice to sync bookmarks doesn't belong to the next group.
    MUST(Core::System::unlink(ByteString::formatted("{}/config/Sync.json", laptop.directory.path().toUtf8().constData())));
    laptop.restart();
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    EXPECT(!laptop.coordinator->state().syncs_bookmarks());
}

TEST_CASE(windows_that_fail_to_sync_leave_bookmarks_to_sync)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));

    // The windows can't be captured, but the bookmarks still go up, and the failure shows.
    laptop.fails_to_capture_windows = true;
    laptop.bookmarks->add_bookmark(parse_url("https://one.example/"sv), "One"_string, {});
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Failed);
    EXPECT(laptop.bookmarks->pending_records().is_empty());

    // The server refuses the windows as too many, and the bookmarks still go up.
    laptop.fails_to_capture_windows = false;
    laptop.open("https://page.example/"sv);
    laptop.bookmarks->add_bookmark(parse_url("https://two.example/"sv), "Two"_string, {});
    server.refuses_windows_as_too_large = true;
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Failed);
    EXPECT(laptop.coordinator->message().contains("too many tabs"sv));
    EXPECT(laptop.bookmarks->pending_records().is_empty());

    // The next sync that goes through clears the failure.
    server.refuses_windows_as_too_large = false;
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);
}

TEST_CASE(defaults_removed_before_the_database_stay_removed_everywhere)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    // This profile's user removed the default bookmarks before bookmarks moved into the database.
    Device laptop(server, "Laptop"sv, R"({"version":2,"items":[{"type":"bookmark","id":"x","url":"https://mine.example/","title":"Mine"}]})"sv);
    EXPECT_EQ(laptop.bookmark_tree(), "Mine"sv);

    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));
    EXPECT_EQ(desktop.bookmark_tree(), "Mine"sv);
}

static void sync_both(Device& first, Device& second)
{
    first.coordinator->sync_now();
    second.coordinator->sync_now();
    first.coordinator->sync_now();
    EXPECT_EQ(first.coordinator->status(), SyncCoordinator::Status::Idle);
    EXPECT_EQ(second.coordinator->status(), SyncCoordinator::Status::Idle);
}

static void expect_same_bookmarks(Device const& first, Device const& second)
{
    EXPECT_EQ(first.bookmark_tree(), second.bookmark_tree());
    EXPECT_EQ(first.stored_bookmark_records(), second.stored_bookmark_records());
    EXPECT(first.bookmarks->pending_records().is_empty());
    EXPECT(second.bookmarks->pending_records().is_empty());
}

TEST_CASE(duplicate_urls_and_the_order_of_the_root_sync_as_they_are)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));

    // Someone who bookmarks a page twice gets two bookmarks everywhere.
    laptop.bookmarks->add_bookmark(parse_url("https://same.example/"sv), "Same"_string, {});
    laptop.bookmarks->add_bookmark(parse_url("https://same.example/"sv), "Same"_string, {});
    sync_both(laptop, desktop);
    EXPECT_EQ(desktop.bookmark_tree(), "Ladybird Ladybird GitHub Ladybird Discord Same Same"sv);
    expect_same_bookmarks(laptop, desktop);

    // Each device reorders the root before either syncs, and both end up with the same order.
    laptop.bookmarks->move_item("00000000-0000-4000-8000-000000000003"sv, {}, 0);
    desktop.bookmarks->move_item("00000000-0000-4000-8000-000000000001"sv, {}, 5);
    sync_both(laptop, desktop);
    EXPECT_EQ(laptop.bookmark_tree(), "Ladybird Discord Ladybird GitHub Same Same Ladybird"sv);
    expect_same_bookmarks(laptop, desktop);
}

TEST_CASE(a_deleted_folder_takes_a_bookmark_moved_out_of_it_and_leaves_one_added_to_it)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));

    auto folder = laptop.bookmarks->add_folder("Folder"_string);
    laptop.bookmarks->add_bookmark(parse_url("https://moved.example/"sv), "Moved"_string, {}, folder);
    laptop.bookmarks->add_bookmark(parse_url("https://kept.example/"sv), "Kept"_string, {}, folder);
    sync_both(laptop, desktop);
    EXPECT(desktop.bookmark_tree().ends_with("Folder[Moved Kept]"sv));

    // One device deletes the folder, while the other moves a bookmark out of it and adds one to it. The deletion wins
    // for what the folder held when it was deleted. What arrived in it meanwhile shows at the root, rather than going.
    laptop.bookmarks->remove_item(folder);
    auto moved = desktop.bookmarks->find_bookmark_by_url(parse_url("https://moved.example/"sv))->id;
    desktop.bookmarks->move_item(moved, {}, 0);
    desktop.bookmarks->add_bookmark(parse_url("https://new.example/"sv), "New"_string, {}, folder);
    sync_both(laptop, desktop);
    EXPECT_EQ(laptop.bookmark_tree(), "Ladybird Ladybird GitHub Ladybird Discord New"sv);
    expect_same_bookmarks(laptop, desktop);

    // The deletion wins even over a move with the later revision.
    folder = laptop.bookmarks->add_folder("Other"_string);
    laptop.bookmarks->add_bookmark(parse_url("https://inside.example/"sv), "Inside"_string, {}, folder);
    sync_both(laptop, desktop);
    auto inside = laptop.bookmarks->find_bookmark_by_url(parse_url("https://inside.example/"sv))->id;
    desktop.bookmarks->remove_item(folder);
    for (auto title : { "One"sv, "Two"sv, "Ladybird"sv })
        laptop.bookmarks->edit_bookmark("00000000-0000-4000-8000-000000000001"sv, parse_url("https://ladybird.org/"sv), MUST(String::from_utf8(title)));
    laptop.bookmarks->move_item(inside, {}, 0);
    auto revision_of = [](Device const& device, StringView id) {
        auto pending = device.bookmarks->pending_records();
        return pending.first_matching([&](auto const& record) { return record.id == id; })->revision.counter;
    };
    EXPECT(revision_of(laptop, inside) > revision_of(desktop, inside));
    sync_both(laptop, desktop);
    EXPECT(!laptop.bookmark_tree().contains("Inside"sv));
    expect_same_bookmarks(laptop, desktop);
}

TEST_CASE(an_edit_made_during_an_upload_goes_up_next)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));

    // The bookmark changes again after its upload set off. Windows GET, bookmarks GET, then the POST.
    laptop.bookmarks->add_bookmark(parse_url("https://one.example/"sv), "One"_string, {});
    auto id = laptop.bookmarks->find_bookmark_by_url(parse_url("https://one.example/"sv))->id;
    server.interfere_before = server.request_count + 3;
    server.interference = [&] { laptop.bookmarks->edit_bookmark(id, parse_url("https://one.example/"sv), "Edited"_string); };
    laptop.coordinator->sync_now();
    EXPECT_EQ(laptop.coordinator->status(), SyncCoordinator::Status::Idle);

    // The edit stays a change to send, through a restart, and the next sync sends it.
    laptop.restart();
    EXPECT_EQ(laptop.bookmarks->pending_records().size(), 1u);
    EXPECT_EQ(laptop.bookmarks->pending_records().first().title, "Edited"_string);
    sync_both(laptop, desktop);
    EXPECT(desktop.bookmark_tree().ends_with("Edited"sv));
    expect_same_bookmarks(laptop, desktop);
}

TEST_CASE(a_device_that_was_offline_for_long_catches_up_and_keeps_its_changes)
{
    Core::EventLoop event_loop;
    FakeSyncServer server;

    Device laptop(server, "Laptop"sv);
    MUST(laptop.coordinator->create_group(parse_url("http://127.0.0.1:8787/"sv)));
    MUST(laptop.coordinator->set_syncs_bookmarks(true));
    Device desktop(server, "Desktop"sv);
    join(desktop, laptop);
    MUST(desktop.coordinator->set_syncs_bookmarks(true));

    // While the desktop is away, the laptop syncs change after change: bookmarks come and go, folders fill, a default
    // goes, and another is renamed.
    auto folder = laptop.bookmarks->add_folder("Reading"_string);
    for (int i = 0; i < 60; ++i) {
        laptop.bookmarks->add_bookmark(parse_url(ByteString::formatted("https://page{}.example/", i)), MUST(String::formatted("Page {}", i)), {}, i % 2 ? folder : String {});
        if (i % 3 == 2)
            laptop.bookmarks->remove_item(laptop.bookmarks->find_bookmark_by_url(parse_url(ByteString::formatted("https://page{}.example/", i - 1)))->id);
        laptop.coordinator->sync_now();
    }
    laptop.bookmarks->remove_item("00000000-0000-4000-8000-000000000003"sv);
    laptop.bookmarks->edit_bookmark("00000000-0000-4000-8000-000000000002"sv, parse_url("https://github.com/LadybirdBrowser/ladybird"sv), "Code"_string);
    laptop.coordinator->sync_now();

    // Meanwhile the desktop adds a bookmark, edits the default that the laptop deleted, and moves the one it renamed.
    desktop.bookmarks->add_bookmark(parse_url("https://offline.example/"sv), "Offline"_string, {});
    desktop.bookmarks->edit_bookmark("00000000-0000-4000-8000-000000000003"sv, parse_url("https://discord.gg/nvfjVJ4Svh"sv), "Chat"_string);
    desktop.bookmarks->move_item("00000000-0000-4000-8000-000000000002"sv, {}, 0);
    desktop.restart();
    sync_both(desktop, laptop);

    // The desktop's new bookmark stays. Its changes to the defaults lose: the deletion wins over the edit, and the
    // laptop's rename is the later change to that bookmark, so its place stays too.
    auto tree = laptop.bookmark_tree();
    // Where the desktop's bookmark falls among the laptop's at the end of the root depends on the random part of
    // their order keys, but it's the same on both.
    EXPECT(tree.starts_with("Ladybird Code "sv));
    EXPECT(tree.contains("Reading[Page 3 Page 5 Page 9 "sv) && tree.contains("Offline"sv));
    EXPECT(tree.contains(" Page 0 Page 2 Page 6 "sv) && tree.contains(" Page 54 Page 56"sv));
    EXPECT(!tree.contains("Discord"sv) && !tree.contains("Chat"sv) && !tree.contains("Page 1 "sv));
    expect_same_bookmarks(laptop, desktop);
}
