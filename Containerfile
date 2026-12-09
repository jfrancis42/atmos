# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
#
# atmos-server in a container: one simulated 3 kHz HF segment shared by networked stations
# (docs/server.md, docs/api.md). Build from the repository root:
#
#   podman build -t atmos-server -f Containerfile .
#   podman run -d -p 8080:8080 -v atmos-state:/state atmos-server
#
# ONE port, 8080, carries everything: the web page, the REST API and the stations' audio WebSockets
# (atmos 2.x; the old TCP protocol on 7373 is retired). Changes made from the page or the API (frequency,
# space weather, ionosphere, clock) are saved in /state/settings.json (--state) and restored at the next
# start, over the command line.
#
# ALL AUTHENTICATION IS OFF BY DEFAULT: anyone who can reach 8080 can change the band and register
# stations. Switch it on with environment variables (they stay out of the command line):
#   -e ATMOS_WEB_USER=... -e ATMOS_WEB_PASSWORD=...  a login for the page and the admin API (and reads)
#   -e ATMOS_WEB_TOKEN=...                          an admin token for scripts (Authorization: Bearer)
#   -e ATMOS_STATION_PASSWORD=...                   registering a station needs it
# It is plain HTTP: passwords and tokens cross the network readable. Put a TLS proxy in front before
# exposing the port publicly.
#
# By default it models the band as it is right now on 14300 kHz (--now: the clock is the current UTC
# and the space weather comes from NOAA SWPC, cached in /state). Give other options after the image
# name to override them all, e.g. `... atmos-server --utc "2026-12-06 18:00" --sfi 120 --khz 7100
# --bind 0.0.0.0 --port 8080 --cache /state --state /state/settings.json` (keep the last four).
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
EXPOSE 8080
ENTRYPOINT ["/usr/local/bin/atmos-server"]
CMD ["--now", "--khz", "14300", "--bind", "0.0.0.0", "--port", "8080", "--cache", "/state", "--state", "/state/settings.json", "--threads", "3"]
