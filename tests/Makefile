# hf-channel-sim smoke test build
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include

smoke: smoke.cpp $(wildcard ../include/hfsim/*.hpp)
	$(CXX) $(CXXFLAGS) $(INCLUDE) smoke.cpp -o smoke

test: smoke
	./smoke

clean:
	rm -f smoke

.PHONY: test clean
