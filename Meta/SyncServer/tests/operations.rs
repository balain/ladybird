/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! Runs the server as a process, speaks HTTP to it, and takes it through a backup and a restore.

use std::io::{BufRead, BufReader, Read, Write};
use std::net::TcpStream;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};

const BINARY: &str = env!("CARGO_BIN_EXE_ladybird-sync-server");
const KEPT: &str = "0123456789abcdef0123456789abcdef";
const DELETED: &str = "fedcba9876543210fedcba9876543210";
const DEVICE: &str = "00112233445566778899aabbccddeeff";

struct Server {
    child: Child,
    address: String,
}

impl Server {
    fn start(directory: &Path) -> Self {
        // The server takes a port that the system chooses, and says which.
        let mut child = Command::new(BINARY)
            .args(["--listen", "127.0.0.1:0", "--data-directory"])
            .arg(directory)
            .stdout(Stdio::piped())
            .spawn()
            .unwrap();
        let mut line = String::new();
        BufReader::new(child.stdout.as_mut().unwrap())
            .read_line(&mut line)
            .unwrap();
        let Some(address) = line.trim().strip_prefix("Listening on ") else {
            let _ = child.kill();
            let _ = child.wait();
            panic!("The server didn't start: {line}");
        };
        let address = address.to_owned();
        Self { child, address }
    }

    fn request(&self, method: &str, path: &str, headers: &[(&str, &str)], body: &str) -> (u16, String) {
        let mut stream = TcpStream::connect(&self.address).unwrap();
        let mut request = format!(
            "{method} {path} HTTP/1.1\r\nHost: {}\r\nAuthorization: Bearer token\r\nConnection: close\r\nContent-Length: {}\r\n",
            self.address,
            body.len()
        );
        for (name, value) in headers {
            request.push_str(&format!("{name}: {value}\r\n"));
        }
        request.push_str("\r\n");
        request.push_str(body);
        stream.write_all(request.as_bytes()).unwrap();

        let mut response = String::new();
        stream.read_to_string(&mut response).unwrap();
        let status = response[9..12].parse().unwrap();
        let body = response
            .split_once("\r\n\r\n")
            .map(|(_, body)| body.to_owned())
            .unwrap_or_default();
        (status, body)
    }

    fn stop(mut self) {
        self.child.kill().unwrap();
        self.child.wait().unwrap();
    }
}

fn temporary_directory(name: &str) -> PathBuf {
    let directory = std::env::temp_dir().join(format!("ladybird-sync-operations-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&directory);
    directory
}

fn run(arguments: &[&str], directory: &Path, other: &Path) -> std::process::Output {
    Command::new(BINARY)
        .args(&arguments[..1])
        .arg("--data-directory")
        .arg(directory)
        .arg(arguments[1])
        .arg(other)
        .output()
        .unwrap()
}

fn write_bookmark(server: &Server, gid: &str, version: u32, record: &str) -> u16 {
    let body = format!(r#"{{"records":[{{"record_id":"{record}","payload":"AAAA"}}]}}"#);
    let etag = format!("\"{version}\"");
    server
        .request(
            "POST",
            &format!("/v1/groups/{gid}/bookmarks"),
            &[("X-Group-Generation", "1"), ("If-Match", &etag)],
            &body,
        )
        .0
}

#[test]
fn a_restored_backup_starts_a_new_generation_and_keeps_deleted_groups_deleted() {
    let data = temporary_directory("data");
    let backup = temporary_directory("backup");

    let server = Server::start(&data);
    for gid in [KEPT, DELETED] {
        assert_eq!(server.request("PUT", &format!("/v1/groups/{gid}"), &[], "").0, 201);
    }
    assert_eq!(write_bookmark(&server, KEPT, 0, "aaaa"), 200);
    let window = r#"{"payload":"AAAA"}"#;
    let path = format!("/v1/groups/{KEPT}/windows/{DEVICE}");
    let headers = [("X-Group-Generation", "1"), ("If-None-Match", "*")];
    assert_eq!(server.request("PUT", &path, &headers, window).0, 200);

    // A second server can't share the directory. It exits at once, and is stopped if it doesn't.
    let mut second = Command::new(BINARY)
        .args(["--listen", "127.0.0.1:0", "--data-directory"])
        .arg(&data)
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .unwrap();
    let deadline = std::time::Instant::now() + std::time::Duration::from_secs(10);
    let status = loop {
        if let Some(status) = second.try_wait().unwrap() {
            break Some(status);
        }
        if std::time::Instant::now() > deadline {
            let _ = second.kill();
            let _ = second.wait();
            break None;
        }
        std::thread::sleep(std::time::Duration::from_millis(20));
    };
    assert!(status.is_some_and(|status| !status.success()));

    // The backup runs beside the live server.
    let output = run(&["backup", "--output"], &data, &backup);
    assert!(output.status.success(), "{}", String::from_utf8_lossy(&output.stderr));
    // A backup never writes into a directory that has something in it.
    assert!(!run(&["backup", "--output"], &data, &backup).status.success());

    // After the backup, one group gains a bookmark and the other is deleted.
    assert_eq!(write_bookmark(&server, KEPT, 1, "bbbb"), 200);
    assert_eq!(
        server.request("DELETE", &format!("/v1/groups/{DELETED}"), &[], "").0,
        200
    );

    // A restore refuses to run under a live server.
    let refused = run(&["restore", "--from"], &data, &backup);
    assert!(!refused.status.success());
    server.stop();

    let restored = run(&["restore", "--from"], &data, &backup);
    assert!(
        restored.status.success(),
        "{}",
        String::from_utf8_lossy(&restored.stderr)
    );

    let server = Server::start(&data);
    let (status, body) = server.request("GET", &format!("/v1/groups/{KEPT}/bookmarks"), &[], "");
    assert_eq!(status, 200);
    let generation = generation_of(&body);
    assert!(generation > 1, "{body}");
    assert!(body.contains("aaaa") && !body.contains("bbbb"), "{body}");

    // Windows start over, and the group deleted after the backup stays deleted.
    let (status, body) = server.request("GET", &format!("/v1/groups/{KEPT}/windows"), &[], "");
    assert_eq!(status, 200);
    assert!(body.contains(r#""records":[]"#), "{body}");
    let (status, body) = server.request("GET", &format!("/v1/groups/{DELETED}/windows"), &[], "");
    assert_eq!(status, 410, "{body}");
    assert_eq!(server.request("PUT", &format!("/v1/groups/{DELETED}"), &[], "").0, 410);

    // Writes from before the restore fail on the generation, which sends devices to a full pull.
    assert_eq!(write_bookmark(&server, KEPT, 1, "cccc"), 412);
    server.stop();

    // Restoring the same backup again gives yet another generation, never one that devices saw before.
    let restored = run(&["restore", "--from"], &data, &backup);
    assert!(
        restored.status.success(),
        "{}",
        String::from_utf8_lossy(&restored.stderr)
    );
    let server = Server::start(&data);
    let (_, body) = server.request("GET", &format!("/v1/groups/{KEPT}/bookmarks"), &[], "");
    assert!(generation_of(&body) > generation, "{body}");
    server.stop();

    let _ = std::fs::remove_dir_all(&data);
    let _ = std::fs::remove_dir_all(&backup);
}

fn generation_of(body: &str) -> i64 {
    let json: serde_json::Value = serde_json::from_str(body).expect("a JSON body");
    json["generation"].as_i64().expect("a generation")
}

#[test]
fn an_unfinished_restore_or_backup_is_never_taken_for_a_finished_one() {
    let data = temporary_directory("unfinished-data");
    let backup = temporary_directory("unfinished-backup");

    let server = Server::start(&data);
    assert_eq!(server.request("PUT", &format!("/v1/groups/{KEPT}"), &[], "").0, 201);
    assert_eq!(write_bookmark(&server, KEPT, 0, "aaaa"), 200);
    server.stop();

    // A backup that stopped before it finished has no database under its final name, so nothing restores from it.
    std::fs::create_dir_all(&backup).unwrap();
    std::fs::write(backup.join("sync.db.partial"), b"").unwrap();
    let refused = run(&["restore", "--from"], &data, &backup);
    assert!(!refused.status.success());
    // Nor does an empty database.
    std::fs::write(backup.join("sync.db"), b"").unwrap();
    let refused = run(&["restore", "--from"], &data, &backup);
    assert!(!refused.status.success());
    assert!(String::from_utf8_lossy(&refused.stderr).contains("no sync data"));
    std::fs::remove_dir_all(&backup).unwrap();

    let backed_up = run(&["backup", "--output"], &data, &backup);
    assert!(
        backed_up.status.success(),
        "{}",
        String::from_utf8_lossy(&backed_up.stderr)
    );
    assert!(!backup.join("sync.db.partial").exists());

    // A backup without its log of deleted groups, as from a copy that stopped partway, isn't one to restore.
    let log = std::fs::read(backup.join("deleted-groups.log")).unwrap();
    std::fs::remove_file(backup.join("deleted-groups.log")).unwrap();
    let refused = run(&["restore", "--from"], &data, &backup);
    assert!(!refused.status.success());
    std::fs::write(backup.join("deleted-groups.log"), log).unwrap();

    // Nor is a backup inside the data directory, which the restore clears out.
    let inside = data.join("restoring");
    std::fs::create_dir_all(&inside).unwrap();
    std::fs::copy(backup.join("sync.db"), inside.join("sync.db")).unwrap();
    std::fs::copy(backup.join("deleted-groups.log"), inside.join("deleted-groups.log")).unwrap();
    let refused = run(&["restore", "--from"], &data, &inside);
    assert!(!refused.status.success());
    assert!(inside.join("sync.db").exists());
    std::fs::remove_dir_all(&inside).unwrap();
    // And backups never go there.
    assert!(
        !run(&["backup", "--output"], &data, &data.join("backups"))
            .status
            .success()
    );

    // A backup that's read-only restores all the same.
    for file in ["sync.db", "deleted-groups.log"] {
        let mut permissions = std::fs::metadata(backup.join(file)).unwrap().permissions();
        permissions.set_readonly(true);
        std::fs::set_permissions(backup.join(file), permissions).unwrap();
    }

    // A restore that stopped partway leaves a marker, and the server won't start until a restore runs again.
    std::fs::write(data.join("restore-in-progress"), b"").unwrap();
    let refused = Command::new(BINARY)
        .args(["--listen", "127.0.0.1:0", "--data-directory"])
        .arg(&data)
        .output()
        .unwrap();
    assert!(!refused.status.success());
    assert!(String::from_utf8_lossy(&refused.stderr).contains("didn't finish"));

    let restored = run(&["restore", "--from"], &data, &backup);
    assert!(
        restored.status.success(),
        "{}",
        String::from_utf8_lossy(&restored.stderr)
    );
    assert!(!data.join("restore-in-progress").exists());
    assert!(!data.join("restoring").exists());
    let server = Server::start(&data);
    let (status, body) = server.request("GET", &format!("/v1/groups/{KEPT}/bookmarks"), &[], "");
    assert_eq!(status, 200);
    assert!(body.contains("aaaa"), "{body}");
    server.stop();

    let _ = std::fs::remove_dir_all(&data);
    let _ = std::fs::remove_dir_all(&backup);
}
