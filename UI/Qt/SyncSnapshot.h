/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/JsonObject.h>
#include <AK/Optional.h>
#include <AK/Span.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibURL/URL.h>

// The window snapshot that a device shares with its group, as UTF-8 JSON:
//
//     {"device_name": ..., "captured_at": <ms>, "windows": [{"tabs": [{"url", "title", "pinned"}], "active_tab_index"}]}
//
// A device that leaves its group replaces its snapshot with {"withdrawn": true}.
namespace Ladybird::SyncSnapshot {

struct Tab {
    URL::URL url;
    String title;
    bool pinned { false };
};

struct Window {
    Vector<Tab> tabs;
    size_t active_tab_index { 0 };
    bool is_private { false };
    bool is_popup { false };
};

// Only regular windows go into a snapshot, and only their web pages. A window left with no tabs goes too.
ErrorOr<ByteString> serialize(StringView device_name, UnixDateTime captured_at, ReadonlySpan<Window>);

ByteString withdrawn();

// Whether two snapshots show the same windows, whenever they were taken.
bool have_same_windows(StringView, StringView);

// The snapshot, checked and with anything but web pages left out, or nothing if it isn't a snapshot or was withdrawn.
// Each window's active tab index counts only the tabs that are left.
Optional<JsonObject> parse(StringView);

// Whether a snapshot shows no windows, as when it was withdrawn, or every window was private or showed no web pages.
bool has_no_windows(StringView);

// Other devices stop showing a snapshot this long after it was taken, since its device has likely stopped syncing.
constexpr auto MAXIMUM_AGE = AK::Duration::from_seconds(30 * 24 * 60 * 60);
bool is_too_old(JsonObject const& parsed, UnixDateTime now);

}
