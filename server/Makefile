# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
#
# atmos-server. Needs libcurl for the SWPC fetch; `make NO_CURL=1` builds without it
# (then only a cached SWPC copy, or manual values, can drive the model).
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include
HEADERS   = $(wildcard ../include/hfsim/*.hpp) $(wildcard ../include/atmos/*.hpp) swpc.hpp http.hpp
ifdef NO_CURL
  DEFS = -DATMOS_NO_CURL
  LIBS = -pthread
else
  DEFS =
  LIBS = -pthread -lcurl
endif

all: atmos-server

atmos-server: atmos-server.cpp $(HEADERS) web_ui.inc
	$(CXX) $(CXXFLAGS) $(DEFS) $(INCLUDE) $< -o $@ $(LIBS)

# the web page (web_ui.html, edit that) becomes a C++ raw string literal included by atmos-server.cpp
web_ui.inc: web_ui.html
	@if grep -q ')ATMOSUI"' $<; then echo "web_ui.html must not contain )ATMOSUI\"" >&2; exit 1; fi
	{ printf 'R"ATMOSUI('; cat $<; printf ')ATMOSUI"\n'; } > $@.tmp && mv $@.tmp $@

bench: atmos-server
	nice -n 19 ./atmos-server --bench 8 --bench-seconds 10 --utc "2026-12-06 18:00" --no-es

clean:
	rm -f atmos-server web_ui.inc web_ui.inc.tmp

.PHONY: all bench clean
