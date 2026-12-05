/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonArray.h>
#include <AK/JsonValue.h>
#include <AK/Utf8View.h>
#include <LibURL/Parser.h>
#include <UI/Qt/SyncSnapshot.h>

namespace Ladybird::SyncSnapshot {

// Keep a snapshot well inside the 256 KiB that the server takes.
static constexpr size_t MAXIMUM_TABS = 500;
static constexpr size_t MAXIMUM_TITLE_LENGTH = 200;
static constexpr size_t MAXIMUM_URL_LENGTH = 2048;
static constexpr size_t MAXIMUM_DEVICE_NAME_LENGTH = 100;

static bool is_shareable(URL::URL const& url)
{
    return url.scheme().is_one_of("http"sv, "https"sv) && url.serialize().bytes().size() <= MAXIMUM_URL_LENGTH;
}

static String truncated(StringView text, size_t maximum_code_points)
{
    Utf8View view { text };
    if (view.length() <= maximum_code_points)
        return MUST(String::from_utf8(text));
    return MUST(String::from_utf8(view.unicode_substring_view(0, maximum_code_points).as_string()));
}

ErrorOr<ByteString> serialize(StringView device_name, UnixDateTime captured_at, ReadonlySpan<Window> windows)
{
    JsonArray serialized_windows;
    size_t tab_count = 0;

    for (auto const& window : windows) {
        if (window.is_private || window.is_popup)
            continue;

        JsonArray tabs;
        Optional<size_t> active_tab_index;
        for (size_t index = 0; index < window.tabs.size() && tab_count < MAXIMUM_TABS; ++index) {
            auto const& tab = window.tabs[index];
            if (!is_shareable(tab.url))
                continue;
            if (index == window.active_tab_index)
                active_tab_index = tabs.size();

            JsonObject serialized_tab;
            serialized_tab.set("url"sv, tab.url.serialize());
            serialized_tab.set("title"sv, truncated(tab.title, MAXIMUM_TITLE_LENGTH));
            serialized_tab.set("pinned"sv, tab.pinned);
            TRY(tabs.append(move(serialized_tab)));
            ++tab_count;
        }
        if (tabs.is_empty())
            continue;

        JsonObject serialized_window;
        serialized_window.set("tabs"sv, move(tabs));
        serialized_window.set("active_tab_index"sv, static_cast<i64>(active_tab_index.value_or(0)));
        TRY(serialized_windows.append(move(serialized_window)));
    }

    JsonObject snapshot;
    snapshot.set("device_name"sv, truncated(device_name, MAXIMUM_DEVICE_NAME_LENGTH));
    snapshot.set("captured_at"sv, captured_at.milliseconds_since_epoch());
    snapshot.set("windows"sv, move(serialized_windows));
    return snapshot.serialized().to_byte_string();
}

ByteString withdrawn()
{
    return R"({"withdrawn":true})";
}

bool have_same_windows(StringView first, StringView second)
{
    auto windows_of = [](StringView snapshot) -> Optional<ByteString> {
        auto json = JsonValue::from_string(snapshot);
        if (json.is_error() || !json.value().is_object())
            return {};
        auto& object = json.value().as_object();
        object.remove("captured_at"sv);
        return object.serialized().to_byte_string();
    };
    auto first_windows = windows_of(first);
    return first_windows.has_value() && first_windows == windows_of(second);
}

bool has_no_windows(StringView snapshot)
{
    auto parsed = parse(snapshot);
    return !parsed.has_value() || parsed->get_array("windows"sv)->is_empty();
}

bool is_too_old(JsonObject const& parsed, UnixDateTime now)
{
    auto captured_at = UnixDateTime::from_milliseconds_since_epoch(parsed.get_integer<i64>("captured_at"sv).value_or(0));
    return now - captured_at > MAXIMUM_AGE;
}

Optional<JsonObject> parse(StringView snapshot)
{
    auto json = JsonValue::from_string(snapshot);
    if (json.is_error() || !json.value().is_object())
        return {};
    auto const& object = json.value().as_object();
    if (object.get_bool("withdrawn"sv) == true)
        return {};

    auto windows = object.get_array("windows"sv);
    if (!windows.has_value())
        return {};

    JsonArray parsed_windows;
    size_t tab_count = 0;
    windows->for_each([&](JsonValue const& window) {
        if (!window.is_object())
            return;
        auto tabs = window.as_object().get_array("tabs"sv);
        if (!tabs.has_value())
            return;

        auto active_tab_index = window.as_object().get_integer<i64>("active_tab_index"sv).value_or(0);
        i64 tab_index = -1;
        i64 parsed_active_tab_index = 0;
        JsonArray parsed_tabs;
        tabs->for_each([&](JsonValue const& tab) {
            ++tab_index;
            if (!tab.is_object() || tab_count >= MAXIMUM_TABS)
                return;
            auto url_string = tab.as_object().get_string("url"sv);
            if (!url_string.has_value())
                return;
            auto url = URL::Parser::basic_parse(*url_string);
            if (!url.has_value() || !is_shareable(*url))
                return;

            JsonObject parsed_tab;
            parsed_tab.set("url"sv, url->serialize());
            parsed_tab.set("title"sv, truncated(tab.as_object().get_string("title"sv).value_or({}), MAXIMUM_TITLE_LENGTH));
            parsed_tab.set("pinned"sv, tab.as_object().get_bool("pinned"sv).value_or(false));
            if (tab_index <= active_tab_index)
                parsed_active_tab_index = static_cast<i64>(parsed_tabs.size());
            MUST(parsed_tabs.append(move(parsed_tab)));
            ++tab_count;
        });
        if (parsed_tabs.is_empty())
            return;

        JsonObject parsed_window;
        parsed_window.set("tabs"sv, move(parsed_tabs));
        parsed_window.set("active_tab_index"sv, parsed_active_tab_index);
        MUST(parsed_windows.append(move(parsed_window)));
    });

    JsonObject parsed;
    parsed.set("device_name"sv, truncated(object.get_string("device_name"sv).value_or({}), MAXIMUM_DEVICE_NAME_LENGTH));
    parsed.set("captured_at"sv, object.get_integer<i64>("captured_at"sv).value_or(0));
    parsed.set("windows"sv, move(parsed_windows));
    return parsed;
}

}
