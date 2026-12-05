/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Base64.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Memory.h>
#include <AK/Random.h>
#include <AK/Utf8View.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Timer.h>
#include <LibURL/Parser.h>
#include <LibWebView/SyncCrypto.h>
#include <UI/Qt/SyncCoordinator.h>
#include <UI/Qt/SyncSnapshot.h>

namespace Ladybird {

static constexpr auto WINDOWS_COLLECTION = "windows"sv;
static constexpr auto BOOKMARKS_COLLECTION = "bookmarks"sv;

// Bookmarks go up in batches of about this much sealed, encoded data, which keeps each request well below what the
// server reads.
static constexpr size_t BOOKMARK_BATCH_SIZE = 2 * MiB;

static constexpr auto FIRST_SYNC_DELAY = AK::Duration::from_seconds(5);
static constexpr auto SYNC_INTERVAL = AK::Duration::from_seconds(60);
static constexpr auto BOOKMARK_CHANGE_DELAY = AK::Duration::from_seconds(2);
static constexpr auto MAXIMUM_BACKOFF = AK::Duration::from_seconds(60 * 60);

// A device publishes its snapshot when it changes, and once a day besides, so the others can tell it is still around.
static constexpr auto REPUBLISH_INTERVAL = AK::Duration::from_seconds(24 * 60 * 60);

// The server's ETags go back to it in headers, so they must be short and printable.
static bool is_valid_etag(StringView etag)
{
    return !etag.is_empty() && etag.length() <= 64 && all_of(etag, [](char c) { return c > ' ' && c < 0x7f; });
}

// The ETag that the sync server gives for an accepted write. A proxy's own page has none.
static Optional<String> acknowledged_etag_of(SyncCoordinator::Response const& response)
{
    if (response.response_code != 200u)
        return {};
    auto json = JsonValue::from_string(response.body);
    if (json.is_error() || !json.value().is_object())
        return {};
    auto etag = json.value().as_object().get_string("etag"sv);
    if (!etag.has_value() || !is_valid_etag(*etag))
        return {};
    return *etag;
}

static Optional<String> error_code_of(SyncCoordinator::Response const& response)
{
    auto json = JsonValue::from_string(response.body);
    if (json.is_error() || !json.value().is_object())
        return {};
    auto error = json.value().as_object().get_string("error"sv);
    if (!error.has_value())
        return {};
    return *error;
}

NonnullOwnPtr<SyncCoordinator> SyncCoordinator::create(NonnullOwnPtr<SyncState> state, SendRequest send_request, CaptureSnapshot capture_snapshot)
{
    return adopt_own(*new SyncCoordinator(move(state), move(send_request), move(capture_snapshot)));
}

SyncCoordinator::SyncCoordinator(NonnullOwnPtr<SyncState> state, SendRequest send_request, CaptureSnapshot capture_snapshot)
    : m_state(move(state))
    , m_send_request(move(send_request))
    , m_capture_snapshot(move(capture_snapshot))
    , m_timer(Core::Timer::create_single_shot(FIRST_SYNC_DELAY, [this] { sync_now(); }))
{
    if (m_state->enrollment().has_value()) {
        m_status = Status::Idle;
        m_timer->start();
    }
}

SyncCoordinator::~SyncCoordinator()
{
    m_timer->stop();
    cancel_operation();
}

ErrorOr<SyncCoordinator::Keys> SyncCoordinator::derive_keys() const
{
    auto const& credentials = m_state->enrollment()->credentials;
    auto token = TRY(WebView::SyncCrypto::derive_token(credentials.group_key, credentials.group_id));
    return Keys {
        .token = token.to_byte_string(),
        .encryption_key = TRY(WebView::SyncCrypto::derive_encryption_key(credentials.group_key, credentials.group_id)),
    };
}

ErrorOr<void> SyncCoordinator::create_group(URL::URL const& server_url)
{
    if (m_state->enrollment().has_value())
        return Error::from_string_literal("This profile is already in a sync group");
    if (!WebView::SyncCrypto::is_valid_server_url(server_url))
        return Error::from_string_literal("A sync server needs an https:// address, or an http:// one on this computer");

    TRY(m_state->save_enrollment({
        .credentials = {
            .server_url = server_url,
            .group_id = TRY(WebView::SyncCrypto::generate_id()),
            .group_key = TRY(WebView::SyncCrypto::generate_group_key()),
        },
        .group_confirmed = false,
    }));
    set_status(Status::Idle, {});
    sync_now();
    return {};
}

ErrorOr<void> SyncCoordinator::join_group(StringView pairing_string)
{
    if (m_state->enrollment().has_value())
        return Error::from_string_literal("This profile is already in a sync group");

    // Joining never makes a group, so a mistyped pairing string can't make one either. A join that the server doesn't
    // accept is forgotten.
    TRY(m_state->save_enrollment({
                                     .credentials = TRY(WebView::SyncCrypto::parse_pairing_string(pairing_string)),
                                     .group_confirmed = true,
                                 },
        SyncState::Persist::No));
    m_is_joining = true;
    set_status(Status::Idle, {});
    sync_now();
    return {};
}

ErrorOr<String> SyncCoordinator::pairing_string() const
{
    if (!m_state->enrollment().has_value())
        return Error::from_string_literal("This profile is not in a sync group");
    return WebView::SyncCrypto::encode_pairing_string(m_state->enrollment()->credentials);
}

void SyncCoordinator::sync_now()
{
    if (!m_state->enrollment().has_value() || m_status == Status::KeyRejected || m_status == Status::GroupGone)
        return;
    if (m_is_busy) {
        m_sync_again = true;
        return;
    }

    m_timer->stop();
    start_operation();
    auto keys = derive_keys();
    if (keys.is_error()) {
        finish_operation(Status::Failed, MUST(String::formatted("Unable to derive the group's keys: {}", keys.error())));
        return;
    }
    ensure_group(keys.release_value());
}

ErrorOr<void> SyncCoordinator::set_shares_windows(bool shares_windows)
{
    // A device that shares its windows again shares them as they are now, not as they were when it last held them. The
    // held snapshot goes first, so a failure in between never leaves it to be shared.
    if (shares_windows) {
        m_is_holding = false;
        if (m_state->enrollment().has_value() && m_state->window_state().held_snapshot.has_value()) {
            auto window_state = m_state->window_state();
            window_state.held_snapshot.clear();
            TRY(m_state->save_window_state(move(window_state)));
        }
    }
    TRY(m_state->set_shares_windows(shares_windows));
    notify_observers();
    sync_now();
    return {};
}

void SyncCoordinator::hold_windows()
{
    // A join that the server hasn't accepted has no window state to keep.
    if (!m_state->enrollment().has_value() || m_is_joining)
        return;

    auto snapshot = m_capture_snapshot();
    if (snapshot.is_error()) {
        warnln("Unable to capture this device's windows for sync: {}", snapshot.error());
        return;
    }
    // Once the windows are held, a capture without windows doesn't replace them, as when Ladybird quits while no
    // regular window is open.
    if (m_is_holding && SyncSnapshot::has_no_windows(snapshot.value()))
        return;

    // The server would refuse a snapshot this large, and the next launch couldn't read it back. Holding keeps the last
    // published snapshot in its place.
    m_is_holding = true;
    if (snapshot.value().length() + WebView::SyncCrypto::envelope_overhead > SyncState::maximum_snapshot_size) {
        warnln("This device's windows are too large to keep for sync");
        return;
    }

    auto window_state = m_state->window_state();
    window_state.held_snapshot = snapshot.release_value();
    if (auto result = m_state->save_window_state(move(window_state)); result.is_error())
        warnln("Unable to keep this device's windows for sync: {}", result.error());
}

void SyncCoordinator::finish_launching()
{
    m_has_finished_launching = true;
}

void SyncCoordinator::regular_window_opened()
{
    if (m_has_finished_launching && m_is_holding)
        release_held_windows();
}

void SyncCoordinator::release_held_windows()
{
    m_is_holding = false;
    if (!m_state->enrollment().has_value() || !m_state->window_state().held_snapshot.has_value())
        return;
    auto window_state = m_state->window_state();
    window_state.held_snapshot.clear();
    if (auto result = m_state->save_window_state(move(window_state)); result.is_error())
        warnln("Unable to let go of this device's held windows: {}", result.error());
}

void SyncCoordinator::leave_group()
{
    if (!m_state->enrollment().has_value())
        return;

    cancel_operation();
    m_timer->stop();

    // A join that the server hasn't accepted yet only needs to be called off here.
    if (m_is_joining) {
        m_is_joining = false;
        start_operation();
        forget_group({});
        return;
    }

    // A group that refuses the key or is gone has no snapshot of this device to withdraw.
    auto keys = derive_keys();
    start_operation();
    if (m_status_before_operation == Status::KeyRejected || m_status_before_operation == Status::GroupGone || !m_state->enrollment()->group_confirmed || keys.is_error()) {
        forget_group({});
        return;
    }
    withdraw(keys.release_value(), false);
}

void SyncCoordinator::forget_group(String message)
{
    // Another group's collection is another collection, which a later join reads in full.
    if (m_bookmark_store) {
        if (auto result = m_bookmark_store->forget_sync_positions(); result.is_error())
            warnln("Unable to forget how far bookmarks synced: {}", result.error());
    }
    if (auto result = m_state->clear_enrollment(); result.is_error())
        message = MUST(String::formatted("Unable to forget the group: {}", result.error()));
    m_failures = 0;
    m_last_synced_at.clear();
    finish_operation(Status::NotEnrolled, move(message));
}

// Replaces this device's snapshot with a withdrawal, so the others stop showing its windows, and then forgets the group.
void SyncCoordinator::withdraw(Keys keys, bool is_retry)
{
    auto operation = m_operation;
    auto path = ByteString::formatted("/v1/groups/{}/windows", m_state->enrollment()->credentials.group_id);
    send(keys, "GET"sv, path, {}, {}, [this, operation, keys, is_retry](Response response) mutable {
        if (operation != m_operation)
            return;
        if (response.response_code != 200u) {
            forget_group("Left the group, but couldn't withdraw this device's windows from the server."_string);
            return;
        }

        // Learn this device's ETag, so the withdrawal replaces the current snapshot.
        auto json = JsonValue::from_string(response.body);
        auto generation = !json.is_error() && json.value().is_object() ? json.value().as_object().get_integer<i64>("generation"sv) : Optional<i64> {};
        auto records = generation.has_value() ? json.value().as_object().get_array("records"sv) : Optional<JsonArray const&> {};
        if (!records.has_value()) {
            forget_group("Left the group, but couldn't withdraw this device's windows from the server."_string);
            return;
        }
        auto window_state = m_state->window_state();
        window_state.generation = *generation;
        window_state.etag.clear();
        records->for_each([&](JsonValue const& record) {
            if (!record.is_object() || record.as_object().get_string("device_id"sv).value_or({}) != m_state->device_id())
                return;
            if (auto etag = record.as_object().get_string("etag"sv); etag.has_value() && is_valid_etag(*etag))
                window_state.etag = *etag;
        });

        auto const& credentials = m_state->enrollment()->credentials;
        auto withdrawal = SyncSnapshot::withdrawn();
        auto envelope = WebView::SyncCrypto::seal_record(keys.encryption_key, credentials.group_id, WINDOWS_COLLECTION, m_state->device_id(), withdrawal.bytes());
        if (envelope.is_error()) {
            forget_group("Left the group, but couldn't withdraw this device's windows."_string);
            return;
        }

        Vector<HTTP::Header> headers;
        headers.append({ "Content-Type"sv, "application/json"sv });
        headers.append({ "X-Group-Generation"sv, ByteString::number(window_state.generation) });
        if (window_state.etag.has_value())
            headers.append({ "If-Match"sv, window_state.etag->to_byte_string() });
        else
            headers.append({ "If-None-Match"sv, "*"sv });

        JsonObject body;
        body.set("payload"sv, MUST(encode_base64url(envelope.value(), AK::OmitPadding::Yes)));
        auto path = ByteString::formatted("/v1/groups/{}/windows/{}", credentials.group_id, m_state->device_id());
        send(keys, "PUT"sv, path, move(headers), body.serialized().to_byte_string(), [this, operation, keys, is_retry](Response response) mutable {
            if (operation != m_operation)
                return;
            if (acknowledged_etag_of(response).has_value()) {
                forget_group({});
                return;
            }
            // A publish that landed after the GET changed the ETag, so look again once.
            if (!is_retry && (response.had_network_error || response.response_code == 412u)) {
                withdraw(move(keys), true);
                return;
            }
            forget_group("Left the group, but couldn't withdraw this device's windows from the server."_string);
        });
    });
}

void SyncCoordinator::delete_group()
{
    if (!m_state->enrollment().has_value())
        return;

    cancel_operation();
    m_timer->stop();

    // A join that the server hasn't accepted yet only needs to be called off here.
    if (m_is_joining) {
        m_is_joining = false;
        start_operation();
        forget_group({});
        return;
    }

    auto keys = derive_keys();
    if (keys.is_error()) {
        set_status(Status::Failed, MUST(String::formatted("Unable to derive the group's keys: {}", keys.error())));
        return;
    }

    start_operation();
    auto operation = m_operation;
    auto path = ByteString::formatted("/v1/groups/{}", m_state->enrollment()->credentials.group_id);
    send(keys.value(), "DELETE"sv, path, {}, {}, [this, operation](Response response) {
        if (operation != m_operation)
            return;
        // A group that is gone already is as good as deleted, if the sync server itself says so.
        auto error_code = error_code_of(response);
        auto is_gone = error_code.has_value()
            && ((response.response_code == 404u && *error_code == "group_not_found"sv) || (response.response_code == 410u && *error_code == "group_deleted"sv));
        auto body = JsonValue::from_string(response.body);
        // The server acknowledges a deletion with an empty object, never with an error.
        auto is_deleted = response.response_code == 200u && !body.is_error() && body.value().is_object() && body.value().as_object().is_empty();
        if (is_deleted || is_gone) {
            forget_group({});
            return;
        }
        fail_for(response);
    });
}

void SyncCoordinator::ensure_group(Keys keys)
{
    auto const& enrollment = *m_state->enrollment();
    if (enrollment.group_confirmed) {
        pull(move(keys), [this](Keys keys) {
            // The server accepted the join, so it outlasts this run. From here on, this device may have a snapshot on
            // the server, which leaving must withdraw.
            if (m_is_joining) {
                m_is_joining = false;
                if (auto result = m_state->save_enrollment(*m_state->enrollment()); result.is_error()) {
                    finish_operation(Status::Failed, MUST(String::formatted("Joined the group, but couldn't save it for the next time Ladybird starts: {}", result.error())));
                    return;
                }
            }
            publish(move(keys), false);
        });
        return;
    }

    // Making the group again with the same token succeeds, so a response lost the first time does no harm.
    auto operation = m_operation;
    auto path = ByteString::formatted("/v1/groups/{}", enrollment.credentials.group_id);
    send(keys, "PUT"sv, path, {}, {}, [this, operation, keys](Response response) mutable {
        if (operation != m_operation)
            return;
        if (response.response_code == 200u || response.response_code == 201u) {
            auto enrollment = *m_state->enrollment();
            enrollment.group_confirmed = true;
            if (auto result = m_state->save_enrollment(move(enrollment)); result.is_error()) {
                finish_operation(Status::Failed, MUST(String::formatted("Unable to save the group: {}", result.error())));
                return;
            }
            pull(move(keys), [this](Keys keys) { publish(move(keys), false); });
            return;
        }
        if (response.response_code == 409u) {
            finish_operation(Status::KeyRejected, "Another group on this server already has this group's ID."_string);
            return;
        }
        fail_for(response);
    });
}

static Optional<UnixDateTime> captured_at(StringView snapshot)
{
    auto json = JsonValue::from_string(snapshot);
    if (json.is_error() || !json.value().is_object())
        return {};
    auto milliseconds = json.value().as_object().get_integer<i64>("captured_at"sv);
    if (!milliseconds.has_value())
        return {};
    return UnixDateTime::from_milliseconds_since_epoch(*milliseconds);
}

void SyncCoordinator::pull(Keys keys, Function<void(Keys)> then)
{
    auto operation = m_operation;
    auto path = ByteString::formatted("/v1/groups/{}/windows", m_state->enrollment()->credentials.group_id);
    send(keys, "GET"sv, path, {}, {}, [this, operation, keys, then = move(then)](Response response) mutable {
        if (operation != m_operation)
            return;
        if (response.response_code != 200u) {
            fail_for(response);
            return;
        }

        auto json = JsonValue::from_string(response.body);
        if (json.is_error() || !json.value().is_object()) {
            finish_operation(Status::Failed, "The sync server sent a response that isn't JSON."_string);
            return;
        }
        auto const& object = json.value().as_object();
        auto generation = object.get_integer<i64>("generation"sv);
        auto records = object.get_array("records"sv);
        if (!generation.has_value() || !records.has_value()) {
            finish_operation(Status::Failed, "The sync server sent a response without records."_string);
            return;
        }

        auto const& group_id = m_state->enrollment()->credentials.group_id;
        auto window_state = m_state->window_state();
        // A new generation means the server was restored from a backup, so what this device knew of it is stale.
        if (*generation != window_state.generation) {
            auto held_snapshot = move(window_state.held_snapshot);
            window_state = SyncWindowState { .generation = *generation, .etag = {}, .acknowledged_snapshot = {}, .acknowledged_at = {}, .held_snapshot = move(held_snapshot) };
        }
        window_state.etag.clear();

        Optional<ByteString> own_snapshot;
        Vector<SyncRemoteWindows> remote_windows;
        size_t unreadable_records = 0;

        records->for_each([&](JsonValue const& record) {
            if (!record.is_object())
                return;
            auto device_id = record.as_object().get_string("device_id"sv);
            auto etag = record.as_object().get_string("etag"sv);
            auto payload = record.as_object().get_string("payload"sv);
            if (!device_id.has_value() || !WebView::SyncCrypto::is_valid_id(*device_id) || !etag.has_value() || !is_valid_etag(*etag) || !payload.has_value())
                return;

            auto envelope = decode_base64url(*payload);
            if (envelope.is_error())
                return;
            auto plaintext = WebView::SyncCrypto::open_record(keys.encryption_key, group_id, WINDOWS_COLLECTION, *device_id, envelope.value());
            if (*device_id == m_state->device_id()) {
                window_state.etag = etag.release_value();
                if (!plaintext.is_error() && Utf8View { StringView { plaintext.value() } }.validate())
                    own_snapshot = ByteString { plaintext.value().bytes() };
                return;
            }
            if (plaintext.is_error() || !Utf8View { StringView { plaintext.value() } }.validate()) {
                ++unreadable_records;
                return;
            }
            ByteString snapshot { plaintext.value().bytes() };
            if (SyncSnapshot::parse(snapshot).has_value())
                remote_windows.append({ .device_id = device_id.release_value(), .snapshot = move(snapshot) });
        });

        // What the server holds for this device is what it last accepted, even if the response to that was lost.
        if (own_snapshot != window_state.acknowledged_snapshot) {
            window_state.acknowledged_at = own_snapshot.has_value() ? captured_at(*own_snapshot) : Optional<UnixDateTime> {};
            window_state.acknowledged_snapshot = move(own_snapshot);
        }

        if (auto result = m_state->save_window_state(move(window_state)); result.is_error()) {
            finish_operation(Status::Failed, MUST(String::formatted("Unable to save the sync state: {}", result.error())));
            return;
        }
        if (auto result = m_state->save_remote_windows(move(remote_windows)); result.is_error()) {
            finish_operation(Status::Failed, MUST(String::formatted("Unable to save the other devices' windows: {}", result.error())));
            return;
        }
        if (unreadable_records > 0)
            m_message = MUST(String::formatted("{} device(s) sent windows that this device couldn't read.", unreadable_records));
        notify_observers();
        then(move(keys));
    });
}

ErrorOr<Optional<ByteString>> SyncCoordinator::snapshot_to_publish()
{
    auto const& window_state = m_state->window_state();

    // A device that doesn't share its windows withdraws them. One without a record has none to withdraw.
    if (!m_state->shares_windows()) {
        if (!window_state.etag.has_value() || window_state.acknowledged_snapshot == SyncSnapshot::withdrawn())
            return OptionalNone {};
        return SyncSnapshot::withdrawn();
    }

    auto snapshot = TRY(m_capture_snapshot());
    if (m_is_holding) {
        // Windows that show web pages again speak for themselves.
        if (!SyncSnapshot::has_no_windows(snapshot)) {
            release_held_windows();
            return snapshot;
        }
        return window_state.held_snapshot;
    }
    return snapshot;
}

void SyncCoordinator::publish(Keys keys, bool is_retry)
{
    auto snapshot_or_nothing = snapshot_to_publish();
    if (snapshot_or_nothing.is_error()) {
        // The bookmarks can still sync.
        m_deferred_failure = MUST(String::formatted("Unable to capture this device's windows: {}", snapshot_or_nothing.error()));
        finish_windows(move(keys));
        return;
    }
    if (!snapshot_or_nothing.value().has_value()) {
        finish_windows(move(keys));
        return;
    }
    auto snapshot = snapshot_or_nothing.release_value().release_value();

    auto const& window_state = m_state->window_state();
    auto now = UnixDateTime::now();
    if (window_state.acknowledged_snapshot.has_value() && window_state.acknowledged_at.has_value()
        && SyncSnapshot::have_same_windows(snapshot, *window_state.acknowledged_snapshot)
        && now - *window_state.acknowledged_at < REPUBLISH_INTERVAL) {
        finish_windows(move(keys));
        return;
    }

    auto const& credentials = m_state->enrollment()->credentials;
    auto envelope = WebView::SyncCrypto::seal_record(keys.encryption_key, credentials.group_id, WINDOWS_COLLECTION, m_state->device_id(), snapshot.bytes());
    if (envelope.is_error()) {
        finish_operation(Status::Failed, MUST(String::formatted("Unable to encrypt this device's windows: {}", envelope.error())));
        return;
    }

    Vector<HTTP::Header> headers;
    headers.append({ "Content-Type"sv, "application/json"sv });
    headers.append({ "X-Group-Generation"sv, ByteString::number(window_state.generation) });
    if (window_state.etag.has_value())
        headers.append({ "If-Match"sv, window_state.etag->to_byte_string() });
    else
        headers.append({ "If-None-Match"sv, "*"sv });

    JsonObject body;
    body.set("payload"sv, MUST(encode_base64url(envelope.value(), AK::OmitPadding::Yes)));

    auto operation = m_operation;
    auto path = ByteString::formatted("/v1/groups/{}/windows/{}", credentials.group_id, m_state->device_id());
    send(keys, "PUT"sv, path, move(headers), body.serialized().to_byte_string(), [this, operation, keys, is_retry, snapshot = move(snapshot), now](Response response) mutable {
        if (operation != m_operation)
            return;

        if (response.response_code == 200u) {
            auto etag = acknowledged_etag_of(response);
            if (!etag.has_value()) {
                finish_operation(Status::Failed, "The sync server accepted this device's windows without a valid ETag."_string);
                return;
            }

            auto window_state = m_state->window_state();
            window_state.etag = move(etag);
            window_state.acknowledged_snapshot = move(snapshot);
            window_state.acknowledged_at = now;
            if (auto result = m_state->save_window_state(move(window_state)); result.is_error()) {
                finish_operation(Status::Failed, MUST(String::formatted("Unable to save the sync state: {}", result.error())));
                return;
            }
            finish_windows(move(keys));
            return;
        }

        // Another write got in first, or the response was lost and this write may have landed. Either way, look at what
        // the server holds now, and try once more against it.
        if (!is_retry && (response.had_network_error || response.response_code == 412u)) {
            pull(move(keys), [this](Keys keys) { publish(move(keys), true); });
            return;
        }
        if (response.response_code == 413u) {
            m_deferred_failure = "This device has too many tabs to sync."_string;
            finish_windows(move(keys));
            return;
        }
        fail_for(response);
    });
}

bool SyncCoordinator::syncs_bookmarks_now() const
{
    return m_bookmark_store && m_bookmark_store->can_sync() && m_state->syncs_bookmarks();
}

void SyncCoordinator::finish_windows(Keys keys)
{
    if (!syncs_bookmarks_now()) {
        finish_operation(Status::Idle);
        return;
    }
    pull_bookmarks(move(keys), false, false);
}

void SyncCoordinator::pull_bookmarks(Keys keys, bool is_retry, bool is_full_pull)
{
    auto const& group_id = m_state->enrollment()->credentials.group_id;
    Optional<BookmarkStore::SyncPosition> position;
    if (!is_full_pull)
        position = m_bookmark_store->sync_position(group_id);

    // A profile that hasn't read the collection yet reads all of it. The Hub sends sync requests without a query.
    auto path = position.has_value()
        ? ByteString::formatted("/v1/groups/{}/bookmarks/after/{}", group_id, position->version)
        : ByteString::formatted("/v1/groups/{}/bookmarks", group_id);

    auto operation = m_operation;
    send(keys, "GET"sv, path, {}, {}, [this, operation, keys, is_retry, position](Response response) mutable {
        if (operation != m_operation)
            return;
        if (!syncs_bookmarks_now()) {
            finish_operation(Status::Idle);
            return;
        }
        if (response.response_code != 200u) {
            fail_for(response);
            return;
        }

        auto json = JsonValue::from_string(response.body);
        if (json.is_error() || !json.value().is_object()) {
            finish_operation(Status::Failed, "The sync server sent a response that isn't JSON."_string);
            return;
        }
        auto const& object = json.value().as_object();
        auto generation = object.get_integer<i64>("generation"sv);
        auto version = object.get_integer<i64>("version"sv);
        auto records = object.get_array("records"sv);
        if (!generation.has_value() || !version.has_value() || *version < 0 || !records.has_value()) {
            finish_operation(Status::Failed, "The sync server sent a response without bookmarks."_string);
            return;
        }

        // A new generation means the server was restored from a backup, and an older version means the same. Either
        // way, what this profile read of it is stale.
        if (position.has_value() && (*generation != position->generation || *version < position->version)) {
            pull_bookmarks(move(keys), is_retry, true);
            return;
        }

        auto const& group_id = m_state->enrollment()->credentials.group_id;
        Vector<BookmarkRecords::Record> pulled;
        Vector<String> unreadable_ids;
        records->for_each([&](JsonValue const& value) {
            if (!value.is_object())
                return;
            auto record_id = value.as_object().get_string("record_id"sv);
            auto payload = value.as_object().get_string("payload"sv);
            if (!record_id.has_value() || !BookmarkRecords::is_valid_item_id(*record_id) || !payload.has_value())
                return;

            auto record = [&]() -> Optional<BookmarkRecords::Record> {
                auto envelope = decode_base64url(*payload);
                if (envelope.is_error())
                    return {};
                auto plaintext = WebView::SyncCrypto::open_record(keys.encryption_key, group_id, BOOKMARKS_COLLECTION, *record_id, envelope.value());
                if (plaintext.is_error() || !Utf8View { StringView { plaintext.value() } }.validate())
                    return {};
                return BookmarkRecords::parse(*record_id, StringView { plaintext.value() });
            }();
            if (record.has_value())
                pulled.append(record.release_value());
            else
                unreadable_ids.append(record_id.release_value());
        });

        BookmarkStore::SyncPosition new_position { .generation = *generation, .version = *version };
        if (auto result = m_bookmark_store->apply_pull(group_id, new_position, move(pulled), !position.has_value(), unreadable_ids); result.is_error()) {
            finish_operation(Status::Failed, MUST(String::formatted("Unable to save the group's bookmarks: {}", result.error())));
            return;
        }
        if (!unreadable_ids.is_empty())
            m_message = MUST(String::formatted("{} bookmark(s) came from a device that this one couldn't read.", unreadable_ids.size()));
        upload_bookmarks(move(keys), new_position, m_bookmark_store->pending_records(), is_retry);
    });
}

void SyncCoordinator::upload_bookmarks(Keys keys, BookmarkStore::SyncPosition position, Vector<BookmarkRecords::Record> pending, bool is_retry)
{
    if (pending.is_empty()) {
        finish_operation(Status::Idle);
        return;
    }

    auto const& group_id = m_state->enrollment()->credentials.group_id;
    JsonArray entries;
    Vector<BookmarkRecords::Record> batch;
    size_t batch_size = 0;
    size_t sent = 0;
    for (; sent < pending.size(); ++sent) {
        auto const& record = pending[sent];
        auto payload = BookmarkRecords::serialize(record);
        auto envelope = WebView::SyncCrypto::seal_record(keys.encryption_key, group_id, BOOKMARKS_COLLECTION, record.id, payload.bytes());
        if (envelope.is_error()) {
            finish_operation(Status::Failed, MUST(String::formatted("Unable to encrypt a bookmark: {}", envelope.error())));
            return;
        }
        auto encoded = MUST(encode_base64url(envelope.value(), AK::OmitPadding::Yes));
        auto size = encoded.bytes().size() + record.id.bytes().size();
        // Tombstones go in requests of their own, so that a collection that's full can still shrink.
        if (!batch.is_empty() && (batch_size + size > BOOKMARK_BATCH_SIZE || record.deleted != batch.first().deleted))
            break;
        batch_size += size;

        JsonObject entry;
        entry.set("record_id"sv, record.id);
        entry.set("payload"sv, move(encoded));
        entries.must_append(move(entry));
        batch.append(record);
    }
    pending.remove(0, sent);

    JsonObject body;
    body.set("records"sv, move(entries));

    Vector<HTTP::Header> headers;
    headers.append({ "Content-Type"sv, "application/json"sv });
    headers.append({ "X-Group-Generation"sv, ByteString::number(position.generation) });
    headers.append({ "If-Match"sv, ByteString::formatted("\"{}\"", position.version) });

    auto operation = m_operation;
    auto path = ByteString::formatted("/v1/groups/{}/bookmarks", group_id);
    send(keys, "POST"sv, path, move(headers), body.serialized().to_byte_string(), [this, operation, keys, position, batch = move(batch), pending = move(pending), is_retry](Response response) mutable {
        if (operation != m_operation)
            return;
        if (!syncs_bookmarks_now()) {
            finish_operation(Status::Idle);
            return;
        }

        if (response.response_code == 200u) {
            Optional<i64> version;
            if (auto json = JsonValue::from_string(response.body); !json.is_error() && json.value().is_object())
                version = json.value().as_object().get_integer<i64>("version"sv);
            if (!version.has_value() || *version <= position.version) {
                finish_operation(Status::Failed, "The sync server accepted the bookmarks without a valid version."_string);
                return;
            }

            BookmarkStore::SyncPosition new_position { .generation = position.generation, .version = *version };
            if (auto result = m_bookmark_store->acknowledge(m_state->enrollment()->credentials.group_id, new_position, batch); result.is_error()) {
                finish_operation(Status::Failed, MUST(String::formatted("Unable to save the group's bookmarks: {}", result.error())));
                return;
            }
            upload_bookmarks(move(keys), new_position, move(pending), is_retry);
            return;
        }

        // Another device wrote first, or the response was lost and the write may have landed. Either way, merge what
        // the server holds now, and try once more against it.
        if (!is_retry && (response.had_network_error || response.response_code == 412u)) {
            pull_bookmarks(move(keys), true, false);
            return;
        }
        if (response.response_code == 413u) {
            finish_operation(Status::Failed, "There are too many bookmarks to sync."_string);
            return;
        }
        fail_for(response);
    });
}

void SyncCoordinator::set_bookmark_store(BookmarkStore* bookmark_store)
{
    m_bookmark_store = bookmark_store;
}

ErrorOr<void> SyncCoordinator::set_syncs_bookmarks(bool syncs_bookmarks)
{
    if (syncs_bookmarks && (!m_bookmark_store || !m_bookmark_store->can_sync()))
        return Error::from_string_literal("This profile's bookmarks can't sync");
    TRY(m_state->set_syncs_bookmarks(syncs_bookmarks));
    notify_observers();
    if (syncs_bookmarks)
        sync_now();
    return {};
}

void SyncCoordinator::bookmarks_changed()
{
    // A pull changes the bookmarks too, while an operation is under way.
    if (m_is_busy || !syncs_bookmarks_now() || m_status != Status::Idle)
        return;
    if (!m_timer->is_active() || m_timer->interval() > BOOKMARK_CHANGE_DELAY)
        m_timer->restart(BOOKMARK_CHANGE_DELAY);
}

void SyncCoordinator::send(Keys const& keys, ByteString method, StringView path, Vector<HTTP::Header> headers, ByteString body, Function<void(Response)> on_response)
{
    auto server = m_state->enrollment()->credentials.server_url.serialize();
    auto base = server.bytes_as_string_view().trim("/"sv, TrimMode::Right);
    auto url = URL::Parser::basic_parse(ByteString::formatted("{}{}", base, path));
    if (!url.has_value()) {
        on_response({ .had_network_error = true, .response_code = {}, .body = {} });
        return;
    }

    headers.append({ "Authorization"sv, ByteString::formatted("Bearer {}", keys.token) });
    m_stop_request = m_send_request(move(method), *url, move(headers), move(body), move(on_response));
}

bool SyncCoordinator::fail_for(Response const& response)
{
    auto error_code = error_code_of(response);

    if (response.had_network_error || !response.response_code.has_value()) {
        finish_operation(Status::Failed, "Unable to reach the sync server."_string);
    } else if (*response.response_code == 401u) {
        finish_operation(Status::KeyRejected, "The sync server refused this group's key."_string);
    } else if ((*response.response_code == 404 && error_code.has_value() && *error_code == "group_not_found"sv) || (*response.response_code == 410u && error_code.has_value() && *error_code == "group_deleted"sv)) {
        finish_operation(Status::GroupGone, "This group no longer exists on the sync server."_string);
    } else if (*response.response_code == 413u) {
        finish_operation(Status::Failed, "This device has too many tabs to sync."_string);
    } else {
        finish_operation(Status::Failed, MUST(String::formatted("The sync server answered with status {}.", *response.response_code)));
    }
    return true;
}

void SyncCoordinator::start_operation()
{
    VERIFY(!m_is_busy);
    m_is_busy = true;
    m_deferred_failure.clear();
    ++m_operation;
    m_status_before_operation = m_status;
    set_status(Status::Syncing, {});
}

void SyncCoordinator::cancel_operation()
{
    if (!m_is_busy)
        return;
    ++m_operation;
    m_is_busy = false;
    m_sync_again = false;
    m_status = m_status_before_operation;
    if (auto stop = move(m_stop_request))
        stop();
}

void SyncCoordinator::finish_operation(Status status, String message)
{
    m_is_busy = false;
    m_stop_request = nullptr;

    // A part of the operation that failed without stopping the rest.
    if (auto failure = move(m_deferred_failure); failure.has_value() && status == Status::Idle) {
        status = Status::Failed;
        message = failure.release_value();
    }

    if (m_is_joining) {
        m_is_joining = false;
        if (auto result = m_state->clear_enrollment(); result.is_error())
            warnln("Unable to forget the group that this device couldn't join: {}", result.error());
        m_failures = 0;
        status = Status::NotEnrolled;
        message = MUST(String::formatted("Couldn't join the group. {}", message));
    }

    if (status == Status::Idle) {
        m_failures = 0;
        m_last_synced_at = UnixDateTime::now();
        // A warning from this operation, such as about unreadable records, stays until the next one.
        if (message.is_empty() && m_status == Status::Syncing)
            message = m_message;
    } else if (status == Status::Failed) {
        ++m_failures;
    }
    set_status(status, move(message));

    if (status == Status::Idle || status == Status::Failed)
        schedule_next_sync();

    if (m_sync_again) {
        m_sync_again = false;
        Core::deferred_invoke([this] { sync_now(); });
    }
}

void SyncCoordinator::schedule_next_sync()
{
    auto delay = SYNC_INTERVAL;
    if (m_failures > 0) {
        auto shift = min(m_failures - 1, 6u);
        delay = min(AK::Duration::from_seconds(SYNC_INTERVAL.to_seconds() << shift), MAXIMUM_BACKOFF);
    }
    // Spread the devices of a group out, so they don't all come back at once.
    auto jitter = AK::Duration::from_milliseconds(get_random_uniform(static_cast<u32>(delay.to_milliseconds() / 5) + 1));
    m_timer->restart(delay + jitter);
}

void SyncCoordinator::set_status(Status status, String message)
{
    m_status = status;
    m_message = move(message);
    notify_observers();
}

void SyncCoordinator::add_observer(SyncObserver& observer)
{
    m_observers.set(&observer);
}

void SyncCoordinator::remove_observer(SyncObserver& observer)
{
    m_observers.remove(&observer);
}

void SyncCoordinator::notify_observers()
{
    // An observer may go away while hearing of the change.
    auto observers = m_observers;
    for (auto* observer : observers) {
        if (m_observers.contains(observer))
            observer->sync_state_changed();
    }
}

}
