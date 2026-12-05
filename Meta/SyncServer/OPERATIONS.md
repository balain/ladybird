# Running ladybird-sync-server

This guide covers running the server for a few personal Ladybird installs: deploying it, deciding who may create
groups, backing it up and restoring it, cutting off a lost device, and upgrading it.

The server only ever holds ciphertext, and a hash of each group's token. Someone who reads its data learns how many
groups and devices there are, how large their records are, and when they change, but not what the records say.

## Deploying

The server speaks plain HTTP. Ladybird reaches a sync server over HTTPS, or over HTTP only on the same machine, so
another machine needs a reverse proxy in front of the server that terminates TLS.

With Docker, `compose.yaml` builds the image, keeps the data in the `sync-data` volume, and publishes the server only on
the host's loopback address, for a proxy on the same host:

```sh
cd Meta/SyncServer
docker compose up -d --build
```

The container runs the server as an unprivileged user, with its data in `/data`. Use Docker Engine 28 or newer: older
engines let other machines on the same local network reach ports published on the host's loopback address, past the
proxy. Without Docker, build it with
`cargo build --release` and run it under a service manager as a user of its own:

```sh
ladybird-sync-server --listen 127.0.0.1:8787 --data-directory /var/lib/ladybird-sync
```

Only one server may use a data directory at a time. A second one refuses to start.

A proxy such as Caddy then serves it under a name of your own, with a certificate that it gets by itself:

```caddyfile
sync.example.org {
    reverse_proxy 127.0.0.1:8787
}
```

Let the proxy pass requests and responses of up to 16 MiB, which is what Ladybird reads of a response. Point Ladybird at `https://sync.example.org/` when you create a group in about:sync.

## Deciding who may create groups

Anyone who can reach the server can create a group on it, and fill it up to the server's limits. Every other request
needs a group's token, so the only request to restrict is the one that creates a group: `PUT /v1/groups/{group}`, with
nothing after the group's ID. A device sends it when it creates a group, and again until the server's answer gets through.
Devices that join send no such request.

The simplest way is to keep the server off the public internet, on a private network such as a WireGuard or Tailscale
network, so that only your own devices reach it.

On a public address, let the proxy refuse group creation from anywhere but addresses that you trust, such as your home
network, and create groups from there. Keep the creating device there until about:sync shows that it synced:

```caddyfile
sync.example.org {
    @creates_group {
        method PUT
        path_regexp ^/v1/groups/[0-9a-f-]+$
        not remote_ip 203.0.113.0/24
    }
    respond @creates_group 403
    reverse_proxy 127.0.0.1:8787
}
```

## Backing up

`backup` copies the data directory into an empty directory, while the server keeps running:

```sh
ladybird-sync-server backup --data-directory /var/lib/ladybird-sync --output /backups/ladybird-sync-2026-12-05
```

With Docker, run it in a second container that shares the volume:

```sh
docker compose run --rm -v "$PWD/backups:/backups" sync \
    backup --data-directory /data --output /backups/ladybird-sync-2026-12-05
```

The bind-mounted directory must be writable by uid 10001, the user that the container runs as. Copy the backups off the
machine. They're as private as the server's data: ciphertext, and hashes of the groups' tokens.

## Restoring

Stop the server first: `restore` refuses to run while a server uses the data directory.

```sh
docker compose stop sync
docker compose run --rm -v "$PWD/backups:/backups" sync \
    restore --data-directory /data --from /backups/ladybird-sync-2026-12-05 \
    && docker compose start sync
```

Without Docker, stop the service, run `ladybird-sync-server restore --data-directory … --from …`, and start it again if
the restore succeeded. Keep backups outside the data directory; a restore refuses one that's inside it.

Start the server only once the restore says that it finished. The restore prepares the new data beside the old and swaps
them at the end. If it stops partway, the server refuses to start on that data directory until you run the same restore
again, which then finishes it. A restore refuses a backup that didn't finish, and doesn't run while a backup does.

`restore` checks the backup, replaces the database with it, and starts a new generation for every group. Devices notice
the new generation the next time they sync. Each one publishes its windows again, reads all of the group's bookmarks
again, and sends back whatever changes it made since the backup. Groups that were deleted after the backup stay
deleted.

A data directory restored by other means, such as from a file system snapshot, needs the same new generation. Start the
server once with `--start-new-generation`. Otherwise devices would trust what they knew of data that the server no
longer has. Such a restore also rolls back `deleted-groups.log`, so save the current one first, and add any group that it
names to the restored one before you start the server. If the current log is lost, and the snapshot is from before a
group was deleted, start empty instead, as [Cutting off a lost device](#cutting-off-a-lost-device) describes.

## Cutting off a lost device

Every device in a group holds the group's key. The server can't tell devices apart, so the way to cut one off is to
retire the group:

1. On a device that you still have, open about:sync, note which devices are in the group, and delete the group. The
   server forgets everything that the group held, and refuses the group's ID from then on, so the lost device can
   neither read nor write anything more.
2. Create a new group on that device, and join your other devices to it again with its pairing code. Each device keeps
   its own bookmarks when it leaves a group, and turning on bookmark sync in the new group merges them again.

What the lost device synced before you deleted the group stays on it. Deleting the group stops further access; it
doesn't take back what the device already has.

Back up right after you delete a group, and copy that backup off the machine. The server remembers deleted groups in
`deleted-groups.log` in its data directory, and every backup carries a copy. A restore keeps a group deleted if either
the backup's copy or the data directory's names it. If the data directory is lost, and the newest backup that you have
is from before the deletion, don't restore it: the restored server would let the lost device back into the retired group,
and none of your own devices belongs to that group any more to delete it again. Start the server with an empty data
directory instead, and create a new group. The devices keep their bookmarks, so turning on bookmark sync brings them
back to the server, and each device publishes its windows again.

## Upgrading

Back up first. Then, with Docker:

```sh
git pull
docker compose up -d --build
```

Without Docker, build the new version, stop the service, replace the binary, and start it again. The server updates its
database's schema when it starts, and a database from an earlier version keeps working. Going back to an earlier version
after an upgrade means restoring the backup taken before it.
