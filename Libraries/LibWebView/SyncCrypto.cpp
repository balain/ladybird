/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Base64.h>
#include <AK/Memory.h>
#include <AK/ScopeGuard.h>
#include <AK/StringBuilder.h>
#include <LibCrypto/Hash/Hash.h>
#include <LibURL/Parser.h>
#include <LibWebView/SyncCrypto.h>
#include <RustFFI.h>

namespace WebView::SyncCrypto {

static constexpr auto pairing_string_prefix = "ladybird-sync:1:"sv;

static FFI::FfiBytes ffi_bytes(ReadonlyBytes bytes)
{
    return { bytes.data(), bytes.size() };
}

ErrorOr<String> generate_id()
{
    Array<u8, 16> bytes;
    if (!FFI::webview_sync_fill_with_random(bytes.data(), bytes.size()))
        return Error::from_string_literal("Unable to generate random bytes");
    StringBuilder builder;
    for (auto byte : bytes)
        builder.appendff("{:02x}", byte);
    return builder.to_string();
}

bool is_valid_id(StringView id)
{
    return id.length() == 32 && all_of(id, [](char c) { return is_ascii_digit(c) || (c >= 'a' && c <= 'f'); });
}

ErrorOr<ByteBuffer> generate_group_key()
{
    auto key = TRY(ByteBuffer::create_uninitialized(key_length));
    if (!FFI::webview_sync_fill_with_random(key.data(), key.size()))
        return Error::from_string_literal("Unable to generate random bytes");
    return key;
}

bool is_valid_server_url(URL::URL const& url)
{
    if (!url.host().has_value() || url.query().has_value() || url.fragment().has_value() || url.includes_credentials())
        return false;
    if (url.scheme() == "https"sv)
        return true;
    return url.scheme() == "http"sv && url.host()->is_loopback_or_localhost();
}

static ErrorOr<ByteBuffer> derive_key(ReadonlyBytes group_key, StringView group_id, FFI::SyncKeyPurpose purpose)
{
    auto key = TRY(ByteBuffer::create_uninitialized(key_length));
    if (!FFI::webview_sync_derive_key(ffi_bytes(group_key), ffi_bytes(group_id.bytes()), purpose, key.data()))
        return Error::from_string_literal("Unable to derive a sync key");
    return key;
}

ErrorOr<ByteBuffer> derive_encryption_key(ReadonlyBytes group_key, StringView group_id)
{
    return derive_key(group_key, group_id, FFI::SyncKeyPurpose::Encryption);
}

ErrorOr<String> derive_token(ReadonlyBytes group_key, StringView group_id)
{
    auto key = TRY(derive_key(group_key, group_id, FFI::SyncKeyPurpose::Authentication));
    ScopeGuard clear_key = [&] { secure_zero(key.data(), key.size()); };
    return encode_base64url(key, AK::OmitPadding::Yes);
}

static ErrorOr<ByteBuffer> transform_record(bool seal, ReadonlyBytes encryption_key, StringView group_id, StringView collection, StringView record_id, ReadonlyBytes input)
{
    FFI::SyncRecordAddress address {
        .group_id = ffi_bytes(group_id.bytes()),
        .collection = ffi_bytes(collection.bytes()),
        .record_id = ffi_bytes(record_id.bytes()),
    };

    struct Context {
        ErrorOr<ByteBuffer> output { ByteBuffer {} };
    } context;
    auto on_output = [](void* context, FFI::FfiBytes output) {
        static_cast<Context*>(context)->output = ByteBuffer::copy(output.data, output.length);
    };
    if (!FFI::webview_sync_transform_record(seal, ffi_bytes(encryption_key), &address, ffi_bytes(input), &context, on_output))
        return Error::from_string_literal("Unable to seal or open a sync record");
    return move(context.output);
}

ErrorOr<ByteBuffer> seal_record(ReadonlyBytes encryption_key, StringView group_id, StringView collection, StringView record_id, ReadonlyBytes plaintext)
{
    return transform_record(true, encryption_key, group_id, collection, record_id, plaintext);
}

ErrorOr<ByteBuffer> open_record(ReadonlyBytes encryption_key, StringView group_id, StringView collection, StringView record_id, ReadonlyBytes envelope)
{
    return transform_record(false, encryption_key, group_id, collection, record_id, envelope);
}

ErrorOr<String> encode_pairing_string(GroupCredentials const& credentials)
{
    auto server_url = TRY(encode_base64url(credentials.server_url.serialize().bytes(), AK::OmitPadding::Yes));
    auto group_key = TRY(encode_base64url(credentials.group_key, AK::OmitPadding::Yes));
    return String::formatted("{}{}:{}:{}", pairing_string_prefix, server_url, credentials.group_id, group_key);
}

ErrorOr<GroupCredentials> parse_pairing_string(StringView pairing_string)
{
    auto trimmed = pairing_string.trim_whitespace();
    if (!trimmed.starts_with(pairing_string_prefix))
        return Error::from_string_literal("This is not a Ladybird sync pairing string");

    auto parts = trimmed.substring_view(pairing_string_prefix.length()).split_view(':', SplitBehavior::KeepEmpty);
    if (parts.size() != 3)
        return Error::from_string_literal("The pairing string is incomplete");

    auto server_url_bytes = TRY(decode_base64url(parts[0]));
    auto server_url = URL::Parser::basic_parse(StringView { server_url_bytes });
    if (!server_url.has_value() || !is_valid_server_url(*server_url))
        return Error::from_string_literal("The pairing string has an invalid server URL");

    if (!is_valid_id(parts[1]))
        return Error::from_string_literal("The pairing string has an invalid group ID");

    auto group_key = TRY(decode_base64url(parts[2]));
    if (group_key.size() != key_length)
        return Error::from_string_literal("The pairing string has an invalid group key");

    return GroupCredentials {
        .server_url = server_url.release_value(),
        .group_id = TRY(String::from_utf8(parts[1])),
        .group_key = move(group_key),
    };
}

ByteBuffer sha256(ReadonlyBytes bytes)
{
    auto digest = Crypto::Hash::digest(Crypto::Hash::HashKind::SHA256, bytes);
    return MUST(ByteBuffer::copy(digest.bytes()));
}

}
