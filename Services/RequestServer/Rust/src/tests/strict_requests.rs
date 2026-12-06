/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

use std::sync::{Arc, Mutex};

use libipc_rust::wire::ByteString;

use super::certificate_exceptions::{CA_CERTIFICATE, DEVICE_NAME_CERTIFICATE, DEVICE_NAME_KEY, run_test_trusting};
use super::harness::{TestClient, TestHttpServer, default_options, run_test, wire_url};
use super::tls_server::{ApplicationProtocol, TlsServer};
use crate::ipc_types::{HTTP_Header, RequestServer_SiteBinding, Requests_NetworkError, request_server};

const RESPONSE: &str =
    "HTTP/1.1 200 OK\r\nSet-Cookie: session=fresh\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";

fn start_strict_request(client: &TestClient, request_id: u64, url: &str) {
    client.post(request_server::messages::StartStrictRequest {
        request_id,
        method: ByteString(b"POST".to_vec()),
        url: wire_url(url),
        request_headers: vec![HTTP_Header {
            name: ByteString(b"Authorization".to_vec()),
            value: ByteString(b"Bearer secret".to_vec()),
        }],
        request_body: b"body".to_vec(),
    });
}

#[test]
fn strict_requests_go_over_tls_or_to_this_machine() {
    run_test(default_options(), async |mut service| {
        let mut client = service.connect_client(RequestServer_SiteBinding::Unrestricted).await;
        let http_server = TestHttpServer::start(RESPONSE).await;

        // Plain HTTP to this machine goes through, with neither cookies to ask the UI process for nor any to store.
        start_strict_request(&client, 1, &http_server.url("/sync"));
        assert_eq!(client.wait_for_request_finished(1).await.network_error, None);
        let request_heads = http_server.request_heads();
        assert!(
            request_heads[0].starts_with("POST /sync HTTP/1.1\r\n"),
            "{}",
            request_heads[0]
        );
        assert!(
            request_heads[0].contains("Authorization: Bearer secret"),
            "{}",
            request_heads[0]
        );
        assert!(
            !request_heads[0].to_ascii_lowercase().contains("cookie"),
            "{}",
            request_heads[0]
        );

        // Plain HTTP anywhere else could be read on the way, and isn't sent.
        for (request_id, url) in [
            (2, "http://sync.example/"),
            (3, "http://192.0.2.1/"),
            (4, "ftp://127.0.0.1/"),
        ] {
            start_strict_request(&client, request_id, url);
            assert_eq!(
                client.wait_for_request_finished(request_id).await.network_error,
                Some(Requests_NetworkError::MalformedUrl),
                "{url}"
            );
        }
        assert_eq!(http_server.request_heads().len(), 1);
    });
}

#[test]
fn a_client_bound_to_a_site_cannot_make_strict_requests() {
    run_test(default_options(), async |mut service| {
        let mut client = service.connect_client(RequestServer_SiteBinding::Bound).await;
        let http_server = TestHttpServer::start(RESPONSE).await;

        start_strict_request(&client, 1, &http_server.url("/"));
        client.wait_until_closed().await;
        assert!(http_server.request_heads().is_empty());
    });
}

#[test]
fn strict_requests_never_share_a_multiplexed_connection() {
    run_test_trusting(CA_CERTIFICATE, async |mut service| {
        // The server speaks HTTP/2 to a client that offers it, which would let other requests join the connection.
        let first_lines = Arc::new(Mutex::new(Vec::new()));
        let lines = first_lines.clone();
        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            move |stream| {
                let head = stream.read_request_head().unwrap_or_default();
                lines
                    .lock()
                    .expect("the lines are not poisoned")
                    .push(head.lines().next().unwrap_or_default().to_owned());
                stream.write_all(RESPONSE.as_bytes());
            },
        );

        let mut client = service.connect_client(RequestServer_SiteBinding::Unrestricted).await;
        start_strict_request(&client, 1, &format!("https://device.test:{}/sync", server.port()));
        assert_eq!(client.wait_for_request_finished(1).await.network_error, None);
        assert_eq!(
            *first_lines.lock().expect("the lines are not poisoned"),
            ["POST /sync HTTP/1.1"]
        );
    });
}
