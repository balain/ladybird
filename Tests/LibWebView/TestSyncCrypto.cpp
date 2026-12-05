/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Base64.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/SyncCrypto.h>

using namespace WebView;

static SyncCrypto::GroupCredentials credentials(StringView server_url)
{
    return {
        .server_url = URL::Parser::basic_parse(server_url).release_value(),
        .group_id = MUST(SyncCrypto::generate_id()),
        .group_key = MUST(SyncCrypto::generate_group_key()),
    };
}

TEST_CASE(generated_ids_are_valid_and_distinct)
{
    auto first = MUST(SyncCrypto::generate_id());
    auto second = MUST(SyncCrypto::generate_id());
    EXPECT(SyncCrypto::is_valid_id(first));
    EXPECT(SyncCrypto::is_valid_id(second));
    EXPECT_NE(first, second);

    EXPECT(!SyncCrypto::is_valid_id("0123456789ABCDEF0123456789abcdef"sv));
    EXPECT(!SyncCrypto::is_valid_id("0123456789abcdef"sv));
}

TEST_CASE(server_urls_need_tls_unless_they_are_on_this_machine)
{
    auto valid = [](StringView url) { return SyncCrypto::is_valid_server_url(URL::Parser::basic_parse(url).release_value()); };
    EXPECT(valid("https://sync.example.com/"sv));
    EXPECT(valid("http://127.0.0.1:8787/"sv));
    EXPECT(valid("http://localhost:8787/"sv));
    EXPECT(!valid("http://sync.example.com/"sv));
    EXPECT(!valid("https://user:password@sync.example.com/"sv));
    EXPECT(!valid("file:///tmp/sync"sv));
}

TEST_CASE(pairing_strings_round_trip)
{
    auto original = credentials("https://sync.example.com/"sv);
    auto pairing_string = MUST(SyncCrypto::encode_pairing_string(original));
    EXPECT(pairing_string.bytes_as_string_view().starts_with("ladybird-sync:1:"sv));
    EXPECT(pairing_string.bytes_as_string_view().is_ascii());

    auto parsed = MUST(SyncCrypto::parse_pairing_string(pairing_string));
    EXPECT_EQ(parsed.server_url, original.server_url);
    EXPECT_EQ(parsed.group_id, original.group_id);
    EXPECT_EQ(parsed.group_key, original.group_key);
}

TEST_CASE(malformed_pairing_strings_are_refused)
{
    auto pairing_string = MUST(SyncCrypto::encode_pairing_string(credentials("https://sync.example.com/"sv)));
    auto view = pairing_string.bytes_as_string_view();

    EXPECT(SyncCrypto::parse_pairing_string("ladybird-sync:2:a:b:c"sv).is_error());
    EXPECT(SyncCrypto::parse_pairing_string(view.substring_view(0, view.length() - 4)).is_error());
    EXPECT(SyncCrypto::parse_pairing_string(MUST(String::formatted("{}:extra", view))).is_error());

    auto insecure = MUST(SyncCrypto::encode_pairing_string(credentials("http://sync.example.com/"sv)));
    EXPECT(SyncCrypto::parse_pairing_string(insecure).is_error());
}

TEST_CASE(records_open_only_with_the_right_key_and_address)
{
    auto group = credentials("https://sync.example.com/"sv);
    auto key = MUST(SyncCrypto::derive_encryption_key(group.group_key, group.group_id));
    auto envelope = MUST(SyncCrypto::seal_record(key, group.group_id, "windows"sv, "device"sv, "snapshot"sv.bytes()));

    auto opened = MUST(SyncCrypto::open_record(key, group.group_id, "windows"sv, "device"sv, envelope));
    EXPECT_EQ(StringView { opened }, "snapshot"sv);

    auto other_group_key = MUST(SyncCrypto::generate_group_key());
    auto other_key = MUST(SyncCrypto::derive_encryption_key(other_group_key, group.group_id));
    EXPECT(SyncCrypto::open_record(other_key, group.group_id, "windows"sv, "device"sv, envelope).is_error());
    EXPECT(SyncCrypto::open_record(key, group.group_id, "windows"sv, "other"sv, envelope).is_error());

    auto altered = MUST(ByteBuffer::copy(envelope));
    altered[altered.size() - 1] ^= 1;
    EXPECT(SyncCrypto::open_record(key, group.group_id, "windows"sv, "device"sv, altered).is_error());
}

TEST_CASE(the_token_differs_from_the_encryption_key)
{
    auto group = credentials("https://sync.example.com/"sv);
    auto token = MUST(SyncCrypto::derive_token(group.group_key, group.group_id));
    auto key = MUST(SyncCrypto::derive_encryption_key(group.group_key, group.group_id));
    EXPECT_EQ(token.bytes().size(), 43u);
    EXPECT_NE(MUST(decode_base64url(token)), key);
}
