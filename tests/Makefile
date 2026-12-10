# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
#
# atmos tests: the DSP smoke test, the flavor-2 geometry and propagation unit tests, the end-to-end
# server test (starts ../server/atmos-server on 127.0.0.1 and connects four stations; ~15 s, real time),
# the web page / REST API / WebSocket / reconnect / auth test (~35 s) and the Python examples test (~25 s;
# needs python3 and ../examples/atmos-client)
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include
HEADERS   = $(wildcard ../include/hfsim/*.hpp) $(wildcard ../include/atmos/*.hpp)
BINS      = smoke hfgeo_test hfprop_test ccir_test client_test server_test web_test

all: $(BINS)

# (server_test, web_test and client_test use the client library, which links OpenSSL)
%: %.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDE) $< -o $@ -pthread -lssl -lcrypto

server:
	$(MAKE) -C ../server

client:
	$(MAKE) -C ../examples atmos-client

test: $(BINS) server client
	./smoke
	./hfgeo_test
	./hfprop_test
	./ccir_test
	./client_test
	./server_test
	./web_test
	python3 ./python_examples_test.py

clean:
	rm -f $(BINS)

.PHONY: all test clean server client
