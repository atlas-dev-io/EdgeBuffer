# EdgeBuffer Repository Instructions

## Build and run

- This is a C11/POSIX project built with `gcc`. The compiler flags used throughout the repository are `-std=c11 -Wall -Wextra -Werror -Iinclude`.
- Build the sender:
  ```sh
  make
  ```
  The default target creates `build/send_debug_test` from `apps/sender.c` and `src/cache.c`.
- Build the receiver directly (there is no Makefile target for it):
  ```sh
  mkdir -p build
  gcc -std=c11 -Wall -Wextra -Werror -Iinclude apps/receiver.c -o build/recv_test
  ```
- Start the receiver, then the sender:
  ```sh
  ./build/recv_test 8080
  ./build/send_debug_test 127.0.0.1 8080
  ```

## Tests and lint

- Run the cache unit tests with `make test`. This builds `test/unit/test_cache.c` with AddressSanitizer and UndefinedBehaviorSanitizer.
- The cache tests use isolated temporary directories under `/tmp`; do not run tests against the sender's `./edgebuffer_cache`.
- A repository-wide lint target does not exist; use the C11 strict-warning compile command above for each C executable or source file.
- To compile a single source/module for a focused check, use its header include path and the strict flags. For example:
  ```sh
  gcc -std=c11 -Wall -Wextra -Werror -Iinclude -c src/cache.c -o /tmp/cache.o
  ```
- The smoke test is the receiver/sender pair: receiver should accept the sender connection and print complete incoming records.

## Architecture

- `apps/sender.c` is the executable edge application. It generates sensor records, tries a TCP connection, drains the offline cache before sending live data, and appends unsent records to disk.
- `apps/receiver.c` is a minimal TCP listening application. It accepts one IPv4 connection and prints received bytes.
- `src/cache.c` implements the durable offline queue. `include/cache.h` is the public API for initialization, append, replay, and cleanup.
- `src/network.c` and `src/protocol.c` are placeholders for the intended shared network/protocol layers. The sender currently contains its socket and `send_all` implementation directly.
- `docs/1.md` describes the target module split, but it is a design note: the file names and test layout shown there are not all implemented yet.

## Cache and persistence conventions

- The cache stores records in `./edgebuffer_cache/queue.dat` in FIFO order.
- Each record is encoded as a 4-byte native-endian `uint32_t` payload length followed by exactly that many payload bytes. Preserve binary payload behavior: payloads are not guaranteed to be NUL-terminated and must be handled with explicit lengths.
- Append writes are `fdatasync`-flushed. Replay uses `O_RDONLY`, and successful replay progress is compacted through `queue.tmp` plus `renameat` before deleting the original queue.
- `cache_replay` exposes replay via `cache_replay_cb_t`. Returning zero means the record was consumed and replay may continue; returning nonzero means replay is aborted and unsent records must remain intact.
- On replay failure, the sender may not send new live data: it must first preserve FIFO order and finish replaying the old queue.
- Cache corrupt/truncated tails are treated defensively. Invalid lengths and partial record headers/payloads must not cause large allocations or deletion of unconsumed valid prefix data.
- Cache API failures use `cache_status_t`; callers must handle `CACHE_ERR_ABORTED`, `CACHE_ERR_IO`, `CACHE_ERR_NOMEM`, and `CACHE_ERR_INVALID_ARG` rather than treating every replay state as success.

## Code conventions

- Use the existing Linux/POSIX APIs and include the required feature macro when using functions such as `openat`, `fdatasync`, or `unlinkat`.
- Keep public interfaces in `include/*.h` and implementations in `src/*.c`. Match the spaced function-style formatting and `*_ctx_t`/`*_status_t` naming already used in the cache module.
- Close file descriptors and sockets on every error path. Use `EINTR` loops for `read`, `write`, `send`, and related blocking operations.
- Ignore `SIGPIPE` before socket writes and close sockets with the existing context/state pattern.
- Do not add protocol framing assumptions to the cache. The cache is a binary record queue; network framing, ACKs, and CRC behavior belong in protocol/network code when that target design is implemented.
