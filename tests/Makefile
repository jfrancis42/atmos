# atmos tests: the DSP smoke test plus the flavor-2 geometry and propagation unit tests
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include
HEADERS   = $(wildcard ../include/hfsim/*.hpp)
BINS      = smoke hfgeo_test hfprop_test

all: $(BINS)

%: %.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDE) $< -o $@

test: $(BINS)
	./smoke
	./hfgeo_test
	./hfprop_test

clean:
	rm -f $(BINS)

.PHONY: all test clean
