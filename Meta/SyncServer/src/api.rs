/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The HTTP protocol, apart from the transport.

use crate::store::{BookmarkRecord, Created, Precondition, Store, StoreError, is_valid_id};
use base64::Engine;
use base64::engine::general_purpose::URL_SAFE_NO_PAD;
use serde_json::{Value, json};

/// The largest request body the server reads. A window snapshot of the largest size grows by a third in base64, and
/// clients send bookmark records in batches that stay below this.
pub const MAXIMUM_REQUEST_SIZE: usize = 4 * 1024 * 1024;

pub struct Request<'a> {
    pub method: &'a str,
    pub path: &'a str,
    pub authorization: Option<&'a str>,
    pub group_generation: Option<&'a str>,
    pub if_match: Option<&'a str>,
    pub if_none_match: Option<&'a str>,
    pub body: &'a [u8],
}

#[derive(Debug)]
pub struct Response {
    pub status: u16,
    pub body: Value,
    pub etag: Option<String>,
}

impl Response {
    fn ok(status: u16, body: Value) -> Self {
        Self {
            status,
            body,
            etag: None,
        }
    }

    fn error(status: u16, code: &str) -> Self {
        Self::ok(status, json!({ "error": code }))
    }
}

impl From<StoreError> for Response {
    fn from(error: StoreError) -> Self {
        match error {
            StoreError::GroupNotFound => Self::error(404, "group_not_found"),
            StoreError::GroupExists => Self::error(409, "group_exists"),
            StoreError::GroupDeleted => Self::error(410, "group_deleted"),
            StoreError::Unauthorized => Self::error(401, "unauthorized"),
            StoreError::GenerationMismatch => Self::error(412, "generation_mismatch"),
            StoreError::VersionMismatch => Self::error(412, "version_mismatch"),
            StoreError::TooLarge => Self::error(413, "too_large"),
            StoreError::Invalid => Self::error(400, "bad_request"),
            StoreError::Internal(message) => {
                eprintln!("Internal error: {message}");
                Self::error(500, "internal")
            }
        }
    }
}

fn bearer_token<'a>(request: &Request<'a>) -> Option<&'a str> {
    let token = request.authorization?.strip_prefix("Bearer ")?;
    (!token.is_empty() && token.len() <= 128).then_some(token)
}

fn window_put(store: &mut Store, request: &Request, gid: &str, token: &str, device_id: &str) -> Response {
    let Some(generation) = request.group_generation.and_then(|value| value.parse::<i64>().ok()) else {
        return Response::error(400, "bad_request");
    };
    let precondition = match (request.if_match, request.if_none_match) {
        (Some(etag), None) => Precondition::Matches(etag.to_owned()),
        (None, Some("*")) => Precondition::Absent,
        _ => return Response::error(400, "bad_request"),
    };
    let Ok(body) = serde_json::from_slice::<Value>(request.body) else {
        return Response::error(400, "bad_request");
    };
    let Some(payload) = body
        .get("payload")
        .and_then(Value::as_str)
        .and_then(|payload| URL_SAFE_NO_PAD.decode(payload).ok())
    else {
        return Response::error(400, "bad_request");
    };
    match store.put_window(gid, token, device_id, generation, &precondition, &payload) {
        Ok(etag) => Response {
            status: 200,
            body: json!({ "etag": etag }),
            etag: Some(etag),
        },
        Err(error) => error.into(),
    }
}

/// Gives the records that changed after the version `since`, which is 0 for all of them. Clients send no query
/// strings, so the version is part of the path.
fn bookmarks_get(store: &mut Store, gid: &str, token: &str, since: i64) -> Response {
    match store.bookmarks(gid, token, since) {
        Ok(changes) => {
            let records: Vec<Value> = changes
                .records
                .into_iter()
                .map(|record| {
                    json!({
                        "record_id": record.record_id,
                        "payload": URL_SAFE_NO_PAD.encode(record.payload),
                    })
                })
                .collect();
            Response::ok(
                200,
                json!({ "generation": changes.generation, "version": changes.version, "records": records }),
            )
        }
        Err(error) => error.into(),
    }
}

fn bookmarks_post(store: &mut Store, request: &Request, gid: &str, token: &str) -> Response {
    let Some(generation) = request.group_generation.and_then(|value| value.parse::<i64>().ok()) else {
        return Response::error(400, "bad_request");
    };
    let Some(etag) = request.if_match else {
        return Response::error(400, "bad_request");
    };
    let Ok(body) = serde_json::from_slice::<Value>(request.body) else {
        return Response::error(400, "bad_request");
    };
    let Some(entries) = body.get("records").and_then(Value::as_array) else {
        return Response::error(400, "bad_request");
    };
    let mut records = Vec::with_capacity(entries.len());
    for entry in entries {
        let record_id = entry.get("record_id").and_then(Value::as_str);
        let payload = entry
            .get("payload")
            .and_then(Value::as_str)
            .and_then(|payload| URL_SAFE_NO_PAD.decode(payload).ok());
        let (Some(record_id), Some(payload)) = (record_id, payload) else {
            return Response::error(400, "bad_request");
        };
        records.push(BookmarkRecord {
            record_id: record_id.to_owned(),
            payload,
        });
    }
    match store.put_bookmarks(gid, token, generation, etag, &records) {
        Ok(version) => Response {
            status: 200,
            body: json!({ "version": version }),
            etag: Some(format!("\"{version}\"")),
        },
        Err(error) => error.into(),
    }
}

pub fn handle(store: &mut Store, request: &Request) -> Response {
    if request.body.len() > MAXIMUM_REQUEST_SIZE {
        return Response::error(413, "too_large");
    }
    let Some(token) = bearer_token(request) else {
        return Response::error(401, "unauthorized");
    };

    let segments: Vec<&str> = request.path.split('/').collect();
    let (gid, rest) = match segments.as_slice() {
        ["", "v1", "groups", gid, rest @ ..] if is_valid_id(gid) => (*gid, rest),
        _ => return Response::error(404, "not_found"),
    };

    match (request.method, rest) {
        ("PUT", []) => match store.create_group(gid, token) {
            Ok(Created::New) => Response::ok(201, json!({})),
            Ok(Created::AlreadyExisted) => Response::ok(200, json!({})),
            Err(error) => error.into(),
        },
        ("DELETE", []) => match store.delete_group(gid, token) {
            Ok(()) => Response::ok(200, json!({})),
            Err(error) => error.into(),
        },
        ("GET", ["windows"]) => match store.windows(gid, token) {
            Ok((generation, records)) => {
                let records: Vec<Value> = records
                    .into_iter()
                    .map(|record| {
                        json!({
                            "device_id": record.device_id,
                            "etag": record.etag,
                            "payload": URL_SAFE_NO_PAD.encode(record.payload),
                        })
                    })
                    .collect();
                Response::ok(200, json!({ "generation": generation, "records": records }))
            }
            Err(error) => error.into(),
        },
        ("PUT", ["windows", device_id]) if is_valid_id(device_id) => window_put(store, request, gid, token, device_id),
        ("GET", ["bookmarks"]) => bookmarks_get(store, gid, token, 0),
        ("GET", ["bookmarks", "after", since]) => match since.parse::<i64>() {
            Ok(since) if since >= 0 => bookmarks_get(store, gid, token, since),
            _ => Response::error(400, "bad_request"),
        },
        ("POST", ["bookmarks"]) => bookmarks_post(store, request, gid, token),
        _ => Response::error(404, "not_found"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use sha2::{Digest, Sha256};

    const GID: &str = "0123456789abcdef0123456789abcdef";
    const DEVICE: &str = "fedcba9876543210fedcba9876543210";

    struct Fixture {
        directory: std::path::PathBuf,
        store: Store,
    }

    impl Fixture {
        fn new(name: &str) -> Self {
            let directory =
                std::env::temp_dir().join(format!("ladybird-sync-server-test-{name}-{}", std::process::id()));
            let _ = std::fs::remove_dir_all(&directory);
            let store = Store::open(&directory).unwrap();
            Self { directory, store }
        }

        fn reopen(&mut self) {
            self.store = Store::open(&self.directory).unwrap();
        }

        fn send(&mut self, method: &str, path: &str, token: &str, headers: &[(&str, &str)], body: &[u8]) -> Response {
            let header = |name: &str| headers.iter().find(|(key, _)| *key == name).map(|(_, value)| *value);
            let authorization = format!("Bearer {token}");
            handle(
                &mut self.store,
                &Request {
                    method,
                    path,
                    authorization: Some(&authorization),
                    group_generation: header("X-Group-Generation"),
                    if_match: header("If-Match"),
                    if_none_match: header("If-None-Match"),
                    body,
                },
            )
        }

        fn publish(&mut self, token: &str, headers: &[(&str, &str)], payload: &[u8]) -> Response {
            let body = json!({ "payload": URL_SAFE_NO_PAD.encode(payload) }).to_string();
            self.send(
                "PUT",
                &format!("/v1/groups/{GID}/windows/{DEVICE}"),
                token,
                headers,
                body.as_bytes(),
            )
        }
    }

    impl Fixture {
        fn post_bookmarks(&mut self, headers: &[(&str, &str)], records: &[(&str, &[u8])]) -> Response {
            let records: Vec<Value> = records
                .iter()
                .map(|(id, payload)| json!({ "record_id": id, "payload": URL_SAFE_NO_PAD.encode(payload) }))
                .collect();
            let body = json!({ "records": records }).to_string();
            self.send(
                "POST",
                &format!("/v1/groups/{GID}/bookmarks"),
                "token",
                headers,
                body.as_bytes(),
            )
        }

        fn pull_bookmarks(&mut self, since: Option<i64>) -> Response {
            let suffix = since.map(|since| format!("/after/{since}")).unwrap_or_default();
            self.send("GET", &format!("/v1/groups/{GID}/bookmarks{suffix}"), "token", &[], b"")
        }
    }

    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.directory);
        }
    }

    fn error_code(response: &Response) -> &str {
        response.body["error"].as_str().unwrap_or("")
    }

    #[test]
    fn create_is_idempotent_for_the_same_token() {
        let mut fixture = Fixture::new("create");
        let path = format!("/v1/groups/{GID}");
        assert_eq!(fixture.send("PUT", &path, "token", &[], b"").status, 201);
        assert_eq!(fixture.send("PUT", &path, "token", &[], b"").status, 200);
        let other = fixture.send("PUT", &path, "other", &[], b"");
        assert_eq!((other.status, error_code(&other)), (409, "group_exists"));
    }

    #[test]
    fn a_wrong_token_is_unauthorized() {
        let mut fixture = Fixture::new("auth");
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");
        let response = fixture.send("GET", &format!("/v1/groups/{GID}/windows"), "wrong", &[], b"");
        assert_eq!((response.status, error_code(&response)), (401, "unauthorized"));
    }

    #[test]
    fn window_writes_check_their_preconditions() {
        let mut fixture = Fixture::new("windows");
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");

        let created = fixture.publish("token", &[("X-Group-Generation", "1"), ("If-None-Match", "*")], b"one");
        assert_eq!(created.status, 200);
        let etag = created.etag.unwrap();

        let again = fixture.publish("token", &[("X-Group-Generation", "1"), ("If-None-Match", "*")], b"two");
        assert_eq!((again.status, error_code(&again)), (412, "version_mismatch"));
        let stale_generation = fixture.publish("token", &[("X-Group-Generation", "2"), ("If-Match", &etag)], b"two");
        assert_eq!(
            (stale_generation.status, error_code(&stale_generation)),
            (412, "generation_mismatch")
        );

        let replaced = fixture.publish("token", &[("X-Group-Generation", "1"), ("If-Match", &etag)], b"two");
        assert_eq!(replaced.status, 200);
        let stale_etag = fixture.publish("token", &[("X-Group-Generation", "1"), ("If-Match", &etag)], b"three");
        assert_eq!((stale_etag.status, error_code(&stale_etag)), (412, "version_mismatch"));

        let pulled = fixture.send("GET", &format!("/v1/groups/{GID}/windows"), "token", &[], b"");
        assert_eq!(pulled.body["generation"], 1);
        assert_eq!(pulled.body["records"][0]["device_id"], DEVICE);
        assert_eq!(pulled.body["records"][0]["etag"], replaced.etag.unwrap());
        assert_eq!(pulled.body["records"][0]["payload"], URL_SAFE_NO_PAD.encode(b"two"));
    }

    #[test]
    fn oversized_snapshots_are_refused() {
        let mut fixture = Fixture::new("too-large");
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");
        let payload = vec![0; crate::store::MAXIMUM_WINDOW_SNAPSHOT_SIZE + 1];
        let response = fixture.publish(
            "token",
            &[("X-Group-Generation", "1"), ("If-None-Match", "*")],
            &payload,
        );
        assert_eq!((response.status, error_code(&response)), (413, "too_large"));
    }

    #[test]
    fn a_deleted_group_stays_deleted() {
        let mut fixture = Fixture::new("delete");
        let path = format!("/v1/groups/{GID}");
        fixture.send("PUT", &path, "token", &[], b"");
        assert_eq!(fixture.send("DELETE", &path, "token", &[], b"").status, 200);

        let recreated = fixture.send("PUT", &path, "token", &[], b"");
        assert_eq!((recreated.status, error_code(&recreated)), (410, "group_deleted"));

        fixture.reopen();
        let pulled = fixture.send("GET", &format!("{path}/windows"), "token", &[], b"");
        assert_eq!((pulled.status, error_code(&pulled)), (410, "group_deleted"));
    }

    #[test]
    fn a_new_generation_clears_window_records() {
        let mut fixture = Fixture::new("generation");
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");
        fixture.publish("token", &[("X-Group-Generation", "1"), ("If-None-Match", "*")], b"one");
        fixture.store.start_new_generation().unwrap();

        let pulled = fixture.send("GET", &format!("/v1/groups/{GID}/windows"), "token", &[], b"");
        let generation = pulled.body["generation"].as_i64().unwrap();
        assert!(generation > 1);
        assert_eq!(pulled.body["records"].as_array().unwrap().len(), 0);

        // Another new generation, as when the same backup is restored again, is newer still.
        fixture.store.start_new_generation().unwrap();
        let pulled = fixture.send("GET", &format!("/v1/groups/{GID}/windows"), "token", &[], b"");
        assert!(pulled.body["generation"].as_i64().unwrap() > generation);
    }

    #[test]
    fn malformed_requests_are_refused() {
        let mut fixture = Fixture::new("malformed");
        assert_eq!(
            fixture.send("PUT", "/v1/groups/not-an-id", "token", &[], b"").status,
            404
        );
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");
        let without_precondition = fixture.publish("token", &[("X-Group-Generation", "1")], b"one");
        assert_eq!(without_precondition.status, 400);
        let without_generation = fixture.publish("token", &[("If-None-Match", "*")], b"one");
        assert_eq!(without_generation.status, 400);
    }

    fn record_ids(response: &Response) -> Vec<String> {
        response.body["records"]
            .as_array()
            .unwrap()
            .iter()
            .map(|record| record["record_id"].as_str().unwrap().to_owned())
            .collect()
    }

    #[test]
    fn bookmark_writes_advance_the_collection() {
        let mut fixture = Fixture::new("bookmarks");
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");

        let empty = fixture.pull_bookmarks(None);
        assert_eq!(
            (empty.body["generation"].as_i64(), empty.body["version"].as_i64()),
            (Some(1), Some(0))
        );
        assert!(record_ids(&empty).is_empty());

        let first = fixture.post_bookmarks(
            &[("X-Group-Generation", "1"), ("If-Match", "\"0\"")],
            &[("aaaa", b"one"), ("bbbb", b"two")],
        );
        assert_eq!((first.status, first.body["version"].as_i64()), (200, Some(1)));
        let second = fixture.post_bookmarks(
            &[("X-Group-Generation", "1"), ("If-Match", "\"1\"")],
            &[("aaaa", b"three")],
        );
        assert_eq!((second.status, second.body["version"].as_i64()), (200, Some(2)));

        let stale = fixture.post_bookmarks(
            &[("X-Group-Generation", "1"), ("If-Match", "\"1\"")],
            &[("cccc", b"four")],
        );
        assert_eq!((stale.status, error_code(&stale)), (412, "version_mismatch"));
        let old_generation = fixture.post_bookmarks(
            &[("X-Group-Generation", "2"), ("If-Match", "\"2\"")],
            &[("cccc", b"four")],
        );
        assert_eq!(
            (old_generation.status, error_code(&old_generation)),
            (412, "generation_mismatch")
        );

        let all = fixture.pull_bookmarks(None);
        assert_eq!(all.body["version"], 2);
        assert_eq!(record_ids(&all), ["bbbb", "aaaa"]);
        assert_eq!(all.body["records"][1]["payload"], URL_SAFE_NO_PAD.encode(b"three"));

        let since_first = fixture.pull_bookmarks(Some(1));
        assert_eq!(record_ids(&since_first), ["aaaa"]);
        let since_last = fixture.pull_bookmarks(Some(2));
        assert!(record_ids(&since_last).is_empty());
    }

    #[test]
    fn bookmark_writes_are_checked() {
        let mut fixture = Fixture::new("bookmark-checks");
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");
        let headers = [("X-Group-Generation", "1"), ("If-Match", "\"0\"")];

        assert_eq!(fixture.post_bookmarks(&headers, &[]).status, 400);
        assert_eq!(fixture.post_bookmarks(&headers, &[("NOT-HEX", b"one")]).status, 400);
        assert_eq!(
            fixture
                .post_bookmarks(&headers, &[("aaaa", b"one"), ("aaaa", b"two")])
                .status,
            400
        );
        assert_eq!(
            fixture
                .post_bookmarks(&[("X-Group-Generation", "1")], &[("aaaa", b"one")])
                .status,
            400
        );
        assert_eq!(fixture.pull_bookmarks(Some(-1)).status, 400);
        assert_eq!(
            fixture
                .send("GET", &format!("/v1/groups/{GID}/bookmarks/after/x"), "token", &[], b"")
                .status,
            400
        );

        let oversized = vec![0; crate::store::MAXIMUM_BOOKMARK_RECORD_SIZE + 1];
        let response = fixture.post_bookmarks(&headers, &[("aaaa", &oversized)]);
        assert_eq!((response.status, error_code(&response)), (413, "too_large"));
    }

    #[test]
    fn the_bookmark_collection_has_a_limit() {
        let mut fixture = Fixture::new("bookmark-limit");
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");

        let record = vec![0; crate::store::MAXIMUM_BOOKMARK_RECORD_SIZE];
        let cost = crate::store::bookmark_record_cost("00000000", record.len());
        let count = crate::store::MAXIMUM_BOOKMARK_COLLECTION_SIZE / cost;
        let ids: Vec<String> = (0..count).map(|index| format!("{index:08x}")).collect();
        for (batch, chunk) in ids.chunks(32).enumerate() {
            let records: Vec<(&str, &[u8])> = chunk.iter().map(|id| (id.as_str(), record.as_slice())).collect();
            let etag = format!("\"{batch}\"");
            let response = fixture.post_bookmarks(&[("X-Group-Generation", "1"), ("If-Match", &etag)], &records);
            assert_eq!(response.status, 200);
        }
        let version = count.div_ceil(32);
        let etag = format!("\"{version}\"");
        let full = fixture.post_bookmarks(
            &[("X-Group-Generation", "1"), ("If-Match", &etag)],
            &[("ffffffff", &record)],
        );
        assert_eq!((full.status, error_code(&full)), (413, "too_large"));

        // Replacing a record with a smaller one still fits.
        let replaced = fixture.post_bookmarks(
            &[("X-Group-Generation", "1"), ("If-Match", &etag)],
            &[("00000000", b"x")],
        );
        assert_eq!(replaced.status, 200);
    }

    #[test]
    fn a_new_generation_keeps_bookmarks() {
        let mut fixture = Fixture::new("bookmark-generation");
        fixture.send("PUT", &format!("/v1/groups/{GID}"), "token", &[], b"");
        fixture.post_bookmarks(
            &[("X-Group-Generation", "1"), ("If-Match", "\"0\"")],
            &[("aaaa", b"one")],
        );
        fixture.store.start_new_generation().unwrap();
        fixture.reopen();

        let pulled = fixture.pull_bookmarks(None);
        assert!(pulled.body["generation"].as_i64().unwrap() > 1);
        assert_eq!(record_ids(&pulled), ["aaaa"]);
    }

    #[test]
    fn a_data_directory_from_before_bookmarks_still_opens() {
        let directory = std::env::temp_dir().join(format!("ladybird-sync-server-test-upgrade-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&directory);
        std::fs::create_dir_all(&directory).unwrap();
        let connection = rusqlite::Connection::open(directory.join("sync.db")).unwrap();
        connection
            .execute_batch(&format!(
                "CREATE TABLE groups (gid TEXT PRIMARY KEY, auth_hash BLOB NOT NULL, generation INTEGER NOT NULL,
                    windows_version INTEGER NOT NULL);
                 INSERT INTO groups VALUES ('{GID}', X'{}', 3, 7);",
                Sha256::digest(b"token")
                    .iter()
                    .map(|byte| format!("{byte:02x}"))
                    .collect::<String>()
            ))
            .unwrap();
        drop(connection);

        let mut fixture = Fixture {
            store: Store::open(&directory).unwrap(),
            directory,
        };
        let pulled = fixture.pull_bookmarks(None);
        assert_eq!(
            (pulled.body["generation"].as_i64(), pulled.body["version"].as_i64()),
            (Some(3), Some(0))
        );
    }
}
