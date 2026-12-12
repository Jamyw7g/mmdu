CC ?= clang
CFLAGS ?= -O3
WARNINGS = -Wall -Wextra -Wpedantic -Wconversion -Wshadow

.PHONY: all test bench clean

all: mmdu

mmdu: mmdu.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 $(WARNINGS) $< $(LDFLAGS) $(LDLIBS) -o $@

test: mmdu
	python3 tests/test_mmdu.py ./mmdu

bench: mmdu
	python3 tests/benchmark.py

clean:
	$(RM) mmdu
