# Builds ladybird-sync-server into a small image that runs it as an unprivileged user, with its data in /data.
#
#     docker build -t ladybird-sync-server Meta/SyncServer
#     docker run --init -p 127.0.0.1:8787:8787 -v ladybird-sync:/data ladybird-sync-server

FROM rust:1.98-slim-bookworm AS build
WORKDIR /source
COPY Cargo.toml Cargo.lock ./
COPY src ./src
RUN cargo build --release --locked

FROM debian:bookworm-slim
RUN useradd --system --uid 10001 --home-dir /data --shell /usr/sbin/nologin ladybird \
    && mkdir /data \
    && chown ladybird /data
COPY --from=build /source/target/release/ladybird-sync-server /usr/local/bin/ladybird-sync-server
USER ladybird
VOLUME /data
EXPOSE 8787
ENTRYPOINT ["ladybird-sync-server"]
CMD ["--listen", "0.0.0.0:8787", "--data-directory", "/data"]
