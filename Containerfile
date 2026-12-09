# atmos-server in a container: one simulated 3 kHz HF segment shared by the stations that connect to
# it over TCP (docs/server.md). Build from the repository root:
#
#   podman build -t atmos-server -f Containerfile .
#   podman run -d -p 7373:7373 -p 8080:8080 -v atmos-cache:/state atmos-server
#
# Port 7373 is the stations' protocol; port 8080 is the web page and JSON API (live state, and changes
# to the space weather, ionosphere overrides, sporadic E and the simulated clock). The page listens on
# all interfaces. Without a token ANYONE WHO CAN REACH 8080 CAN CHANGE THE BAND: set one with
# `-e ATMOS_WEB_TOKEN=...` (preferred: it stays out of the command line) or --web-token, and then every
# change needs "Authorization: Bearer <token>" (the page asks for it once). It is plain HTTP, so the
# token crosses the network in the clear; put a TLS proxy in front before exposing it publicly.
#
# By default it models the band as it is right now on 14300 kHz (--now: the clock is the current UTC
# and the space weather comes from NOAA SWPC, cached in /state). Give other options after the image
# name to override them all, e.g. `... atmos-server --utc "2026-12-06 18:00" --sfi 120 --khz 7100`
# (keep --bind 0.0.0.0 and --cache /state). The stations' protocol has no authentication: publish 7373
# only where every client may use it.
#
# If the build context holds a file named sentry-agent (a host-monitoring agent some deployments add to
# every image), it is installed in /usr/local/bin; without one nothing is added.

FROM docker.io/library/debian:13-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ make libcurl4-openssl-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY include/ ./include/
COPY server/ ./server/
RUN make -C server clean all
COPY . /ctx
RUN mkdir -p /extra && if [ -f /ctx/sentry-agent ]; then cp /ctx/sentry-agent /extra/ && chmod 0755 /extra/sentry-agent; fi

FROM docker.io/library/debian:13-slim
# libcurl + CA certificates for the SWPC fetch; python3-minimal only so a host-monitoring agent can run
RUN apt-get update && apt-get install -y --no-install-recommends libcurl4t64 ca-certificates python3-minimal \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/server/atmos-server /usr/local/bin/atmos-server
COPY --from=build /extra/ /usr/local/bin/
RUN useradd --system --uid 1541 --home-dir /state --shell /usr/sbin/nologin atmos \
    && mkdir -p /state && chown 1541:1541 /state
USER 1541
WORKDIR /state
EXPOSE 7373 8080
ENTRYPOINT ["/usr/local/bin/atmos-server"]
CMD ["--now", "--khz", "14300", "--bind", "0.0.0.0", "--port", "7373", "--cache", "/state", "--threads", "3"]
