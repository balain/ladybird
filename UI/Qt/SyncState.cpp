/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/Base64.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/Memory.h>
#include <AK/ScopeGuard.h>
#include <LibCore/Directory.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibDatabase/Database.h>
#include <LibDatabase/ResultRow.h>
#include <LibURL/Parser.h>
#include <UI/Qt/SyncState.h>

namespace Ladybird {

static constexpr auto ENROLLMENT_FILE_NAME = "Sync.json"sv;
static constexpr u32 SYNC_SCHEMA_BASELINE_VERSION = 1u;
static constexpr u32 SYNC_SCHEMA_HELD_SNAPSHOT_VERSION = 2u;
static constexpr u32 SYNC_SCHEMA_BOOKMARKS_VERSION = 3u;

static constexpr size_t MAXIMUM_TEXT_SIZE = 256;
static constexpr size_t MAXIMUM_REMOTE_DEVICES = 64;

static ErrorOr<void> migrate(Database::Database& database)
{
    auto migrations = to_array<Database::Migration>({
        {
            .version = SYNC_SCHEMA_BASELINE_VERSION,
            .sql = R"#(
                CREATE TABLE IF NOT EXISTS SyncDevice (
                    singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
                    device_id TEXT NOT NULL
                );
                CREATE TABLE IF NOT EXISTS SyncWindowState (
                    group_id TEXT PRIMARY KEY,
                    generation INTEGER NOT NULL,
                    etag TEXT,
                    acknowledged_snapshot TEXT,
                    acknowledged_at INTEGER
                );
                CREATE TABLE IF NOT EXISTS SyncRemoteWindows (
                    group_id TEXT NOT NULL,
                    device_id TEXT NOT NULL,
                    snapshot TEXT NOT NULL,
                    PRIMARY KEY (group_id, device_id)
                );
            )#"sv,
        },
        {
            .version = SYNC_SCHEMA_HELD_SNAPSHOT_VERSION,
            .sql = R"#(
                ALTER TABLE SyncWindowState ADD COLUMN held_snapshot TEXT;
                ALTER TABLE SyncDevice ADD COLUMN shares_windows INTEGER NOT NULL DEFAULT 1;
            )#"sv,
        },
        {
            .version = SYNC_SCHEMA_BOOKMARKS_VERSION,
            .sql = R"#(
                ALTER TABLE SyncDevice ADD COLUMN syncs_bookmarks INTEGER NOT NULL DEFAULT 0;
            )#"sv,
        },
    });

    if (TRY(database.migrate("Sync"sv, migrations)) == Database::MigrationOutcome::DatabaseTooNew)
        return Error::from_string_literal("The sync database is newer than this version of Ladybird");
    return {};
}

static ErrorOr<SyncState::Statements> prepare_statements(Database::Database& database)
{
    SyncState::Statements statements;
    statements.select_device_id = TRY(database.prepare_statement("SELECT device_id, shares_windows, syncs_bookmarks FROM SyncDevice WHERE singleton = 1;"sv));
    statements.insert_device_id = TRY(database.prepare_statement("INSERT INTO SyncDevice (singleton, device_id) VALUES (1, :device_id);"sv));
    statements.update_shares_windows = TRY(database.prepare_statement("UPDATE SyncDevice SET shares_windows = :shares_windows WHERE singleton = 1;"sv));
    statements.update_syncs_bookmarks = TRY(database.prepare_statement("UPDATE SyncDevice SET syncs_bookmarks = :syncs_bookmarks WHERE singleton = 1;"sv));
    statements.select_window_state = TRY(database.prepare_statement(
        "SELECT generation, etag, acknowledged_snapshot, acknowledged_at, held_snapshot FROM SyncWindowState WHERE group_id = :group_id;"sv));
    statements.upsert_window_state = TRY(database.prepare_statement(R"#(
        INSERT OR REPLACE INTO SyncWindowState (group_id, generation, etag, acknowledged_snapshot, acknowledged_at, held_snapshot)
        VALUES (:group_id, :generation, :etag, :acknowledged_snapshot, :acknowledged_at, :held_snapshot);
    )#"sv));
    statements.select_remote_windows = TRY(database.prepare_statement(
        "SELECT device_id, snapshot FROM SyncRemoteWindows WHERE group_id = :group_id ORDER BY device_id;"sv));
    statements.delete_remote_windows = TRY(database.prepare_statement("DELETE FROM SyncRemoteWindows;"sv));
    statements.insert_remote_windows = TRY(database.prepare_statement(
        "INSERT INTO SyncRemoteWindows (group_id, device_id, snapshot) VALUES (:group_id, :device_id, :snapshot);"sv));
    statements.delete_group_window_state = TRY(database.prepare_statement("DELETE FROM SyncWindowState;"sv));
    return statements;
}

ErrorOr<NonnullOwnPtr<SyncState>> SyncState::create(ByteString config_directory, ByteString data_directory)
{
    TRY(Core::Directory::create(data_directory, Core::Directory::CreateDirectories::Yes));
    auto database = TRY(Database::Database::create(data_directory, "Sync"sv));
    return create_for_testing(move(config_directory), move(database));
}

ErrorOr<NonnullOwnPtr<SyncState>> SyncState::create_for_testing(ByteString config_directory, NonnullRefPtr<Database::Database> database)
{
    TRY(migrate(*database));
    auto statements = TRY(prepare_statements(*database));

    auto enrollment_path = LexicalPath::join(config_directory, ENROLLMENT_FILE_NAME).string();
    auto state = adopt_own(*new SyncState(move(enrollment_path), move(database), statements));
    TRY(state->load());
    return state;
}

SyncState::SyncState(ByteString enrollment_path, NonnullRefPtr<Database::Database> database, Statements const& statements)
    : m_enrollment_path(move(enrollment_path))
    , m_database(move(database))
    , m_statements(statements)
{
}

static ErrorOr<Optional<SyncEnrollment>> read_enrollment(ByteString const& path)
{
    auto file = Core::File::open(path, Core::File::OpenMode::Read);
    if (file.is_error()) {
        if (file.error().is_errno() && file.error().code() == ENOENT)
            return OptionalNone {};
        return file.release_error();
    }

    auto contents = TRY(file.value()->read_until_eof());
    ScopeGuard clear_contents = [&] { secure_zero(contents.data(), contents.size()); };
    auto json = TRY(JsonValue::from_string(contents));
    if (!json.is_object())
        return Error::from_string_literal("The sync enrollment is not an object");
    auto const& object = json.as_object();

    auto server_url_string = object.get_string("server_url"sv);
    auto group_id = object.get_string("group_id"sv);
    auto group_key_string = object.get_string("group_key"sv);
    if (!server_url_string.has_value() || !group_id.has_value() || !group_key_string.has_value())
        return Error::from_string_literal("The sync enrollment is incomplete");

    auto server_url = URL::Parser::basic_parse(*server_url_string);
    if (!server_url.has_value() || !WebView::SyncCrypto::is_valid_server_url(*server_url))
        return Error::from_string_literal("The sync enrollment has an invalid server URL");
    if (!WebView::SyncCrypto::is_valid_id(*group_id))
        return Error::from_string_literal("The sync enrollment has an invalid group ID");

    auto group_key = TRY(decode_base64url(*group_key_string));
    if (group_key.size() != WebView::SyncCrypto::key_length)
        return Error::from_string_literal("The sync enrollment has an invalid group key");

    return SyncEnrollment {
        .credentials = {
            .server_url = server_url.release_value(),
            .group_id = group_id.release_value(),
            .group_key = move(group_key),
        },
        .group_confirmed = object.get_bool("group_confirmed"sv).value_or(false),
    };
}

ErrorOr<void> SyncState::load()
{
    Optional<String> device_id;
    TRY(m_database->try_execute_bound_statement(
        m_statements.select_device_id,
        [](auto&) -> ErrorOr<void> { return {}; },
        [&](Database::ResultRow& row) -> ErrorOr<void> {
            device_id = TRY(row.read_text("device_id"sv, MAXIMUM_TEXT_SIZE));
            m_shares_windows = TRY(row.read_integer<i64>("shares_windows"sv)) != 0;
            m_syncs_bookmarks = TRY(row.read_integer<i64>("syncs_bookmarks"sv)) != 0;
            return {};
        }));

    if (!device_id.has_value() || !WebView::SyncCrypto::is_valid_id(*device_id)) {
        if (device_id.has_value())
            return Error::from_string_literal("The sync database has an invalid device ID");
        device_id = TRY(WebView::SyncCrypto::generate_id());
        TRY(m_database->try_execute_bound_statement(m_statements.insert_device_id, [&](auto& bind) -> ErrorOr<void> {
            return bind("device_id"sv, *device_id);
        }));
    }
    m_device_id = device_id.release_value();

    // An enrollment that can't be read is treated as none, so that the user can join a group again.
    auto enrollment = read_enrollment(m_enrollment_path);
    if (enrollment.is_error()) {
        warnln("Unable to read the sync enrollment: {}", enrollment.error());
        return {};
    }
    m_enrollment = enrollment.release_value();
    if (!m_enrollment.has_value())
        return {};

    auto const& group_id = m_enrollment->credentials.group_id;
    TRY(m_database->try_execute_bound_statement(
        m_statements.select_window_state,
        [&](auto& bind) -> ErrorOr<void> { return bind("group_id"sv, group_id); },
        [&](Database::ResultRow& row) -> ErrorOr<void> {
            m_window_state.generation = TRY(row.read_integer<i64>("generation"sv));
            m_window_state.etag = TRY(row.read_optional_text("etag"sv, MAXIMUM_TEXT_SIZE));
            if (auto snapshot = TRY(row.read_optional_text("acknowledged_snapshot"sv, maximum_snapshot_size)); snapshot.has_value())
                m_window_state.acknowledged_snapshot = snapshot->to_byte_string();
            if (auto at = TRY(row.read_optional_integer<i64>("acknowledged_at"sv)); at.has_value())
                m_window_state.acknowledged_at = UnixDateTime::from_milliseconds_since_epoch(*at);
            if (auto snapshot = TRY(row.read_optional_text("held_snapshot"sv, maximum_snapshot_size)); snapshot.has_value())
                m_window_state.held_snapshot = snapshot->to_byte_string();
            return {};
        }));

    m_remote_windows = TRY(m_database->try_collect_bound_statement<SyncRemoteWindows>(
        m_statements.select_remote_windows,
        MAXIMUM_REMOTE_DEVICES,
        [&](auto& bind) -> ErrorOr<void> { return bind("group_id"sv, group_id); },
        [&](Database::ResultRow& row) -> ErrorOr<SyncRemoteWindows> {
            auto snapshot = TRY(row.read_text("snapshot"sv, maximum_snapshot_size));
            return SyncRemoteWindows {
                .device_id = TRY(row.read_text("device_id"sv, MAXIMUM_TEXT_SIZE)),
                .snapshot = snapshot.to_byte_string(),
            };
        }));
    return {};
}

static ErrorOr<void> write_enrollment(ByteString const& path, SyncEnrollment const& enrollment)
{
    JsonObject object;
    object.set("server_url"sv, enrollment.credentials.server_url.serialize());
    object.set("group_id"sv, enrollment.credentials.group_id);
    object.set("group_key"sv, TRY(encode_base64url(enrollment.credentials.group_key, AK::OmitPadding::Yes)));
    object.set("group_confirmed"sv, enrollment.group_confirmed);
    auto serialized = object.serialized();
    auto contents = TRY(ByteBuffer::copy(serialized.bytes()));
    ScopeGuard clear_contents = [&] { secure_zero(contents.data(), contents.size()); };

    // Write the group key to a file that only the user may read, and swap it in whole, so that a crash never leaves a
    // half-written enrollment behind.
    TRY(Core::Directory::create(LexicalPath { path }.parent(), Core::Directory::CreateDirectories::Yes));
    auto temporary_path = ByteString::formatted("{}.tmp", path);
    (void)Core::System::unlink(temporary_path);
    {
        auto file = TRY(Core::File::open(temporary_path, Core::File::OpenMode::Write | Core::File::OpenMode::MustBeNew, 0600));
        TRY(Core::System::fchmod(file->fd(), 0600));
        TRY(file->write_until_depleted(contents));
    }
    TRY(Core::System::rename(temporary_path, path));
    return {};
}

ErrorOr<void> SyncState::save_enrollment(SyncEnrollment enrollment, Persist persist)
{
    auto is_another_group = !m_enrollment.has_value() || m_enrollment->credentials.group_id != enrollment.credentials.group_id;

    // The choice to sync bookmarks belongs to a group too, even if the profile lost track of the group it was in. It
    // goes before the new group is saved, so that a crash in between can't carry it over.
    if (is_another_group && m_syncs_bookmarks)
        TRY(set_syncs_bookmarks(false));

    if (persist == Persist::Yes)
        TRY(write_enrollment(m_enrollment_path, enrollment));

    // Window state belongs to a group, so joining another group starts over.
    if (is_another_group) {
        m_window_state = {};
        m_remote_windows.clear();
    }
    m_enrollment = move(enrollment);
    return {};
}

ErrorOr<void> SyncState::clear_enrollment()
{
    // The profile leaves the group even if the database or the file can't be cleaned up now.
    if (m_enrollment.has_value())
        secure_zero(m_enrollment->credentials.group_key.data(), m_enrollment->credentials.group_key.size());
    m_enrollment.clear();
    m_window_state = {};
    m_remote_windows.clear();
    // Syncing bookmarks is a choice for each group, so the next one starts without it.
    m_syncs_bookmarks = false;

    TRY(m_database->transaction([&]() -> ErrorOr<void> {
        TRY(m_database->try_execute_bound_statement(m_statements.delete_group_window_state, [](auto&) -> ErrorOr<void> { return {}; }));
        TRY(m_database->try_execute_bound_statement(m_statements.delete_remote_windows, [](auto&) -> ErrorOr<void> { return {}; }));
        TRY(m_database->try_execute_bound_statement(m_statements.update_syncs_bookmarks, [](auto& bind) -> ErrorOr<void> {
            return bind("syncs_bookmarks"sv, static_cast<i64>(0));
        }));
        return {};
    }));
    if (auto result = Core::System::unlink(m_enrollment_path); result.is_error() && !(result.error().is_errno() && result.error().code() == ENOENT))
        return result.release_error();
    return {};
}

ErrorOr<void> SyncState::save_window_state(SyncWindowState state)
{
    VERIFY(m_enrollment.has_value());
    auto const& group_id = m_enrollment->credentials.group_id;
    TRY(m_database->try_execute_bound_statement(m_statements.upsert_window_state, [&](auto& bind) -> ErrorOr<void> {
        TRY(bind("group_id"sv, group_id));
        TRY(bind("generation"sv, state.generation));
        TRY(bind("etag"sv, state.etag));
        Optional<String> acknowledged_snapshot;
        if (state.acknowledged_snapshot.has_value())
            acknowledged_snapshot = TRY(String::from_byte_string(*state.acknowledged_snapshot));
        TRY(bind("acknowledged_snapshot"sv, acknowledged_snapshot));
        TRY(bind("acknowledged_at"sv, state.acknowledged_at));
        Optional<String> held_snapshot;
        if (state.held_snapshot.has_value())
            held_snapshot = TRY(String::from_byte_string(*state.held_snapshot));
        TRY(bind("held_snapshot"sv, held_snapshot));
        return {};
    }));
    m_window_state = move(state);
    return {};
}

ErrorOr<void> SyncState::set_shares_windows(bool shares_windows)
{
    TRY(m_database->try_execute_bound_statement(m_statements.update_shares_windows, [&](auto& bind) -> ErrorOr<void> {
        return bind("shares_windows"sv, static_cast<i64>(shares_windows));
    }));
    m_shares_windows = shares_windows;
    return {};
}

ErrorOr<void> SyncState::set_syncs_bookmarks(bool syncs_bookmarks)
{
    TRY(m_database->try_execute_bound_statement(m_statements.update_syncs_bookmarks, [&](auto& bind) -> ErrorOr<void> {
        return bind("syncs_bookmarks"sv, static_cast<i64>(syncs_bookmarks));
    }));
    m_syncs_bookmarks = syncs_bookmarks;
    return {};
}

ErrorOr<void> SyncState::save_remote_windows(Vector<SyncRemoteWindows> remote_windows)
{
    VERIFY(m_enrollment.has_value());
    if (remote_windows.size() > MAXIMUM_REMOTE_DEVICES)
        remote_windows.shrink(MAXIMUM_REMOTE_DEVICES);

    auto const& group_id = m_enrollment->credentials.group_id;
    TRY(m_database->transaction([&]() -> ErrorOr<void> {
        TRY(m_database->try_execute_bound_statement(m_statements.delete_remote_windows, [](auto&) -> ErrorOr<void> { return {}; }));
        for (auto const& windows : remote_windows) {
            TRY(m_database->try_execute_bound_statement(m_statements.insert_remote_windows, [&](auto& bind) -> ErrorOr<void> {
                TRY(bind("group_id"sv, group_id));
                TRY(bind("device_id"sv, windows.device_id));
                TRY(bind("snapshot"sv, TRY(String::from_byte_string(windows.snapshot))));
                return {};
            }));
        }
        return {};
    }));
    m_remote_windows = move(remote_windows);
    return {};
}

}
