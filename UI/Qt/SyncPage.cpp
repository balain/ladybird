/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <LibURL/Parser.h>
#include <LibWebView/Forward.h>
#include <UI/Qt/Application.h>
#include <UI/Qt/StringUtils.h>
#include <UI/Qt/SyncPage.h>
#include <UI/Qt/SyncSnapshot.h>

#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

namespace Ladybird {

static StringView status_name(SyncCoordinator::Status status)
{
    switch (status) {
    case SyncCoordinator::Status::NotEnrolled:
        return "notEnrolled"sv;
    case SyncCoordinator::Status::Idle:
        return "idle"sv;
    case SyncCoordinator::Status::Syncing:
        return "syncing"sv;
    case SyncCoordinator::Status::Failed:
        return "failed"sv;
    case SyncCoordinator::Status::KeyRejected:
        return "keyRejected"sv;
    case SyncCoordinator::Status::GroupGone:
        return "groupGone"sv;
    }
    VERIFY_NOT_REACHED();
}

// The dialogs have no parent window, which could close while they're open, and keep the whole application waiting.
static void show_pairing_string(String const& pairing_string)
{
    QDialog dialog;
    dialog.setWindowModality(Qt::ApplicationModal);
    dialog.setWindowTitle("Pair Another Device");

    auto* layout = new QVBoxLayout(&dialog);
    auto* explanation = new QLabel("Paste this pairing string into about:sync on your other device. Anyone who has it can read and change this group's windows, so only share it with your own devices.");
    explanation->setWordWrap(true);
    layout->addWidget(explanation);

    auto* row = new QHBoxLayout;
    auto* field = new QLineEdit(qstring_from_ak_string(pairing_string));
    field->setReadOnly(true);
    field->setMinimumWidth(420);
    row->addWidget(field);
    auto* copy = new QPushButton("Copy");
    QObject::connect(copy, &QPushButton::clicked, [field] {
        QApplication::clipboard()->setText(field->text());
    });
    row->addWidget(copy);
    layout->addLayout(row);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    dialog.exec();
}

static Optional<String> ask_for_pairing_string()
{
    QDialog dialog;
    dialog.setWindowModality(Qt::ApplicationModal);
    dialog.setWindowTitle("Join a Sync Group");

    auto* layout = new QVBoxLayout(&dialog);
    auto* explanation = new QLabel("Paste the pairing string from about:sync on a device that is already in the group.");
    explanation->setWordWrap(true);
    layout->addWidget(explanation);

    auto* field = new QLineEdit;
    field->setPlaceholderText("ladybird-sync:1:…");
    field->setMinimumWidth(420);
    field->setEchoMode(QLineEdit::Password);
    layout->addWidget(field);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText("Join");
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted)
        return {};
    return ak_string_from_qstring(field->text());
}

static bool confirm(QString const& title, QString const& text, QString const& action)
{
    QMessageBox box(QMessageBox::Warning, title, text, QMessageBox::Cancel);
    box.setWindowModality(Qt::ApplicationModal);
    auto* button = box.addButton(action, QMessageBox::DestructiveRole);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    return box.clickedButton() == button;
}

// A dialog runs the event loop, during which the page can close. Each page has an ID of its own, which a page opened
// meanwhile doesn't share, even at the same address.
static HashTable<u64> s_open_pages;

SyncPage::SyncPage(u64 web_ui_id, WebView::IsPrivate is_private)
    : WebUIPage(web_ui_id)
    , m_is_private(is_private == WebView::IsPrivate::Yes)
{
    s_open_pages.set(web_ui_id);
    if (auto* coordinator = Application::sync_coordinator(); coordinator && !m_is_private)
        coordinator->add_observer(*this);
}

SyncPage::~SyncPage()
{
    s_open_pages.remove(web_ui_id());
    if (auto* coordinator = Application::sync_coordinator(); coordinator && !m_is_private)
        coordinator->remove_observer(*this);
}

void SyncPage::received_message(String const& name, JsonValue const& data)
{
    auto* coordinator = Application::sync_coordinator();
    if (name == "loadSyncState"sv || !coordinator || m_is_private) {
        send_state();
        return;
    }

    // Every other message is an action, which the user has to have asked for. The page goes back to what's so, as a
    // checkbox would otherwise show a change that didn't happen.
    if (!consume_user_activation()) {
        send_state();
        return;
    }

    auto report = [&](ErrorOr<void> result) {
        if (result.is_error())
            send_state(MUST(String::formatted("{}", result.error())));
        else
            send_state();
    };

    if (name == "createGroup"sv) {
        auto server_url_string = data.is_object() ? data.as_object().get_string("serverUrl"sv) : Optional<String> {};
        auto server_url = server_url_string.has_value() ? URL::Parser::basic_parse(server_url_string->bytes_as_string_view().trim_whitespace()) : Optional<URL::URL> {};
        if (!server_url.has_value()) {
            send_state("That isn't a valid server address."_string);
            return;
        }
        report(coordinator->create_group(*server_url));
    } else if (name == "joinGroup"sv) {
        auto page_id = web_ui_id();
        auto pairing_string = ask_for_pairing_string();
        if (!s_open_pages.contains(page_id) || !pairing_string.has_value())
            return;
        report(coordinator->join_group(*pairing_string));
    } else if (name == "showPairingString"sv) {
        auto pairing_string = coordinator->pairing_string();
        if (pairing_string.is_error()) {
            report(pairing_string.release_error());
            return;
        }
        show_pairing_string(pairing_string.value());
    } else if (name == "syncNow"sv) {
        coordinator->sync_now();
    } else if (name == "setSharesWindows"sv) {
        auto shares_windows = data.is_object() ? data.as_object().get_bool("sharesWindows"sv) : Optional<bool> {};
        if (!shares_windows.has_value()) {
            send_state();
            return;
        }
        report(coordinator->set_shares_windows(*shares_windows));
    } else if (name == "setSyncsBookmarks"sv) {
        auto syncs_bookmarks = data.is_object() ? data.as_object().get_bool("syncsBookmarks"sv) : Optional<bool> {};
        if (!syncs_bookmarks.has_value()) {
            send_state();
            return;
        }
        report(coordinator->set_syncs_bookmarks(*syncs_bookmarks));
    } else if (name == "leaveGroup"sv) {
        // The coordinator outlives the page, so the answer counts even if the page closes meanwhile.
        if (confirm("Leave Sync Group", "This device will stop syncing, and its windows will disappear from the group's other devices.", "Leave"))
            coordinator->leave_group();
    } else if (name == "deleteGroup"sv) {
        if (confirm("Delete Sync Group", "This deletes the group and everything in it from the sync server, for every device in it. The other devices will stop syncing.", "Delete"))
            coordinator->delete_group();
    }
}

void SyncPage::send_state(Optional<String> error)
{
    JsonObject state;
    auto* coordinator = Application::sync_coordinator();
    state.set("available"sv, coordinator != nullptr && !m_is_private);
    state.set("private"sv, m_is_private);
    if (error.has_value())
        state.set("error"sv, error.release_value());

    if (!coordinator || m_is_private) {
        send_message("syncState"_string, move(state));
        return;
    }

    auto const& sync_state = coordinator->state();
    auto const& enrollment = sync_state.enrollment();
    state.set("enrolled"sv, enrollment.has_value());
    state.set("status"sv, status_name(coordinator->status()));
    state.set("message"sv, coordinator->message());
    state.set("device"sv, sync_state.device_id());
    state.set("sharesWindows"sv, sync_state.shares_windows());
    if (auto const* bookmark_store = coordinator->bookmark_store(); bookmark_store && bookmark_store->can_sync()) {
        state.set("syncsBookmarks"sv, sync_state.syncs_bookmarks());
    } else {
        state.set("syncsBookmarks"sv, false);
        auto reason = bookmark_store ? bookmark_store->reason_it_cannot_sync() : Optional<String> {};
        state.set("bookmarksUnavailable"sv, reason.value_or("This profile's bookmarks can't sync."_string));
    }
    if (auto last_synced_at = coordinator->last_synced_at(); last_synced_at.has_value())
        state.set("lastSyncedAt"sv, last_synced_at->milliseconds_since_epoch());

    if (enrollment.has_value()) {
        state.set("server"sv, enrollment->credentials.server_url.serialize());
        state.set("group"sv, enrollment->credentials.group_id);

        JsonArray devices;
        auto now = UnixDateTime::now();
        for (auto const& remote : sync_state.remote_windows()) {
            auto snapshot = SyncSnapshot::parse(remote.snapshot);
            if (!snapshot.has_value() || SyncSnapshot::is_too_old(*snapshot, now))
                continue;
            snapshot->set("device_id"sv, remote.device_id);
            MUST(devices.append(snapshot.release_value()));
        }
        state.set("devices"sv, move(devices));
    }

    send_message("syncState"_string, move(state));
}

}
