/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The groups and their records. Everything a client sends is opaque here, apart from the routing fields.

use rusqlite::{Connection, OptionalExtension, params};
use sha2::{Digest, Sha256};
use std::collections::HashSet;
use std::fs::{File, OpenOptions};
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};
use subtle::ConstantTimeEq;

/// The largest sealed window snapshot a device may publish.
pub const MAXIMUM_WINDOW_SNAPSHOT_SIZE: usize = 256 * 1024;

#[derive(Debug, PartialEq, Eq)]
pub enum StoreError {
    GroupNotFound,
    GroupExists,
    GroupDeleted,
    Unauthorized,
    GenerationMismatch,
    VersionMismatch,
    TooLarge,
    Internal(String),
}

impl From<rusqlite::Error> for StoreError {
    fn from(error: rusqlite::Error) -> Self {
        Self::Internal(error.to_string())
    }
}

impl From<std::io::Error> for StoreError {
    fn from(error: std::io::Error) -> Self {
        Self::Internal(error.to_string())
    }
}

#[derive(Debug, PartialEq, Eq)]
pub enum Created {
    New,
    AlreadyExisted,
}

/// What a write of a device's window record expects to find.
#[derive(Debug, Clone)]
pub enum Precondition {
    /// The record has this ETag.
    Matches(String),
    /// There is no record yet.
    Absent,
}

pub struct WindowRecord {
    pub device_id: String,
    pub etag: String,
    pub payload: Vec<u8>,
}

pub struct Store {
    connection: Connection,
    deleted_groups_log: PathBuf,
    deleted_groups: HashSet<String>,
}

/// Group and device IDs are 32 lowercase hexadecimal digits.
pub fn is_valid_id(id: &str) -> bool {
    id.len() == 32 && id.bytes().all(|byte| matches!(byte, b'0'..=b'9' | b'a'..=b'f'))
}

fn token_hash(token: &str) -> Vec<u8> {
    Sha256::digest(token.as_bytes()).to_vec()
}

fn etag_for_version(version: i64) -> String {
    format!("\"{version}\"")
}

fn now_in_milliseconds() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |duration| i64::try_from(duration.as_millis()).unwrap_or(i64::MAX))
}

impl Store {
    /// Opens the database and the log of deleted groups in `directory`. Groups that the log names are deleted again,
    /// so that restoring an older database never brings one back.
    pub fn open(directory: &Path) -> Result<Self, StoreError> {
        std::fs::create_dir_all(directory)?;
        let connection = Connection::open(directory.join("sync.db"))?;
        connection.pragma_update(None, "journal_mode", "WAL")?;
        connection.pragma_update(None, "foreign_keys", "ON")?;
        connection.execute_batch(
            "CREATE TABLE IF NOT EXISTS groups (
                gid TEXT PRIMARY KEY,
                auth_hash BLOB NOT NULL,
                generation INTEGER NOT NULL,
                windows_version INTEGER NOT NULL
            );
            CREATE TABLE IF NOT EXISTS windows (
                gid TEXT NOT NULL REFERENCES groups (gid) ON DELETE CASCADE,
                device_id TEXT NOT NULL,
                version INTEGER NOT NULL,
                payload BLOB NOT NULL,
                updated_at INTEGER NOT NULL,
                PRIMARY KEY (gid, device_id)
            );",
        )?;

        let deleted_groups_log = directory.join("deleted-groups.log");
        let mut deleted_groups = HashSet::new();
        if deleted_groups_log.exists() {
            for line in BufReader::new(File::open(&deleted_groups_log)?).lines() {
                let line = line?;
                if is_valid_id(line.trim()) {
                    deleted_groups.insert(line.trim().to_owned());
                }
            }
        }

        let store = Self {
            connection,
            deleted_groups_log,
            deleted_groups,
        };
        for gid in &store.deleted_groups {
            store
                .connection
                .execute("DELETE FROM groups WHERE gid = ?1", params![gid])?;
        }
        Ok(store)
    }

    /// Creates a group. Creating it again with the same token succeeds, so that a client whose response got lost can
    /// retry.
    pub fn create_group(&mut self, gid: &str, token: &str) -> Result<Created, StoreError> {
        if self.deleted_groups.contains(gid) {
            return Err(StoreError::GroupDeleted);
        }
        let hash = token_hash(token);
        let transaction = self.connection.transaction()?;
        let existing: Option<Vec<u8>> = transaction
            .query_row("SELECT auth_hash FROM groups WHERE gid = ?1", params![gid], |row| {
                row.get(0)
            })
            .optional()?;
        if let Some(existing) = existing {
            return if bool::from(existing.ct_eq(&hash)) {
                Ok(Created::AlreadyExisted)
            } else {
                Err(StoreError::GroupExists)
            };
        }
        transaction.execute(
            "INSERT INTO groups (gid, auth_hash, generation, windows_version) VALUES (?1, ?2, 1, 0)",
            params![gid, hash],
        )?;
        transaction.commit()?;
        Ok(Created::New)
    }

    /// Checks the token of a request to a group, and gives the group's generation.
    fn authorize(&self, gid: &str, token: &str) -> Result<i64, StoreError> {
        if self.deleted_groups.contains(gid) {
            return Err(StoreError::GroupDeleted);
        }
        let row: Option<(Vec<u8>, i64)> = self
            .connection
            .query_row(
                "SELECT auth_hash, generation FROM groups WHERE gid = ?1",
                params![gid],
                |row| Ok((row.get(0)?, row.get(1)?)),
            )
            .optional()?;
        let Some((hash, generation)) = row else {
            return Err(StoreError::GroupNotFound);
        };
        if !bool::from(hash.ct_eq(&token_hash(token))) {
            return Err(StoreError::Unauthorized);
        }
        Ok(generation)
    }

    /// Gives the group's generation and every device's window record, read from one snapshot of the database.
    pub fn windows(&mut self, gid: &str, token: &str) -> Result<(i64, Vec<WindowRecord>), StoreError> {
        if self.deleted_groups.contains(gid) {
            return Err(StoreError::GroupDeleted);
        }
        let transaction = self.connection.transaction()?;
        let generation = {
            let row: Option<(Vec<u8>, i64)> = transaction
                .query_row(
                    "SELECT auth_hash, generation FROM groups WHERE gid = ?1",
                    params![gid],
                    |row| Ok((row.get(0)?, row.get(1)?)),
                )
                .optional()?;
            let Some((hash, generation)) = row else {
                return Err(StoreError::GroupNotFound);
            };
            if !bool::from(hash.ct_eq(&token_hash(token))) {
                return Err(StoreError::Unauthorized);
            }
            generation
        };
        let mut statement =
            transaction.prepare("SELECT device_id, version, payload FROM windows WHERE gid = ?1 ORDER BY device_id")?;
        let records = statement
            .query_map(params![gid], |row| {
                Ok(WindowRecord {
                    device_id: row.get(0)?,
                    etag: etag_for_version(row.get(1)?),
                    payload: row.get(2)?,
                })
            })?
            .collect::<Result<Vec<_>, _>>()?;
        Ok((generation, records))
    }

    /// Publishes or withdraws a device's window snapshot, and gives the new ETag of its record.
    pub fn put_window(
        &mut self,
        gid: &str,
        token: &str,
        device_id: &str,
        generation: i64,
        precondition: &Precondition,
        payload: &[u8],
    ) -> Result<String, StoreError> {
        if payload.len() > MAXIMUM_WINDOW_SNAPSHOT_SIZE {
            return Err(StoreError::TooLarge);
        }
        let current_generation = self.authorize(gid, token)?;
        if generation != current_generation {
            return Err(StoreError::GenerationMismatch);
        }

        let transaction = self.connection.transaction()?;
        let existing: Option<i64> = transaction
            .query_row(
                "SELECT version FROM windows WHERE gid = ?1 AND device_id = ?2",
                params![gid, device_id],
                |row| row.get(0),
            )
            .optional()?;
        let satisfied = match (precondition, existing) {
            (Precondition::Absent, None) => true,
            (Precondition::Matches(etag), Some(version)) => *etag == etag_for_version(version),
            _ => false,
        };
        if !satisfied {
            return Err(StoreError::VersionMismatch);
        }

        let version: i64 = transaction.query_row(
            "UPDATE groups SET windows_version = windows_version + 1 WHERE gid = ?1 RETURNING windows_version",
            params![gid],
            |row| row.get(0),
        )?;
        transaction.execute(
            "INSERT INTO windows (gid, device_id, version, payload, updated_at) VALUES (?1, ?2, ?3, ?4, ?5)
             ON CONFLICT (gid, device_id) DO UPDATE SET version = ?3, payload = ?4, updated_at = ?5",
            params![gid, device_id, version, payload, now_in_milliseconds()],
        )?;
        transaction.commit()?;
        Ok(etag_for_version(version))
    }

    /// Deletes a group and its records for good. The log keeps its ID out of use even if an older backup comes back.
    pub fn delete_group(&mut self, gid: &str, token: &str) -> Result<(), StoreError> {
        self.authorize(gid, token)?;
        let mut log = OpenOptions::new()
            .create(true)
            .append(true)
            .open(&self.deleted_groups_log)?;
        writeln!(log, "{gid}")?;
        log.sync_all()?;
        self.deleted_groups.insert(gid.to_owned());
        self.connection
            .execute("DELETE FROM groups WHERE gid = ?1", params![gid])?;
        Ok(())
    }

    /// Gives every group a new generation and clears the window records, for use after restoring a backup.
    pub fn start_new_generation(&mut self) -> Result<(), StoreError> {
        let transaction = self.connection.transaction()?;
        transaction.execute("UPDATE groups SET generation = generation + 1", [])?;
        transaction.execute("DELETE FROM windows", [])?;
        transaction.commit()?;
        Ok(())
    }
}
