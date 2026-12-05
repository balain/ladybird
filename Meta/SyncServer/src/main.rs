/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! A server that keeps end-to-end encrypted sync data for a few personal Ladybird installs. It speaks plain HTTP, and
//! is meant to sit behind a reverse proxy that terminates TLS and decides who may create groups.
//!
//! Usage:
//!     ladybird-sync-server [--listen ADDRESS:PORT] [--data-directory PATH] [--start-new-generation]
//!     ladybird-sync-server backup --data-directory PATH --output EMPTY-DIRECTORY
//!     ladybird-sync-server restore --data-directory PATH --from BACKUP-DIRECTORY

mod api;
mod store;

use std::fs::File;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use tiny_http::{Header, Server};

enum Command {
    Serve,
    BackUp(PathBuf),
    Restore(PathBuf),
}

struct Options {
    command: Command,
    listen: String,
    data_directory: PathBuf,
    start_new_generation: bool,
}

fn parse_options() -> Result<Options, String> {
    let mut options = Options {
        command: Command::Serve,
        listen: "127.0.0.1:8787".to_owned(),
        data_directory: PathBuf::from("sync-data"),
        start_new_generation: false,
    };
    let mut arguments = std::env::args().skip(1).peekable();
    let subcommand = arguments.next_if(|argument| argument == "backup" || argument == "restore");
    let mut source_or_destination = None;
    while let Some(argument) = arguments.next() {
        match argument.as_str() {
            "--listen" => options.listen = arguments.next().ok_or("--listen takes an address")?,
            "--data-directory" => {
                options.data_directory = arguments.next().ok_or("--data-directory takes a path")?.into();
            }
            // After restoring a backup, every client must take a full pull before it trusts its local state again.
            "--start-new-generation" => options.start_new_generation = true,
            "--output" if subcommand.as_deref() == Some("backup") => {
                source_or_destination = Some(PathBuf::from(arguments.next().ok_or("--output takes a path")?));
            }
            "--from" if subcommand.as_deref() == Some("restore") => {
                source_or_destination = Some(PathBuf::from(arguments.next().ok_or("--from takes a path")?));
            }
            _ => return Err(format!("Unknown argument: {argument}")),
        }
    }
    options.command = match subcommand.as_deref() {
        Some("backup") => Command::BackUp(source_or_destination.ok_or("backup needs --output")?),
        Some("restore") => Command::Restore(source_or_destination.ok_or("restore needs --from")?),
        _ => Command::Serve,
    };
    Ok(options)
}

fn header_value<'a>(request: &'a tiny_http::Request, name: &'static str) -> Option<&'a str> {
    request
        .headers()
        .iter()
        .find(|header| header.field.equiv(name))
        .map(|header| header.value.as_str())
}

/// Locks the data directory for as long as the file stays open, so that a restore never runs under a live server, and
/// two servers never share a directory.
fn lock_data_directory(directory: &Path) -> Result<File, String> {
    lock(
        directory,
        "lock",
        false,
        "Another ladybird-sync-server is using the data directory",
    )
}

/// Backups share a lock that a restore takes for itself, so that a backup never copies a restore that's partway done.
/// The server doesn't take it, so backups run while it serves.
fn lock_backups(directory: &Path, is_restore: bool) -> Result<File, String> {
    let message = if is_restore {
        "A backup of the data directory is under way"
    } else {
        "A restore into the data directory is under way"
    };
    lock(directory, "backup.lock", !is_restore, message)
}

fn lock(directory: &Path, name: &str, shared: bool, message: &str) -> Result<File, String> {
    std::fs::create_dir_all(directory).map_err(|error| format!("Unable to create the data directory: {error}"))?;
    let file =
        File::create(directory.join(name)).map_err(|error| format!("Unable to lock the data directory: {error}"))?;
    let locked = if shared {
        file.try_lock_shared()
    } else {
        file.try_lock()
    };
    locked.map_err(|_| message.to_owned())?;
    Ok(file)
}

fn main() -> ExitCode {
    let options = match parse_options() {
        Ok(options) => options,
        Err(message) => {
            eprintln!("{message}");
            return ExitCode::FAILURE;
        }
    };

    match &options.command {
        Command::BackUp(output) => {
            let _lock = match lock_backups(&options.data_directory, false) {
                Ok(lock) => lock,
                Err(message) => {
                    eprintln!("{message}");
                    return ExitCode::FAILURE;
                }
            };
            return match store::Store::back_up(&options.data_directory, output) {
                Ok(()) => {
                    println!("Backed up to {}", output.display());
                    ExitCode::SUCCESS
                }
                Err(error) => {
                    eprintln!("Unable to back up: {error:?}");
                    ExitCode::FAILURE
                }
            };
        }
        Command::Restore(backup) => {
            let _lock = match lock_data_directory(&options.data_directory) {
                Ok(lock) => lock,
                Err(message) => {
                    eprintln!("{message}");
                    return ExitCode::FAILURE;
                }
            };
            let _backup_lock = match lock_backups(&options.data_directory, true) {
                Ok(lock) => lock,
                Err(message) => {
                    eprintln!("{message}");
                    return ExitCode::FAILURE;
                }
            };
            return match store::Store::restore(&options.data_directory, backup) {
                Ok(()) => {
                    println!("Restored from {}, with a new generation", backup.display());
                    ExitCode::SUCCESS
                }
                Err(error) => {
                    eprintln!("Unable to restore: {error:?}");
                    ExitCode::FAILURE
                }
            };
        }
        Command::Serve => {}
    }

    let _lock = match lock_data_directory(&options.data_directory) {
        Ok(lock) => lock,
        Err(message) => {
            eprintln!("{message}");
            return ExitCode::FAILURE;
        }
    };
    let mut store = match store::Store::open(&options.data_directory) {
        Ok(store) => store,
        Err(error) => {
            eprintln!("Unable to open the data directory: {error:?}");
            return ExitCode::FAILURE;
        }
    };
    if options.start_new_generation
        && let Err(error) = store.start_new_generation()
    {
        eprintln!("Unable to start a new generation: {error:?}");
        return ExitCode::FAILURE;
    }
    let server = match Server::http(&options.listen) {
        Ok(server) => server,
        Err(error) => {
            eprintln!("Unable to listen on {}: {error}", options.listen);
            return ExitCode::FAILURE;
        }
    };
    // The address it listens on, which names the port that the system chose if the one asked for was 0.
    match server.server_addr().to_ip() {
        Some(address) => println!("Listening on {address}"),
        None => println!("Listening on {}", options.listen),
    }

    // One request at a time keeps every database transaction free of contention.
    for mut request in server.incoming_requests() {
        let mut body = Vec::new();
        let limit = u64::try_from(api::MAXIMUM_REQUEST_SIZE + 1).unwrap_or(u64::MAX);
        if request.as_reader().take(limit).read_to_end(&mut body).is_err() {
            continue;
        }
        let method = request.method().as_str().to_owned();
        let path = request.url().split('?').next().unwrap_or("").to_owned();
        let response = api::handle(
            &mut store,
            &api::Request {
                method: &method,
                path: &path,
                authorization: header_value(&request, "Authorization"),
                group_generation: header_value(&request, "X-Group-Generation"),
                if_match: header_value(&request, "If-Match"),
                if_none_match: header_value(&request, "If-None-Match"),
                body: &body,
            },
        );

        let mut http_response =
            tiny_http::Response::from_string(response.body.to_string()).with_status_code(response.status);
        if let Ok(header) = Header::from_bytes("Content-Type", "application/json") {
            http_response.add_header(header);
        }
        if let Some(etag) = response.etag
            && let Ok(header) = Header::from_bytes("ETag", etag)
        {
            http_response.add_header(header);
        }
        if let Err(error) = request.respond(http_response) {
            eprintln!("Unable to respond: {error}");
        }
    }
    ExitCode::SUCCESS
}
