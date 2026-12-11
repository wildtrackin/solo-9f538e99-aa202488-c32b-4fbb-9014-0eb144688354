# syntax=docker/dockerfile:1

# ---- build stage: native C11 solver + HTTP server, zero third-party libs ----
FROM gcc:12-bookworm AS build
WORKDIR /src
COPY Makefile ./
COPY src ./src
RUN make clean && make -j"$(nproc)"

# ---- runtime stage: tiny Debian base, static-ish footprint, low RSS ----
FROM debian:bookworm-slim AS runtime
ENV DEBIAN_FRONTEND=noninteractive \
    WAFER_WEB_DIR=/app/web \
    WAFER_DATA_DIR=/data \
    PORT=8080
WORKDIR /app
COPY --from=build /src/wafer-server /app/wafer-server
COPY web /app/web
RUN chmod +x /app/wafer-server \
    && mkdir -p /data \
    && useradd -r -u 10001 -d /nonexistent wafer \
    && chown -R wafer:wafer /data /app
USER wafer
EXPOSE 8080
VOLUME ["/data"]
HEALTHCHECK --interval=5s --timeout=3s --start-period=30s --retries=20 \
    CMD ["/app/wafer-server", "--health"]
# No shell needed: the binary has a built-in --health probe.
ENTRYPOINT ["/app/wafer-server"]
