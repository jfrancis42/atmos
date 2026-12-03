# hf-channel-sim demo build
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include

demo: demo.cpp $(wildcard ../include/hfsim/*.hpp)
	$(CXX) $(CXXFLAGS) $(INCLUDE) demo.cpp -o demo

run: demo
	./demo

clean:
	rm -f demo

.PHONY: run clean
