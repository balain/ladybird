/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/NonnullRefPtr.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibDatabase/Database.h>
#include <LibWebView/SyncCrypto.h>

namespace Ladybird {

// The group this profile belongs to. It lives in a file that only the user may read, apart from the database.
struct SyncEnrollment {
    WebView::SyncCrypto::GroupCredentials credentials;

    // Until the server confirms that it made the group, the group may not exist yet. Creating it again with the same
    // credentials succeeds, so a lost response does no harm.
    bool group_confirmed { false };
};

// What this profile knows of its group's window records.
struct SyncWindowState {
    i64 generation { 0 };
    Optional<String> etag;
    // The snapshot the server last accepted from this profile, and when.
    Optional<ByteString> acknowledged_snapshot;
    Optional<UnixDateTime> acknowledged_at;
    // The snapshot taken as the last regular window closed or Ladybird quit. It stands for this device's windows until
    // a regular window opens again, or this device's windows have web pages in them again.
    Optional<ByteString> held_snapshot;
};

// Another device's window snapshot, as decrypted from its record. Snapshots are UTF-8 JSON.
struct SyncRemoteWindows {
    String device_id;
    ByteString snapshot;
};

// The sync state of a profile. The device ID belongs to the profile for good. Everything else belongs to the group
// the profile is in, and goes when it leaves.
class SyncState {
public:
    AK_ALLOC_WITH_KMALLOC;

    // A sealed snapshot is at most 256 KiB on the server.
    static constexpr size_t maximum_snapshot_size = 256 * KiB;

    static ErrorOr<NonnullOwnPtr<SyncState>> create(ByteString config_directory, ByteString data_directory);
    static ErrorOr<NonnullOwnPtr<SyncState>> create_for_testing(ByteString config_directory, NonnullRefPtr<Database::Database>);

    String const& device_id() const { return m_device_id; }

    Optional<SyncEnrollment> const& enrollment() const { return m_enrollment; }
    // An enrollment that isn't persisted lasts until this process exits, as for a join that the server hasn't accepted.
    enum class Persist {
        No,
        Yes,
    };
    ErrorOr<void> save_enrollment(SyncEnrollment, Persist = Persist::Yes);
    ErrorOr<void> clear_enrollment();

    // Whether this device shares its windows with the group. Another device's windows show either way.
    bool shares_windows() const { return m_shares_windows; }
    ErrorOr<void> set_shares_windows(bool);

    // Whether this device syncs its bookmarks with the group. Each device chooses for itself, and none does at first.
    bool syncs_bookmarks() const { return m_syncs_bookmarks; }
    ErrorOr<void> set_syncs_bookmarks(bool);

    SyncWindowState const& window_state() const { return m_window_state; }
    ErrorOr<void> save_window_state(SyncWindowState);

    Vector<SyncRemoteWindows> const& remote_windows() const { return m_remote_windows; }
    ErrorOr<void> save_remote_windows(Vector<SyncRemoteWindows>);

    struct Statements {
        Database::StatementID select_device_id { 0 };
        Database::StatementID insert_device_id { 0 };
        Database::StatementID update_shares_windows { 0 };
        Database::StatementID update_syncs_bookmarks { 0 };
        Database::StatementID select_window_state { 0 };
        Database::StatementID upsert_window_state { 0 };
        Database::StatementID select_remote_windows { 0 };
        Database::StatementID delete_remote_windows { 0 };
        Database::StatementID insert_remote_windows { 0 };
        Database::StatementID delete_group_window_state { 0 };
    };

private:
    SyncState(ByteString enrollment_path, NonnullRefPtr<Database::Database>, Statements const&);
    ErrorOr<void> load();

    ByteString m_enrollment_path;
    NonnullRefPtr<Database::Database> m_database;
    Statements m_statements;

    String m_device_id;
    bool m_shares_windows { true };
    bool m_syncs_bookmarks { false };
    Optional<SyncEnrollment> m_enrollment;
    SyncWindowState m_window_state;
    Vector<SyncRemoteWindows> m_remote_windows;
};

}
