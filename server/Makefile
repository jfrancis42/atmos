# atmos-server (flavor 2, stage 2). Needs libcurl for the SWPC fetch; `make NO_CURL=1` builds without it
# (then only a cached SWPC copy, or manual values, can drive the model).
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include
HEADERS   = $(wildcard ../include/hfsim/*.hpp) $(wildcard ../include/atmos/*.hpp) swpc.hpp
ifdef NO_CURL
  DEFS = -DATMOS_NO_CURL
  LIBS = -pthread
else
  DEFS =
  LIBS = -pthread -lcurl
endif

all: atmos-server

atmos-server: atmos-server.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(DEFS) $(INCLUDE) $< -o $@ $(LIBS)

bench: atmos-server
	nice -n 19 ./atmos-server --bench 8 --bench-seconds 10 --utc "2026-12-06 18:00" --no-es

clean:
	rm -f atmos-server

.PHONY: all bench clean
