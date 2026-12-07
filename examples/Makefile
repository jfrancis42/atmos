# atmos examples
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
INCLUDE   = -I ../include
HEADERS   = $(wildcard ../include/hfsim/*.hpp)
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
