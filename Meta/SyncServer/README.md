# ladybird-sync-server

A small server that stores the encrypted records of Ladybird's window sync. It only ever sees ciphertext and a token
derived from each group's key.

```sh
cargo run --release -- --listen 127.0.0.1:8787 --data-directory sync-data
```

Browsers reach it over HTTPS, or over HTTP on the same machine, which is for testing. Put it behind a TLS-terminating
proxy to serve other machines. After restoring `sync-data` from a backup, start it once with `--start-new-generation`,
so that devices publish their windows again instead of trusting what they knew of the old data.
