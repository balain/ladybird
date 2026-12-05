/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <LibWebView/Forward.h>
#include <UI/Qt/SyncCoordinator.h>
#include <UI/Qt/WebUIPage.h>

namespace Ladybird {

// about:sync. The page never sees the group key: pairing strings are shown and taken in dialogs of the UI's own.
class SyncPage final
    : public WebUIPage
    , public SyncObserver {
public:
    SyncPage(u64 web_ui_id, WebView::IsPrivate);
    virtual ~SyncPage() override;

    virtual void received_message(String const& name, JsonValue const& data) override;

private:
    virtual void sync_state_changed() override { send_state(); }

    void send_state(Optional<String> error = {});

    bool m_is_private { false };
};

}
