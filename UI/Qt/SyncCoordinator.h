/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/HashTable.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Vector.h>
#include <AK/WeakPtr.h>
#include <LibCore/Forward.h>
#include <LibHTTP/Header.h>
#include <LibURL/URL.h>
#include <UI/Qt/BookmarkStore.h>
#include <UI/Qt/SyncState.h>

namespace Ladybird {

class SyncObserver {
public:
    virtual ~SyncObserver() = default;
    virtual void sync_state_changed() = 0;
};

// Keeps this profile's window snapshot on the group's sync server, and the other devices' snapshots here, and, if this
// device syncs them, the group's bookmarks. The server only ever sees ciphertext and a token derived from the group key.
// Requests go one at a time.
class SyncCoordinator {
public:
    AK_ALLOC_WITH_KMALLOC;

    struct Response {
        bool had_network_error { false };
        Optional<u32> response_code;
        ByteString body;
    };
    // Sends a request, and returns a function that stops it.
    using SendRequest = Function<Function<void()>(ByteString method, URL::URL const&, Vector<HTTP::Header>, ByteString body, Function<void(Response)>)>;
    using CaptureSnapshot = Function<ErrorOr<ByteString>()>;

    static NonnullOwnPtr<SyncCoordinator> create(NonnullOwnPtr<SyncState>, SendRequest, CaptureSnapshot);
    ~SyncCoordinator();

    enum class Status {
        NotEnrolled,
        Idle,
        Syncing,
        Failed,
        // The server refused the group's token, or someone else has the group's ID. Syncing stops until the user
        // leaves the group.
        KeyRejected,
        // The group was deleted, or never existed. Syncing stops until the user leaves the group.
        GroupGone,
    };
    Status status() const { return m_status; }
    String const& message() const { return m_message; }
    Optional<UnixDateTime> last_synced_at() const { return m_last_synced_at; }
    SyncState const& state() const { return *m_state; }

    ErrorOr<void> create_group(URL::URL const& server_url);
    ErrorOr<void> join_group(StringView pairing_string);
    ErrorOr<String> pairing_string() const;

    void sync_now();
    void leave_group();
    void delete_group();

    // Whether this device shares its windows. A device that stops withdraws its snapshot, until the server acknowledges
    // the withdrawal.
    ErrorOr<void> set_shares_windows(bool);

    // Takes the snapshot that stands for this device's windows while no regular window is open: as the last regular
    // window closes, and as Ladybird quits, before any window closes. It's kept until the next launch if need be.
    void hold_windows();
    // The windows that the launch opens don't stand for the user's choice, so only a regular window that opens after it
    // replaces the held snapshot.
    void finish_launching();
    void regular_window_opened();

    // The bookmarks that sync with the group while this device syncs them.
    void set_bookmark_store(BookmarkStore*);
    BookmarkStore const* bookmark_store() const { return m_bookmark_store.ptr(); }
    ErrorOr<void> set_syncs_bookmarks(bool);
    // A change to the bookmarks goes up soon after it's made.
    void bookmarks_changed();

    void add_observer(SyncObserver&);
    void remove_observer(SyncObserver&);

private:
    SyncCoordinator(NonnullOwnPtr<SyncState>, SendRequest, CaptureSnapshot);

    struct Keys {
        ByteString token;
        ByteBuffer encryption_key;
    };
    ErrorOr<Keys> derive_keys() const;

    void schedule_next_sync();
    void start_operation();
    void finish_operation(Status, String message = {});
    void cancel_operation();

    void ensure_group(Keys);
    void pull(Keys, Function<void(Keys)> then);
    void publish(Keys, bool is_retry);
    // The snapshot to share, or nothing if the server's should stay.
    ErrorOr<Optional<ByteString>> snapshot_to_publish();
    void release_held_windows();
    void withdraw(Keys, bool is_retry);
    bool syncs_bookmarks_now() const;
    // Syncs the bookmarks once the windows are done, if this device syncs them.
    void finish_windows(Keys);
    void pull_bookmarks(Keys, bool is_retry, bool is_full_pull);
    void upload_bookmarks(Keys, BookmarkStore::SyncPosition, Vector<BookmarkRecords::Record> pending, bool is_retry);
    void forget_group(String message);

    void send(Keys const&, ByteString method, StringView path, Vector<HTTP::Header>, ByteString body, Function<void(Response)>);
    // Ends the operation for a response that no step expects, and says whether it did.
    bool fail_for(Response const&);

    void set_status(Status, String message);
    void notify_observers();

    NonnullOwnPtr<SyncState> m_state;
    SendRequest m_send_request;
    CaptureSnapshot m_capture_snapshot;

    NonnullRefPtr<Core::Timer> m_timer;
    u32 m_failures { 0 };

    bool m_is_busy { false };
    Optional<String> m_deferred_failure;
    bool m_sync_again { false };
    u64 m_operation { 0 };
    Function<void()> m_stop_request;

    Status m_status { Status::NotEnrolled };
    Status m_status_before_operation { Status::NotEnrolled };
    bool m_is_joining { false };
    // Until this device's windows show web pages again or a regular window opens after the launch, the held snapshot
    // stands for them. A launch starts out holding, so that the windows it opens never replace a published snapshot
    // with an empty one.
    bool m_is_holding { true };
    bool m_has_finished_launching { false };
    String m_message;
    Optional<UnixDateTime> m_last_synced_at;

    WeakPtr<BookmarkStore> m_bookmark_store;

    HashTable<SyncObserver*> m_observers;
};

}
