/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! A server that keeps end-to-end encrypted sync data for a few personal Ladybird installs. It speaks plain HTTP, and
//! is meant to sit behind a reverse proxy that terminates TLS and decides who may create groups.
//!
//! Usage: ladybird-sync-server [--listen ADDRESS:PORT] [--data-directory PATH] [--start-new-generation]

mod api;
mod store;

use std::io::Read;
use std::path::PathBuf;
use std::process::ExitCode;
use tiny_http::{Header, Server};

struct Options {
    listen: String,
    data_directory: PathBuf,
    start_new_generation: bool,
}

fn parse_options() -> Result<Options, String> {
    let mut options = Options {
        listen: "127.0.0.1:8787".to_owned(),
        data_directory: PathBuf::from("sync-data"),
        start_new_generation: false,
    };
    let mut arguments = std::env::args().skip(1);
    while let Some(argument) = arguments.next() {
        match argument.as_str() {
            "--listen" => options.listen = arguments.next().ok_or("--listen takes an address")?,
            "--data-directory" => {
                options.data_directory = arguments.next().ok_or("--data-directory takes a path")?.into();
            }
            // After restoring a backup, every client must take a full pull before it trusts its local state again.
            "--start-new-generation" => options.start_new_generation = true,
            _ => return Err(format!("Unknown argument: {argument}")),
        }
    }
    Ok(options)
}

fn header_value<'a>(request: &'a tiny_http::Request, name: &'static str) -> Option<&'a str> {
    request
        .headers()
        .iter()
        .find(|header| header.field.equiv(name))
        .map(|header| header.value.as_str())
}

fn main() -> ExitCode {
    let options = match parse_options() {
        Ok(options) => options,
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
    println!("Listening on {}", options.listen);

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
