# atmos tests: the DSP smoke test, the flavor-2 geometry and propagation unit tests, and the end-to-end
# server test (starts ../server/atmos-server on 127.0.0.1 and connects four stations; ~15 s, real time) and
# the web page / JSON API test (~5 s)
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include
HEADERS   = $(wildcard ../include/hfsim/*.hpp) $(wildcard ../include/atmos/*.hpp)
BINS      = smoke hfgeo_test hfprop_test ccir_test server_test web_test

all: $(BINS)

%: %.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDE) $< -o $@ -pthread

server:
	$(MAKE) -C ../server

test: $(BINS) server
	./smoke
	./hfgeo_test
	./hfprop_test
	./ccir_test
	./server_test
	./web_test

clean:
	rm -f $(BINS)

.PHONY: all test clean server
