CC     := gcc
CFLAGS := -std=c11 -Wall -Wextra -Werror -Iinclude
SAN    := -fsanitize=address,undefined -g -O1 -fno-omit-frame-pointer
HDRS   := $(wildcard include/*.h)

.PHONY: all test clean

all: build/sender build/receiver

build:
	mkdir -p build

build/sender: apps/sender.c src/cache.c src/network.c $(HDRS) | build
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@

build/receiver: apps/receiver.c src/network.c $(HDRS) | build
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@

build/test_cache: test/unit/test_cache.c src/cache.c $(HDRS) | build
	$(CC) $(CFLAGS) $(SAN) $(filter %.c,$^) -o $@

test: build/test_cache
	./build/test_cache

clean:
	rm -rf build

