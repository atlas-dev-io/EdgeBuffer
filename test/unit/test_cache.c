#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cache.h"

#define CACHE_FILE "queue.dat"
#define CACHE_TMP_FILE "queue.tmp"

typedef struct
{
  const void *data;
  size_t len;
} expected_record_t;

typedef struct
{
  const expected_record_t *records;
  size_t record_count;
  size_t fail_index;
  size_t calls;
  bool mismatch;
} replay_expectation_t;

typedef struct
{
  char path[64];
  int inspect_dirfd;
  cache_ctx_t cache;
  bool initialized;
} test_env_t;

#define CHECK_OR_GOTO(condition)                                             \
  do                                                                         \
  {                                                                          \
    if(!(condition))                                                         \
    {                                                                        \
      fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,      \
              #condition);                                                   \
      goto cleanup;                                                          \
    }                                                                        \
  } while(0)

static int
write_all(int fd, const void *data, size_t len)
{
  const uint8_t *bytes = data;
  size_t written = 0;

  while(written < len)
  {
    ssize_t count = write(fd, bytes + written, len - written);
    if(count < 0)
    {
      if(errno == EINTR)
      {
        continue;
      }
      return -1;
    }
    if(count == 0)
    {
      return -1;
    }
    written += (size_t)count;
  }

  return 0;
}

static int
read_exact(int fd, void *data, size_t len)
{
  uint8_t *bytes = data;
  size_t total = 0;

  while(total < len)
  {
    ssize_t count = read(fd, bytes + total, len - total);
    if(count < 0)
    {
      if(errno == EINTR)
      {
        continue;
      }
      return -1;
    }
    if(count == 0)
    {
      return -1;
    }
    total += (size_t)count;
  }

  return 0;
}

static int
env_open(test_env_t *env)
{
  static const char dir_template[] = "/tmp/edgebuffer-unit-XXXXXX";

  if(env == NULL)
  {
    return -1;
  }

  _Static_assert(sizeof(dir_template) <= sizeof(env->path),
                 "test_env_t.path is too small for mkdtemp template");

  memset(env, 0, sizeof(*env));
  env->inspect_dirfd = -1;
  memcpy(env->path, dir_template, sizeof(dir_template));

  if(mkdtemp(env->path) == NULL)
  {
    perror("mkdtemp");
    env->path[0] = '\0';
    return -1;
  }

  env->inspect_dirfd = open(env->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if(env->inspect_dirfd < 0)
  {
    perror("open test directory");
    return -1;
  }

  if(cache_init(&env->cache, env->path) != CACHE_OK)
  {
    fprintf(stderr, "cache_init failed for %s\n", env->path);
    return -1;
  }

  env->initialized = true;
  return 0;
}


/* 模拟进程崩溃重启：销毁当前上下文、清空内存状态，再用同一目录重新初始化 */
static int
env_reopen_cache(test_env_t *env)
{
  if(env->initialized)
  {
    cache_destroy(&env->cache);
    env->initialized = false;
  }

  memset(&env->cache, 0, sizeof(env->cache));
  if(cache_init(&env->cache, env->path) != CACHE_OK)
  {
    fprintf(stderr, "cache_init (cold start) failed for %s\n", env->path);
    return -1;
  }

  env->initialized = true;
  return 0;
}

static int
env_cleanup(test_env_t *env)
{
  int result = 0;

  if(env->initialized)
  {
    cache_destroy(&env->cache);
    env->initialized = false;
  }

  if(env->inspect_dirfd >= 0)
  {
    if(unlinkat(env->inspect_dirfd, CACHE_FILE, 0) < 0 && errno != ENOENT)
    {
      perror("unlinkat queue.dat");
      result = -1;
    }
    if(unlinkat(env->inspect_dirfd, CACHE_TMP_FILE, 0) < 0 && errno != ENOENT)
    {
      perror("unlinkat queue.tmp");
      result = -1;
    }
    if(close(env->inspect_dirfd) < 0)
    {
      perror("close inspect_dirfd");
      result = -1;
    }
    env->inspect_dirfd = -1;
  }

  if(env->path[0] != '\0')
  {
    if(rmdir(env->path) < 0 && errno != ENOENT)
    {
      perror("rmdir test directory");
      result = -1;
    }
    env->path[0] = '\0';
  }

  return result;
}

static int
replay_callback(const void *data, size_t len, void *user_ctx)
{
  replay_expectation_t *expectation = user_ctx;
  size_t index = expectation->calls++;

  if(index >= expectation->record_count ||
     expectation->records[index].len != len ||
     memcmp(expectation->records[index].data, data, len) != 0)
  {
    expectation->mismatch = true;
    return -1;
  }

  if(index == expectation->fail_index)
  {
    return -1;
  }

  return 0;
}

static int
file_exists_at(int dirfd, const char *name, bool *exists)
{
  struct stat st;

  if(fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0)
  {
    *exists = true;
    return 0;
  }
  if(errno == ENOENT)
  {
    *exists = false;
    return 0;
  }

  return -1;
}

static int
check_file_state(int dirfd, bool queue_expected, bool temp_expected)
{
  bool queue_exists;
  bool temp_exists;

  if(file_exists_at(dirfd, CACHE_FILE, &queue_exists) < 0 ||
     file_exists_at(dirfd, CACHE_TMP_FILE, &temp_exists) < 0)
  {
    perror("fstatat");
    return -1;
  }
  if(queue_exists != queue_expected || temp_exists != temp_expected)
  {
    fprintf(stderr,
            "unexpected cache files: queue.dat=%d (expected %d), "
            "queue.tmp=%d (expected %d)\n",
            queue_exists, queue_expected, temp_exists, temp_expected);
    return -1;
  }

  return 0;
}

static int
verify_queue_records(int dirfd, const expected_record_t *records, size_t count)
{
  int fd = openat(dirfd, CACHE_FILE, O_RDONLY | O_CLOEXEC);
  if(fd < 0)
  {
    perror("openat queue.dat");
    return -1;
  }

  int result = 0;
  for(size_t i = 0; i < count; ++i)
  {
    uint32_t len;
    if(read_exact(fd, &len, sizeof(len)) < 0 || len != records[i].len)
    {
      fprintf(stderr, "queue.dat record %zu has an unexpected length\n", i);
      result = -1;
      break;
    }

    uint8_t *payload = malloc(len);
    if(payload == NULL)
    {
      perror("malloc");
      result = -1;
      break;
    }
    if(read_exact(fd, payload, len) < 0 ||
       memcmp(payload, records[i].data, len) != 0)
    {
      fprintf(stderr, "queue.dat record %zu has unexpected payload\n", i);
      result = -1;
      free(payload);
      break;
    }
    free(payload);
  }

  if(result == 0)
  {
    uint8_t extra;
    ssize_t count_read;
    do
    {
      count_read = read(fd, &extra, sizeof(extra));
    } while(count_read < 0 && errno == EINTR);
    if(count_read != 0)
    {
      fprintf(stderr, "queue.dat contains unexpected trailing data\n");
      result = -1;
    }
  }

  if(close(fd) < 0)
  {
    perror("close queue.dat");
    result = -1;
  }
  return result;
}

static int
append_raw_bytes(int dirfd, const void *data, size_t len)
{
  int fd = openat(dirfd, CACHE_FILE,
                  O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if(fd < 0)
  {
    perror("openat append raw bytes");
    return -1;
  }

  int result = write_all(fd, data, len);
  if(result < 0)
  {
    perror("write raw bytes");
  }
  if(close(fd) < 0)
  {
    perror("close raw bytes");
    result = -1;
  }
  return result;
}

/* 在已有 env 上执行一轮完整的“写入4条 -> 指定位置失败并压缩 -> 追加第5条 -> 全部清空” */
static int
run_compaction_step(test_env_t *env, size_t fail_index)
{
  static const char first[] = "record-1";
  static const char second[] = "record-2";
  static const char third[] = "record-3";
  static const char fourth[] = "record-4";
  static const char fifth[] = "record-5";
  const expected_record_t all_records[] = {
    {first, sizeof(first) - 1},
    {second, sizeof(second) - 1},
    {third, sizeof(third) - 1},
    {fourth, sizeof(fourth) - 1},
    {fifth, sizeof(fifth) - 1}
  };
  int result = -1;

  CHECK_OR_GOTO(fail_index < 4);

  for(size_t i = 0; i < 4; ++i)
  {
    CHECK_OR_GOTO(cache_append(&env->cache,
                               all_records[i].data,
                               all_records[i].len) == CACHE_OK);
  }

  replay_expectation_t failing = {
    .records = all_records,
    .record_count = 4,
    .fail_index = fail_index,
    .calls = 0,
    .mismatch = false
  };
  CHECK_OR_GOTO(cache_replay(&env->cache, replay_callback, &failing) ==
                CACHE_ERR_ABORTED);
  CHECK_OR_GOTO(!failing.mismatch && failing.calls == fail_index + 1);
  CHECK_OR_GOTO(check_file_state(env->inspect_dirfd, true, false) == 0);
  CHECK_OR_GOTO(verify_queue_records(env->inspect_dirfd,
                                     &all_records[fail_index],
                                     4 - fail_index) == 0);

  CHECK_OR_GOTO(cache_append(&env->cache,
                             all_records[4].data,
                             all_records[4].len) == CACHE_OK);

  replay_expectation_t successful = {
    .records = &all_records[fail_index],
    .record_count = 5 - fail_index,
    .fail_index = SIZE_MAX,
    .calls = 0,
    .mismatch = false
  };
  CHECK_OR_GOTO(cache_replay(&env->cache, replay_callback, &successful) ==
                CACHE_OK);
  CHECK_OR_GOTO(!successful.mismatch &&
                successful.calls == successful.record_count);
  CHECK_OR_GOTO(check_file_state(env->inspect_dirfd, false, false) == 0);
  CHECK_OR_GOTO(cache_replay(&env->cache, replay_callback, &successful) ==
                CACHE_EMPTY);

  result = 0;

cleanup:
  return result;
}

static int
test_compaction_boundaries(void)
{
  static const size_t fail_indices[] = {0, 2, 3};

  for(size_t i = 0; i < sizeof(fail_indices) / sizeof(fail_indices[0]); ++i)
  {
    test_env_t env = {.inspect_dirfd = -1};
    int result = -1;

    CHECK_OR_GOTO(env_open(&env) == 0);
    CHECK_OR_GOTO(run_compaction_step(&env, fail_indices[i]) == 0);
    result = 0;

  cleanup:
    if(result < 0)
    {
      fprintf(stderr, "compaction boundary failed at fail_index=%zu\n",
              fail_indices[i]);
    }
    if(env_cleanup(&env) < 0)
    {
      result = -1;
    }
    if(result < 0)
    {
      return -1;
    }
  }

  return 0;
}

/* 场景 A：正常写入后进程重启，新实例接管并完整回放 */
static int
test_cold_start_normal(void)
{
  static const char r1[] = "cold-start-1";
  static const char r2[] = "cold-start-2";
  const expected_record_t normal_records[] = {
    {r1, sizeof(r1) - 1},
    {r2, sizeof(r2) - 1}
  };
  test_env_t env = {.inspect_dirfd = -1};
  int result = -1;

  CHECK_OR_GOTO(env_open(&env) == 0);
  CHECK_OR_GOTO(cache_append(&env.cache, r1, sizeof(r1) - 1) == CACHE_OK);
  CHECK_OR_GOTO(cache_append(&env.cache, r2, sizeof(r2) - 1) == CACHE_OK);
  CHECK_OR_GOTO(env_reopen_cache(&env) == 0);

  replay_expectation_t expected = {
    .records = normal_records,
    .record_count = 2,
    .fail_index = SIZE_MAX,
    .calls = 0,
    .mismatch = false
  };
  CHECK_OR_GOTO(cache_replay(&env.cache, replay_callback, &expected) ==
                CACHE_OK);
  CHECK_OR_GOTO(!expected.mismatch && expected.calls == 2);
  CHECK_OR_GOTO(check_file_state(env.inspect_dirfd, false, false) == 0);
  CHECK_OR_GOTO(cache_replay(&env.cache, replay_callback, &expected) ==
                CACHE_EMPTY);
  result = 0;

cleanup:
  if(result < 0)
  {
    fprintf(stderr, "cold-start normal recovery failed\n");
  }
  if(env_cleanup(&env) < 0)
  {
    result = -1;
  }
  return result;
}

/* 场景 B：写入有效帧 + 掉电残帧后重启，新实例回放有效帧并清理残帧 */
static int
test_cold_start_corrupt_tail(void)
{
  static const char r1[] = "cold-start-1";
  const expected_record_t partial_records[] = {
    {r1, sizeof(r1) - 1}
  };
  const uint8_t truncated_tail[] = {0x40, 0x00, 0x00, 0x00, 0xDE, 0xAD};
  test_env_t env = {.inspect_dirfd = -1};
  int result = -1;

  CHECK_OR_GOTO(env_open(&env) == 0);
  CHECK_OR_GOTO(cache_append(&env.cache, r1, sizeof(r1) - 1) == CACHE_OK);
  CHECK_OR_GOTO(append_raw_bytes(env.inspect_dirfd,
                                 truncated_tail,
                                 sizeof(truncated_tail)) == 0);
  CHECK_OR_GOTO(env_reopen_cache(&env) == 0);

  replay_expectation_t expected = {
    .records = partial_records,
    .record_count = 1,
    .fail_index = SIZE_MAX,
    .calls = 0,
    .mismatch = false
  };
  CHECK_OR_GOTO(cache_replay(&env.cache, replay_callback, &expected) ==
                CACHE_OK);
  CHECK_OR_GOTO(!expected.mismatch && expected.calls == 1);
  CHECK_OR_GOTO(check_file_state(env.inspect_dirfd, false, false) == 0);
  CHECK_OR_GOTO(cache_replay(&env.cache, replay_callback, &expected) ==
                CACHE_EMPTY);
  result = 0;

cleanup:
  if(result < 0)
  {
    fprintf(stderr, "cold-start corrupt-tail recovery failed\n");
  }
  if(env_cleanup(&env) < 0)
  {
    result = -1;
  }
  return result;
}

static int
test_cold_start_recovery(void)
{
  if(test_cold_start_normal() < 0)
  {
    return -1;
  }
  if(test_cold_start_corrupt_tail() < 0)
  {
    return -1;
  }
  return 0;
}

static int
test_corrupt_tail(const void *tail, size_t tail_len, const char *description)
{
  static const char valid[] = "valid-record";
  const expected_record_t expected[] = {
    {valid, sizeof(valid) - 1}
  };
  test_env_t env = {.inspect_dirfd = -1};
  int result = -1;

  CHECK_OR_GOTO(env_open(&env) == 0);
  CHECK_OR_GOTO(cache_append(&env.cache, valid, sizeof(valid) - 1) ==
                CACHE_OK);
  CHECK_OR_GOTO(append_raw_bytes(env.inspect_dirfd, tail, tail_len) == 0);

  replay_expectation_t successful = {
    .records = expected,
    .record_count = sizeof(expected) / sizeof(expected[0]),
    .fail_index = SIZE_MAX,
    .calls = 0,
    .mismatch = false
  };
  CHECK_OR_GOTO(cache_replay(&env.cache, replay_callback, &successful) ==
                CACHE_OK);
  CHECK_OR_GOTO(!successful.mismatch && successful.calls == 1);
  CHECK_OR_GOTO(check_file_state(env.inspect_dirfd, false, false) == 0);

  result = 0;

cleanup:
  if(result < 0)
  {
    fprintf(stderr, "corrupt-tail case failed: %s\n", description);
  }
  if(env_cleanup(&env) < 0)
  {
    result = -1;
  }
  return result;
}

static int
test_corrupt_only_file(const void *raw, size_t raw_len, const char *description)
{
  test_env_t env = {.inspect_dirfd = -1};
  int result = -1;

  CHECK_OR_GOTO(env_open(&env) == 0);
  CHECK_OR_GOTO(append_raw_bytes(env.inspect_dirfd, raw, raw_len) == 0);

  replay_expectation_t empty = {
    .records = NULL,
    .record_count = 0,
    .fail_index = SIZE_MAX,
    .calls = 0,
    .mismatch = false
  };
  cache_status_t rc = cache_replay(&env.cache, replay_callback, &empty);
  CHECK_OR_GOTO(rc == CACHE_OK || rc == CACHE_EMPTY);
  CHECK_OR_GOTO(!empty.mismatch && empty.calls == 0);
  CHECK_OR_GOTO(check_file_state(env.inspect_dirfd, false, false) == 0);
  CHECK_OR_GOTO(cache_replay(&env.cache, replay_callback, &empty) ==
                CACHE_EMPTY);

  result = 0;

cleanup:
  if(result < 0)
  {
    fprintf(stderr, "corrupt-only file case failed: %s\n", description);
  }
  if(env_cleanup(&env) < 0)
  {
    result = -1;
  }
  return result;
}

static int
count_open_fds(size_t *count)
{
  DIR *dir = opendir("/proc/self/fd");
  if(dir == NULL)
  {
    perror("opendir /proc/self/fd");
    return -1;
  }

  size_t total = 0;
  struct dirent *entry;
  errno = 0;
  while((entry = readdir(dir)) != NULL)
  {
    if(strcmp(entry->d_name, ".") != 0 &&
       strcmp(entry->d_name, "..") != 0)
    {
      ++total;
    }
  }
  if(errno != 0)
  {
    perror("readdir /proc/self/fd");
    (void)closedir(dir);
    return -1;
  }
  if(closedir(dir) < 0)
  {
    perror("closedir /proc/self/fd");
    return -1;
  }

  *count = total;
  return 0;
}

/* 1. 单实例常驻压测：模拟 7x24 运行，不 destroy 连续触发 50 轮压缩与清空 */
static int
test_fd_single_instance(size_t baseline)
{
  test_env_t env = {.inspect_dirfd = -1};
  size_t instance_baseline = 0;
  int result = -1;

  CHECK_OR_GOTO(env_open(&env) == 0);
  CHECK_OR_GOTO(count_open_fds(&instance_baseline) == 0);

  for(size_t i = 0; i < 50; ++i)
  {
    size_t current = 0;
    CHECK_OR_GOTO(run_compaction_step(&env, i % 4) == 0);
    CHECK_OR_GOTO(count_open_fds(&current) == 0);
    if(current != instance_baseline)
    {
      fprintf(stderr,
              "single-instance FD leak at cycle %zu: %zu -> %zu\n",
              i, instance_baseline, current);
      goto cleanup;
    }
  }

  result = 0;

cleanup:
  if(env_cleanup(&env) < 0)
  {
    result = -1;
  }
  if(result < 0)
  {
    return -1;
  }

  size_t after_destroy = 0;
  if(count_open_fds(&after_destroy) < 0 || after_destroy != baseline)
  {
    fprintf(stderr,
            "FD leak after single-instance destroy: %zu -> %zu\n",
            baseline, after_destroy);
    return -1;
  }

  return 0;
}

/* 2. 单轮启停生命周期检查：验证 init/destroy 无句柄残留 */
static int
test_fd_lifecycle_cycle(size_t baseline, size_t cycle_index)
{
  test_env_t env = {.inspect_dirfd = -1};
  int result = -1;
  size_t current = 0;

  CHECK_OR_GOTO(env_open(&env) == 0);
  CHECK_OR_GOTO(run_compaction_step(&env, 2) == 0);
  result = 0;

cleanup:
  if(env_cleanup(&env) < 0)
  {
    result = -1;
  }
  if(result < 0)
  {
    fprintf(stderr, "lifecycle cycle %zu failed\n", cycle_index);
    return -1;
  }
  if(count_open_fds(&current) < 0 || current != baseline)
  {
    fprintf(stderr, "lifecycle FD leak at cycle %zu: %zu -> %zu\n",
            cycle_index, baseline, current);
    return -1;
  }

  return 0;
}

static int
test_fd_stability(void)
{
  size_t baseline = 0;
  if(count_open_fds(&baseline) < 0)
  {
    return -1;
  }

  if(test_fd_single_instance(baseline) < 0)
  {
    return -1;
  }

  for(size_t i = 0; i < 20; ++i)
  {
    if(test_fd_lifecycle_cycle(baseline, i) < 0)
    {
      return -1;
    }
  }

  return 0;
}

int
main(void)
{
  const uint8_t partial_header[] = {0x32, 0x00};
  const uint8_t truncated_payload_bytes[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  uint8_t truncated_payload[sizeof(uint32_t) +
                            sizeof(truncated_payload_bytes)];
  uint32_t truncated_payload_length = 50;

  const uint32_t zero_length = 0;
  uint8_t zero_with_garbage[sizeof(uint32_t) + 8];

  const uint32_t oversized_length = UINT32_MAX;
  uint8_t oversized_with_payload[sizeof(uint32_t) + 16];

  memcpy(truncated_payload, &truncated_payload_length,
         sizeof(truncated_payload_length));
  memcpy(truncated_payload + sizeof(truncated_payload_length),
         truncated_payload_bytes, sizeof(truncated_payload_bytes));

  memcpy(zero_with_garbage, &zero_length, sizeof(zero_length));
  memset(zero_with_garbage + sizeof(zero_length), 0x55, 8);

  memcpy(oversized_with_payload, &oversized_length, sizeof(oversized_length));
  memset(oversized_with_payload + sizeof(oversized_length), 0xAA, 16);

  if(test_compaction_boundaries() < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_cold_start_recovery() < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_corrupt_tail(partial_header, sizeof(partial_header),
                       "partial length header") < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_corrupt_tail(truncated_payload, sizeof(truncated_payload),
                       "truncated payload") < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_corrupt_tail(&zero_length, sizeof(zero_length),
                       "zero length header") < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_corrupt_tail(zero_with_garbage, sizeof(zero_with_garbage),
                       "zero length header with trailing garbage") < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_corrupt_tail(oversized_with_payload, sizeof(oversized_with_payload),
                       "oversized length header with trailing bytes") < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_corrupt_only_file(partial_header, sizeof(partial_header),
                            "corrupt-only partial header") < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_corrupt_only_file(&zero_length, sizeof(zero_length),
                            "corrupt-only zero length header") < 0)
  {
    return EXIT_FAILURE;
  }
  if(test_fd_stability() < 0)
  {
    return EXIT_FAILURE;
  }

  puts("cache unit tests passed");
  return EXIT_SUCCESS;
}
