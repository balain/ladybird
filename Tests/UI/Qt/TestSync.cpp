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
#include <LibCore/EventLoop.h>
#include <LibDatabase/Database.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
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
    struct Group {
        ByteString token;
        i64 generation { 1 };
        u64 version { 0 };
        HashMap<ByteString, Record> records;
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

    SyncCoordinator::SendRequest transport()
    {
        return [this](ByteString method, URL::URL const& url, Vector<HTTP::Header> headers, ByteString body, Function<void(SyncCoordinator::Response)> on_response) -> Function<void()> {
            ++request_count;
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
            groups.set(group_id, Group { .token = bearer, .generation = 1, .version = 0, .records = {} });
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

        return error(404, "not_found"sv);
    }
};

struct Device {
    QTemporaryDir directory;
    FakeSyncServer& server;
    ByteString name;
    Vector<SyncSnapshot::Window> windows;
    OwnPtr<SyncCoordinator> coordinator;

    Device(FakeSyncServer& server, StringView name)
        : server(server)
        , name(name)
    {
        VERIFY(directory.isValid());
        start();
    }

    void start()
    {
        auto path = ByteString { directory.path().toUtf8().constData() };
        auto state = MUST(SyncState::create(ByteString::formatted("{}/config", path), ByteString::formatted("{}/data", path)));
        coordinator = SyncCoordinator::create(move(state), server.transport(), [this]() {
            return SyncSnapshot::serialize(name, UnixDateTime::now(), windows);
        });
    }

    // Ladybird quits and launches again, with the windows that the launch opens.
    void restart(Vector<SyncSnapshot::Window> launch_windows = {})
    {
        coordinator = nullptr;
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
