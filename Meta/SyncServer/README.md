# ladybird-sync-server

A small server that stores the encrypted records of Ladybird's sync: each device's windows, and the bookmarks of the
devices that sync them. It only ever sees ciphertext and a token derived from each group's key.

```sh
cargo run --release -- --listen 127.0.0.1:8787 --data-directory sync-data
```

Browsers reach it over HTTPS, or over HTTP on the same machine, which is for testing. Put it behind a TLS-terminating
proxy to serve other machines. [OPERATIONS.md](OPERATIONS.md) covers deploying it with Docker, deciding who may create
groups, backups, cutting off a lost device, and upgrades.

It backs itself up while it runs, and restores a backup while it's stopped:

```sh
ladybird-sync-server backup --data-directory sync-data --output backups/2026-12-05
ladybird-sync-server restore --data-directory sync-data --from backups/2026-12-05
```

A restore starts a new generation, so that devices publish their windows again instead of trusting what they knew of
the old data. Bookmarks survive it: each device reads all of them again, and sends back whatever the backup lacks. A
data directory restored by other means needs the same, from starting the server once with `--start-new-generation`.

A group's bookmarks are one collection with a version that every write advances. A device reads what changed after the
version it last saw, from `GET /v1/groups/{group}/bookmarks/after/{version}`, or all of it from
`GET /v1/groups/{group}/bookmarks`. It writes with `POST /v1/groups/{group}/bookmarks`, naming the version it read in
`If-Match`, so that a write that crosses another device's fails, and the device merges and tries again. A collection
holds up to 12 MiB, counted as a pull sends it: each sealed record in base64, with its ID and a little room for the JSON
around it.
