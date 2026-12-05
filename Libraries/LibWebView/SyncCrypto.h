/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/Error.h>
#include <AK/String.h>
#include <LibURL/URL.h>
#include <LibWebView/Forward.h>

// The keys, envelopes and pairing strings of sync. A group shares one random key. From it, each device derives the
// key that encrypts records and the token that the server checks, so the server only ever sees ciphertext.
namespace WebView::SyncCrypto {

static constexpr size_t key_length = 32;
// What sealing adds to a record: a version byte, a 12-byte nonce, and a 16-byte tag.
static constexpr size_t envelope_overhead = 1 + 12 + 16;

// What a device needs to join a group. It is a secret: whoever has it can read and change the group's data.
struct GroupCredentials {
    URL::URL server_url;
    String group_id;
    ByteBuffer group_key;
};

// Group and device IDs are 32 random lowercase hexadecimal digits.
WEBVIEW_API ErrorOr<String> generate_id();
WEBVIEW_API bool is_valid_id(StringView);
WEBVIEW_API ErrorOr<ByteBuffer> generate_group_key();

// A sync server is reached over HTTPS, or over HTTP on this machine, which is for testing.
WEBVIEW_API bool is_valid_server_url(URL::URL const&);

WEBVIEW_API ErrorOr<ByteBuffer> derive_encryption_key(ReadonlyBytes group_key, StringView group_id);
WEBVIEW_API ErrorOr<String> derive_token(ReadonlyBytes group_key, StringView group_id);

// An envelope only opens with the key that sealed it, and for the same group, collection and record.
WEBVIEW_API ErrorOr<ByteBuffer> seal_record(ReadonlyBytes encryption_key, StringView group_id, StringView collection, StringView record_id, ReadonlyBytes plaintext);
WEBVIEW_API ErrorOr<ByteBuffer> open_record(ReadonlyBytes encryption_key, StringView group_id, StringView collection, StringView record_id, ReadonlyBytes envelope);

// The SHA-256 digest of some bytes, as sync breaks ties between records with it.
WEBVIEW_API ByteBuffer sha256(ReadonlyBytes);

// ladybird-sync:1:<base64url of the server URL>:<group ID>:<base64url of the group key>
WEBVIEW_API ErrorOr<String> encode_pairing_string(GroupCredentials const&);
WEBVIEW_API ErrorOr<GroupCredentials> parse_pairing_string(StringView);

}
