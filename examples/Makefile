# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jeff Francis, N0GQ
#
# atmos examples
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include
HEADERS   = $(wildcard ../include/hfsim/*.hpp ../include/atmos/*.hpp)
BINS      = demo proptable atmos-client noisegen

all: $(BINS)

%: %.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDE) $< -o $@

run: demo
	./demo

table: proptable
	./proptable

clean:
	rm -f $(BINS)

.PHONY: all run table clean
