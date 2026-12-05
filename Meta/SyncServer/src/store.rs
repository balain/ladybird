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

/// The largest sealed bookmark record.
pub const MAXIMUM_BOOKMARK_RECORD_SIZE: usize = 64 * 1024;

/// The most that a group's bookmark records may add up to, counted as a pull of all of them sends them: in base64, with
/// their IDs, and with room for the JSON around each. That stays below the 16 MiB that a client reads of a response.
pub const MAXIMUM_BOOKMARK_COLLECTION_SIZE: usize = 12 * 1024 * 1024;

/// What a bookmark record counts against the collection's limit.
pub fn bookmark_record_cost(record_id: &str, payload_length: usize) -> usize {
    payload_length.div_ceil(3) * 4 + record_id.len() + 32
}

/// The same, in SQL, for the records that a group has already.
const BOOKMARK_RECORD_COST_SQL: &str = "((LENGTH(payload) + 2) / 3) * 4 + LENGTH(record_id) + 32";

#[derive(Debug, PartialEq, Eq)]
pub enum StoreError {
    GroupNotFound,
    GroupExists,
    GroupDeleted,
    Unauthorized,
    GenerationMismatch,
    VersionMismatch,
    TooLarge,
    Invalid,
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

pub struct BookmarkRecord {
    pub record_id: String,
    pub payload: Vec<u8>,
}

/// The bookmark records that changed after a version of a group's collection.
pub struct BookmarkChanges {
    pub generation: i64,
    pub version: i64,
    pub records: Vec<BookmarkRecord>,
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

/// Bookmark record IDs are up to 64 lowercase hexadecimal digits and hyphens, as UUIDs are.
pub fn is_valid_record_id(id: &str) -> bool {
    (1..=64).contains(&id.len()) && id.bytes().all(|byte| matches!(byte, b'0'..=b'9' | b'a'..=b'f' | b'-'))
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
            );
            CREATE TABLE IF NOT EXISTS bookmarks (
                gid TEXT NOT NULL REFERENCES groups (gid) ON DELETE CASCADE,
                record_id TEXT NOT NULL,
                version INTEGER NOT NULL,
                payload BLOB NOT NULL,
                PRIMARY KEY (gid, record_id)
            );
            CREATE INDEX IF NOT EXISTS bookmarks_by_version ON bookmarks (gid, version);",
        )?;
        // Data directories from before bookmarks sync lack the collection's version.
        let has_bookmarks_version = connection
            .prepare("SELECT 1 FROM pragma_table_info('groups') WHERE name = 'bookmarks_version'")?
            .exists([])?;
        if !has_bookmarks_version {
            connection.execute_batch("ALTER TABLE groups ADD COLUMN bookmarks_version INTEGER NOT NULL DEFAULT 0;")?;
        }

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

    /// Checks a request's token inside a transaction, and gives the group's generation.
    fn authorize_in(transaction: &rusqlite::Transaction, gid: &str, token: &str) -> Result<i64, StoreError> {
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
        Ok(generation)
    }

    /// Gives the group's generation, the version of its bookmark collection, and the records that changed after
    /// `since`, read from one snapshot of the database.
    pub fn bookmarks(&mut self, gid: &str, token: &str, since: i64) -> Result<BookmarkChanges, StoreError> {
        if self.deleted_groups.contains(gid) {
            return Err(StoreError::GroupDeleted);
        }
        let transaction = self.connection.transaction()?;
        let generation = Self::authorize_in(&transaction, gid, token)?;
        let version: i64 = transaction.query_row(
            "SELECT bookmarks_version FROM groups WHERE gid = ?1",
            params![gid],
            |row| row.get(0),
        )?;
        let mut statement = transaction.prepare(
            "SELECT record_id, payload FROM bookmarks WHERE gid = ?1 AND version > ?2 ORDER BY version, record_id",
        )?;
        let records = statement
            .query_map(params![gid, since], |row| {
                Ok(BookmarkRecord {
                    record_id: row.get(0)?,
                    payload: row.get(1)?,
                })
            })?
            .collect::<Result<Vec<_>, _>>()?;
        Ok(BookmarkChanges {
            generation,
            version,
            records,
        })
    }

    /// Writes bookmark records if the collection is still at the version that `etag` names, and gives its new version.
    pub fn put_bookmarks(
        &mut self,
        gid: &str,
        token: &str,
        generation: i64,
        etag: &str,
        records: &[BookmarkRecord],
    ) -> Result<i64, StoreError> {
        if records.is_empty() {
            return Err(StoreError::Invalid);
        }
        let mut record_ids = HashSet::new();
        for record in records {
            if !is_valid_record_id(&record.record_id) || !record_ids.insert(record.record_id.as_str()) {
                return Err(StoreError::Invalid);
            }
            if record.payload.len() > MAXIMUM_BOOKMARK_RECORD_SIZE {
                return Err(StoreError::TooLarge);
            }
        }
        if self.deleted_groups.contains(gid) {
            return Err(StoreError::GroupDeleted);
        }

        let transaction = self.connection.transaction()?;
        if generation != Self::authorize_in(&transaction, gid, token)? {
            return Err(StoreError::GenerationMismatch);
        }
        let current_version: i64 = transaction.query_row(
            "SELECT bookmarks_version FROM groups WHERE gid = ?1",
            params![gid],
            |row| row.get(0),
        )?;
        if etag != etag_for_version(current_version) {
            return Err(StoreError::VersionMismatch);
        }

        // The collection's size once these records replace the ones they name.
        let mut size: i64 = transaction.query_row(
            &format!("SELECT COALESCE(SUM({BOOKMARK_RECORD_COST_SQL}), 0) FROM bookmarks WHERE gid = ?1"),
            params![gid],
            |row| row.get(0),
        )?;
        for record in records {
            let replaced: Option<i64> = transaction
                .query_row(
                    &format!("SELECT {BOOKMARK_RECORD_COST_SQL} FROM bookmarks WHERE gid = ?1 AND record_id = ?2"),
                    params![gid, record.record_id],
                    |row| row.get(0),
                )
                .optional()?;
            let cost = bookmark_record_cost(&record.record_id, record.payload.len());
            size = size - replaced.unwrap_or(0) + i64::try_from(cost).unwrap_or(i64::MAX);
        }
        if size > i64::try_from(MAXIMUM_BOOKMARK_COLLECTION_SIZE).unwrap_or(i64::MAX) {
            return Err(StoreError::TooLarge);
        }

        let version: i64 = transaction.query_row(
            "UPDATE groups SET bookmarks_version = bookmarks_version + 1 WHERE gid = ?1 RETURNING bookmarks_version",
            params![gid],
            |row| row.get(0),
        )?;
        for record in records {
            transaction.execute(
                "INSERT INTO bookmarks (gid, record_id, version, payload) VALUES (?1, ?2, ?3, ?4)
                 ON CONFLICT (gid, record_id) DO UPDATE SET version = ?3, payload = ?4",
                params![gid, record.record_id, version, record.payload],
            )?;
        }
        transaction.commit()?;
        Ok(version)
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

    /// Gives every group a new generation and clears the window records, for use after restoring a backup. Bookmark
    /// records stay: devices take all of them in a full pull, and send back what the backup lacks.
    ///
    /// A new generation is at least the time in milliseconds, times 1024, plus a random number below 1024, so that
    /// restoring the same backup twice gives a group a generation that it never had before, which a device might still
    /// hold, even if the clock was set back in between. That stays below 2^53, which every JSON parser reads exactly.
    pub fn start_new_generation(&mut self) -> Result<(), StoreError> {
        let now = i64::try_from(
            SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap_or_default()
                .as_millis(),
        )
        .unwrap_or(0);
        // The standard library seeds each RandomState from the operating system's random number generator.
        let random = std::hash::BuildHasher::build_hasher(&std::collections::hash_map::RandomState::new());
        let floor = now.saturating_mul(1024) + i64::try_from(std::hash::Hasher::finish(&random) % 1024).unwrap_or(0);
        let transaction = self.connection.transaction()?;
        transaction.execute("UPDATE groups SET generation = MAX(generation + 1, ?1)", params![floor])?;
        transaction.execute("DELETE FROM windows", [])?;
        transaction.commit()?;
        Ok(())
    }
}
