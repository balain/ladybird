/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The keys and the envelopes of sync records. A group shares one random key, from which each device derives the key
//! that encrypts records and the token that the server checks. The server only ever sees ciphertext.

use crate::ffi_bytes::FfiBytes;
use crate::rust_panic::abort_on_panic;
use libcrypto_rust::{CryptoError, SecretBytes, ShaHashKind, aes_gcm_cipher, fill_with_random, hkdf_derive_key};
use std::ffi::c_void;

/// The version of the envelope, which the associated data covers as well.
pub const FORMAT_VERSION: u8 = 1;

pub const KEY_LENGTH: usize = 32;
const NONCE_LENGTH: usize = 12;
const TAG_LENGTH: usize = 16;

const ENCRYPTION_PURPOSE: &[u8] = b"encryption";
const AUTHENTICATION_PURPOSE: &[u8] = b"authentication";

/// What a key is derived for. Each purpose gets a key of its own from the group key.
#[repr(C)]
#[derive(Clone, Copy)]
pub enum SyncKeyPurpose {
    Encryption,
    Authentication,
}

fn salt(group_id: &[u8]) -> Vec<u8> {
    let mut salt = b"ladybird-sync-v1:".to_vec();
    salt.extend_from_slice(group_id);
    salt
}

pub fn derive_key(group_key: &[u8], group_id: &[u8], purpose: SyncKeyPurpose) -> Result<SecretBytes, CryptoError> {
    if group_key.len() != KEY_LENGTH {
        return Err(CryptoError::Invalid("A group key has 32 bytes"));
    }
    let info = match purpose {
        SyncKeyPurpose::Encryption => ENCRYPTION_PURPOSE,
        SyncKeyPurpose::Authentication => AUTHENTICATION_PURPOSE,
    };
    hkdf_derive_key(ShaHashKind::Sha256, &salt(group_id), group_key, info, KEY_LENGTH as u32)
}

/// Each field has its length in front of it, so that no two different sets of fields encode the same.
fn associated_data(group_id: &[u8], collection: &[u8], record_id: &[u8]) -> Result<Vec<u8>, CryptoError> {
    let mut data = vec![FORMAT_VERSION];
    for field in [group_id, collection, record_id] {
        let length = u32::try_from(field.len()).map_err(|_| CryptoError::Invalid("Field too long"))?;
        data.extend_from_slice(&length.to_be_bytes());
        data.extend_from_slice(field);
    }
    Ok(data)
}

/// Encrypts a record, giving the version, a fresh nonce, and the ciphertext with its tag.
pub fn seal(
    encryption_key: &[u8],
    group_id: &[u8],
    collection: &[u8],
    record_id: &[u8],
    plaintext: &[u8],
) -> Result<Vec<u8>, CryptoError> {
    let mut nonce = [0; NONCE_LENGTH];
    fill_with_random(&mut nonce)?;
    let additional_data = associated_data(group_id, collection, record_id)?;
    let ciphertext = aes_gcm_cipher(true, encryption_key, plaintext, &nonce, &additional_data, TAG_LENGTH)?;

    let mut envelope = Vec::with_capacity(1 + NONCE_LENGTH + ciphertext.len());
    envelope.push(FORMAT_VERSION);
    envelope.extend_from_slice(&nonce);
    envelope.extend_from_slice(&ciphertext);
    Ok(envelope)
}

/// Decrypts a record that `seal()` made with the same key and routing fields.
pub fn open(
    encryption_key: &[u8],
    group_id: &[u8],
    collection: &[u8],
    record_id: &[u8],
    envelope: &[u8],
) -> Result<Vec<u8>, CryptoError> {
    let Some((&version, rest)) = envelope.split_first() else {
        return Err(CryptoError::Invalid("Empty envelope"));
    };
    if version != FORMAT_VERSION {
        return Err(CryptoError::Invalid("Unknown envelope version"));
    }
    if rest.len() < NONCE_LENGTH + TAG_LENGTH {
        return Err(CryptoError::Invalid("Envelope too short"));
    }
    let (nonce, ciphertext) = rest.split_at(NONCE_LENGTH);
    let additional_data = associated_data(group_id, collection, record_id)?;
    aes_gcm_cipher(false, encryption_key, ciphertext, nonce, &additional_data, TAG_LENGTH)
}

/// Fills `output` with random bytes, and says whether that worked.
///
/// # Safety
/// `output` points to `length` writable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn webview_sync_fill_with_random(output: *mut u8, length: usize) -> bool {
    abort_on_panic(|| {
        // SAFETY: The caller says so.
        let output = unsafe { ak::slice_from_raw_parts_mut(output, length) };
        fill_with_random(output).is_ok()
    })
}

/// Derives the key for `purpose` from a group key into `output`, which has room for `KEY_LENGTH` bytes. This says
/// whether that worked.
///
/// # Safety
/// The bytes live for the call, and `output` points to `KEY_LENGTH` writable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn webview_sync_derive_key(
    group_key: FfiBytes,
    group_id: FfiBytes,
    purpose: SyncKeyPurpose,
    output: *mut u8,
) -> bool {
    abort_on_panic(|| {
        // SAFETY: The caller says so.
        let (group_key, group_id) = unsafe { (group_key.as_slice(), group_id.as_slice()) };
        let Ok(key) = derive_key(group_key, group_id, purpose) else {
            return false;
        };
        // SAFETY: The caller says so.
        let output = unsafe { ak::slice_from_raw_parts_mut(output, KEY_LENGTH) };
        output.copy_from_slice(&key);
        true
    })
}

/// The fields of a record that the envelope binds it to.
#[repr(C)]
pub struct SyncRecordAddress {
    pub group_id: FfiBytes,
    pub collection: FfiBytes,
    pub record_id: FfiBytes,
}

/// Seals or opens a record, and gives the result to `on_output`. This says whether that worked; opening fails for a
/// wrong key, for an envelope that someone changed, and for one that belongs to another record.
///
/// # Safety
/// The bytes live for the call. `on_output` takes `context`, and the output lives for that call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn webview_sync_transform_record(
    seal_record: bool,
    encryption_key: FfiBytes,
    address: &SyncRecordAddress,
    input: FfiBytes,
    context: *mut c_void,
    on_output: unsafe extern "C" fn(context: *mut c_void, output: FfiBytes),
) -> bool {
    abort_on_panic(|| {
        // SAFETY: The caller says so.
        let (key, group_id, collection, record_id, input) = unsafe {
            (
                encryption_key.as_slice(),
                address.group_id.as_slice(),
                address.collection.as_slice(),
                address.record_id.as_slice(),
                input.as_slice(),
            )
        };
        let output = if seal_record {
            seal(key, group_id, collection, record_id, input)
        } else {
            open(key, group_id, collection, record_id, input)
        };
        let Ok(mut output) = output else {
            return false;
        };
        // SAFETY: The callback takes the context, and the output lives for the call.
        unsafe { on_output(context, FfiBytes::from_slice(&output)) };
        libcrypto_rust::clear_secret(&mut output);
        true
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    const GROUP_ID: &[u8] = b"0123456789abcdef0123456789abcdef";

    fn keys() -> (SecretBytes, SecretBytes) {
        let group_key = [7u8; KEY_LENGTH];
        (
            derive_key(&group_key, GROUP_ID, SyncKeyPurpose::Encryption).unwrap(),
            derive_key(&group_key, GROUP_ID, SyncKeyPurpose::Authentication).unwrap(),
        )
    }

    #[test]
    fn purposes_and_groups_derive_different_keys() {
        let (encryption, authentication) = keys();
        assert_ne!(&*encryption, &*authentication);
        let other_group = derive_key(
            &[7u8; KEY_LENGTH],
            b"fedcba9876543210fedcba9876543210",
            SyncKeyPurpose::Encryption,
        )
        .unwrap();
        assert_ne!(&*encryption, &*other_group);
    }

    #[test]
    fn a_sealed_record_opens_with_the_same_key_and_address() {
        let (key, _) = keys();
        let envelope = seal(&key, GROUP_ID, b"windows", b"device", b"snapshot").unwrap();
        assert_eq!(
            open(&key, GROUP_ID, b"windows", b"device", &envelope).unwrap(),
            b"snapshot"
        );
        assert_ne!(
            envelope,
            seal(&key, GROUP_ID, b"windows", b"device", b"snapshot").unwrap(),
            "each envelope has a fresh nonce"
        );
    }

    #[test]
    fn a_wrong_key_does_not_open_a_record() {
        let (key, _) = keys();
        let envelope = seal(&key, GROUP_ID, b"windows", b"device", b"snapshot").unwrap();
        let wrong_key = derive_key(&[8u8; KEY_LENGTH], GROUP_ID, SyncKeyPurpose::Encryption).unwrap();
        assert!(open(&wrong_key, GROUP_ID, b"windows", b"device", &envelope).is_err());
    }

    #[test]
    fn an_altered_record_does_not_open() {
        let (key, _) = keys();
        let envelope = seal(&key, GROUP_ID, b"windows", b"device", b"snapshot").unwrap();
        for index in 0..envelope.len() {
            let mut altered = envelope.clone();
            altered[index] ^= 1;
            assert!(open(&key, GROUP_ID, b"windows", b"device", &altered).is_err());
        }
        assert!(open(&key, GROUP_ID, b"windows", b"device", &envelope[..envelope.len() - 1]).is_err());
    }

    #[test]
    fn a_record_does_not_open_at_another_address() {
        let (key, _) = keys();
        let envelope = seal(&key, GROUP_ID, b"windows", b"device", b"snapshot").unwrap();
        assert!(
            open(
                &key,
                b"fedcba9876543210fedcba9876543210",
                b"windows",
                b"device",
                &envelope
            )
            .is_err()
        );
        assert!(open(&key, GROUP_ID, b"bookmarks", b"device", &envelope).is_err());
        assert!(open(&key, GROUP_ID, b"windows", b"other-device", &envelope).is_err());
        // Shifting bytes between fields must not keep the associated data the same.
        assert!(open(&key, GROUP_ID, b"windowsd", b"evice", &envelope).is_err());
    }
}
