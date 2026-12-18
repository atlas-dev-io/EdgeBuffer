all:
	mkdir -p build
	gcc -std=c11 -Wall -Wextra -Werror -Iinclude sender.c src/cache.c -o build/send_debug_test

