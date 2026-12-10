# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
#
# atmos examples. atmos-client links OpenSSL (libssl-dev) for https/wss; `make NO_TLS=1` builds it without
# (plain http only).
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include
HEADERS   = $(wildcard ../include/hfsim/*.hpp ../include/atmos/*.hpp)
BINS      = demo proptable atmos-client noisegen
ifdef NO_TLS
TLS_FLAGS = -DATMOS_NO_TLS
TLS_LIBS  =
else
TLS_FLAGS =
TLS_LIBS  = -lssl -lcrypto
endif

all: $(BINS)

%: %.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDE) $< -o $@

atmos-client: atmos-client.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(TLS_FLAGS) $(INCLUDE) $< -o $@ $(TLS_LIBS)

run: demo
	./demo

table: proptable
	./proptable

clean:
	rm -f $(BINS)

.PHONY: all run table clean
