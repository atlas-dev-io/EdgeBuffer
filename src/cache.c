#define _POSIX_C_SOURCE 200809L


#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>


#include "../include/cache.h"


#define CACHE_DATA_FILE "queue.dat"
#define CACHE_TMP_FILE      "queue.tmp"
#define CACHE_MAX_RECORD_SIZE (64U * 1024U) /* 单条记录上限 64KB，防坏数据撑爆内存 */
#define CACHE_COPY_CHUNK_SIZE 4096U


/**********************************Internal static helper function**************************************/
static
void
close_write_fd(cache_ctx_t *ctx)
{
  if(ctx -> write_fd >= 0)
  {
    close(ctx -> write_fd);
    ctx -> write_fd = -1;
  }
}


/* 按需打开追加写 fd（幂等） */
static
cache_status_t
ensure_open_append(cache_ctx_t *ctx)
{
  if(ctx -> write_fd >= 0)
  {
    return CACHE_OK;
  }

  int fd = openat(ctx -> dirfd,
                  CACHE_DATA_FILE,
                  O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
                  0644);
  if(fd < 0)
  {
    return CACHE_ERR_IO;
  }

  /* 确保新建文件的目录项落盘 */
  (void)fsync(ctx -> dirfd);
  ctx -> write_fd = fd;
  return CACHE_OK;
}


static
int
write_all(int fd, const void *buf, size_t len)
{
  const uint8_t *p = (const uint8_t *)buf;

  size_t written = 0;

  while(written < len)
  {
    ssize_t n = write(fd, 
                      p + written, 
                      len - written);

    if(n < 0)
    {
      if(errno == EINTR)
      {
        continue;
      }

      return -1;
    }

    written += (size_t)n;
  }

  return 0;
}


/*
 * 精确读取 len 字节：
 *   返回值  1 : 完整读够 len 字节
 *   返回值  0 : 在第 0 字节处遇到干净的 EOF
 *   返回值 -2 : 读了一半遇到 EOF（掉电导致的残帧）
 *   返回值 -1 : 真实 I/O 错误
 */
static
int
read_exact(int fd, void * buf, size_t len)
{
  uint8_t *p = (uint8_t *)buf;
  size_t total = 0;

  while (total < len) 
  {
    ssize_t n = read(fd, 
                     p + total, 
                     len - total);

    if(n < 0)
    {
      if(errno == EINTR)
      {
        continue;
      }

      return -1;
    }

    if(n == 0)
    {
      return (total == 0) ? 0 : -2;
    }
    total += (size_t)n;
  }

  return 1;
}


/*
 * 中途断网时的原子压缩：
 * 把 rfd 中从 offset 开始的未发送数据写入 queue.tmp，落盘后原子替换 queue.dat
 */
static
cache_status_t
compact_from_offset(cache_ctx_t *ctx, int rfd, off_t offset)
{
  if(lseek(rfd, offset, SEEK_SET) < 0)
  {
    return CACHE_ERR_IO;;
  }

  int tfd = openat(ctx -> dirfd,
                   CACHE_TMP_FILE,
                   O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                   0644);
  if(tfd < 0)
  {
    return CACHE_ERR_IO;
  }

  uint8_t chunk[CACHE_COPY_CHUNK_SIZE];

  for(;;)
  {
    ssize_t n = read(rfd, chunk, sizeof(chunk));
    if(n < 0)
    {
      if(errno == EINTR)
      {
        continue;
      }

      close(tfd);
      (void)unlinkat(ctx->dirfd, CACHE_TMP_FILE, 0);
      return CACHE_ERR_IO;
    }

    if(n == 0)
    {
      break;
    }

    if (write_all(tfd, chunk, (size_t)n) < 0)
    {
      close(tfd);
      (void)unlinkat(ctx->dirfd, CACHE_TMP_FILE, 0);
      return CACHE_ERR_IO;
    }
  }

  /* 先刷临时文件数据，再关句柄 */
  if (fsync(tfd) < 0)
  {
    close(tfd);
    (void)unlinkat(ctx->dirfd, CACHE_TMP_FILE, 0);
    return CACHE_ERR_IO;
  }

  if (close(tfd) < 0)
  {
    (void)unlinkat(ctx->dirfd, CACHE_TMP_FILE, 0);
    return CACHE_ERR_IO;
  }

  /*
   * 关键细节：renameat 会替换掉旧 queue.dat 的 inode。
   * 替换前必须关闭 write_fd，否则下次 cache_append 会写进被替换掉的孤儿 inode！
   */
  close_write_fd(ctx);

  if (renameat(ctx->dirfd, CACHE_TMP_FILE, ctx->dirfd, CACHE_DATA_FILE) < 0)
  {
    (void)unlinkat(ctx->dirfd, CACHE_TMP_FILE, 0);
    return CACHE_ERR_IO;
  }

  /* 确保目录项重命名持久化 */
  (void)fsync(ctx->dirfd);
  return CACHE_OK;
}


/************************************Publicly exposed interface*******************************************/
cache_status_t
cache_init(cache_ctx_t *ctx, const char *dir_path)
{
  if(ctx == NULL || dir_path == NULL || dir_path[0] == '\0')
  {
    return CACHE_ERR_INVALID_ARG;
  }

  ctx -> dirfd    = -1;
  //ctx -> read_fd  = -1;
  ctx -> write_fd = -1;
  ctx->has_pending = true; /* 启动时保守假设磁盘可能有上次断电残留的旧缓存 */

  int dirfd = open(dir_path, O_RDONLY | O_DIRECTORY |O_CLOEXEC);

  // mkdir if missing, then retry open
  if(dirfd < 0 && errno == ENOENT)
  {
    if(mkdir(dir_path, 0755) == 0 || errno == EEXIST)
    {
      dirfd = open(dir_path, O_RDONLY | O_DIRECTORY |O_CLOEXEC);
    }

  }

  if(dirfd < 0)
  {
    return CACHE_ERR_IO;
  }

  /* 清理上次意外崩溃可能残留的半成品临时文件（忽略 ENOENT） */
  (void)unlinkat(dirfd, CACHE_TMP_FILE, 0);

  ctx -> dirfd = dirfd;

  return CACHE_OK;
}


void
cache_destroy(cache_ctx_t *ctx)
{
  if(ctx == NULL)
  {
    return;
  }

  close_write_fd(ctx);

  if(ctx -> dirfd >= 0)
  {
    close(ctx -> dirfd);
    ctx -> dirfd = -1;
  }
}


cache_status_t
cache_append(cache_ctx_t *ctx, const void *data, size_t len)
{
  if(ctx == NULL || ctx -> dirfd < 0 || data == NULL ||
                    len == 0 || len > CACHE_MAX_RECORD_SIZE)
  {
    return CACHE_ERR_INVALID_ARG;
  }

  cache_status_t st = ensure_open_append(ctx);
  if(st != CACHE_OK)
  {
    return st;
  }

  /* 帧格式：[4字节长度][原始载荷] */
  uint32_t frame_len = (uint32_t)len;
  if(write_all(ctx -> write_fd, &frame_len, sizeof(frame_len)) < 0 ||
     write_all(ctx -> write_fd, data, len) < 0)
  {
    return CACHE_ERR_IO;
  }
    /*
     * 嵌入式 Flash 寿命权衡：
     * 1Hz 低频强可靠场景可直接 fdatasync(ctx->write_fd)；
     * 高频写入场景可改为每 N 条或每 5 秒刷一次。
     */
    (void)fdatasync(ctx -> write_fd);

    ctx -> has_pending = true;
    return CACHE_OK;
}


cache_status_t
cache_replay(cache_ctx_t *ctx, cache_replay_cb_t cb, void *user_ctx)
{
  if(ctx == NULL || ctx -> dirfd < 0 || cb == NULL)
  {
    return CACHE_ERR_INVALID_ARG;
  }

  /* 快速路径：平时在线无缓存时直接返回，不产生系统调用 */
  if(!ctx -> has_pending)
  {
    return CACHE_EMPTY;
  }

  int rfd = openat(ctx -> dirfd , 
                   CACHE_DATA_FILE, 
                   O_RDONLY | O_CLOEXEC);

  if(rfd < 0)
  {
    if(errno == ENOENT)
    {
      ctx -> has_pending = false;
      return CACHE_EMPTY;
    }

    return CACHE_ERR_IO;
  }

  uint8_t *buf = NULL;
  size_t buf_cap = 0;
  off_t consumed_offset = 0; /* 已成功被回调消费的字节总偏移 */

  for(;;)
  {
    uint32_t rec_len = 0;
    int r = read_exact(rfd, &rec_len, sizeof(rec_len));

    if(r == 0)
    {
      break;/* 干净到达文件尾：所有记录补发完毕 */
    }

    if(r == -2)
    {
      break;/* 尾部半截帧头（掉电残帧）：丢弃残帧，前面的已发完 */
    }

    if(r < 0)
    {
      free(buf);
      close(rfd);
      return CACHE_ERR_IO;
    }

    /* 防御坏文件：长度非法时当作尾部损坏，避免 malloc 爆内存 */
    if(rec_len == 0 || rec_len > CACHE_MAX_RECORD_SIZE)
    {
      break;
    }

    if(rec_len > buf_cap)
    {
      uint8_t *new_buf = (uint8_t *)realloc(buf, rec_len);
      if(new_buf == NULL)
      {
        free(buf);
        close(rfd);
        return CACHE_ERR_NOMEM;
      }

        buf = new_buf;
        buf_cap = rec_len;
    }

     r = read_exact(rfd, buf, rec_len);
    if (r == 0 || r == -2)
    {
      break; /* 头部写了但载荷没写完（掉电残帧）：安全丢弃 */
    }
    
    if (r < 0)
    {
      free(buf);
      close(rfd);
      return CACHE_ERR_IO;
    }

    /* 核心：控制反转，把数据原样递给上层回调 */
    if(cb(buf, rec_len, user_ctx) != 0)
    {
      free(buf);

      /*
       * 只有“前面至少发成功了 1 条”才需要压缩重写；
       * 如果第 1 条就失败（consumed_offset == 0），原文件完好无损，零拷贝直接退！
       */
      if(consumed_offset > 0)
      {
        cache_status_t cst = compact_from_offset(ctx, rfd, consumed_offset);
        close(rfd);

        if (cst != CACHE_OK)
        {
          /* 压缩失败时旧 queue.dat 仍在，宁可下次少量重发也绝不丢数据 */
          return cst;
        }

        return CACHE_ERR_ABORTED;
      }

      close(rfd);
      return CACHE_ERR_ABORTED;
    }

    consumed_offset += (off_t)(sizeof(rec_len) + rec_len);
  }

  free(buf);
  close(rfd);

  /* 全部补发完成：先关 write_fd 防幽灵 inode，再删除缓存文件 */
  close_write_fd(ctx);
  if (unlinkat(ctx->dirfd, CACHE_DATA_FILE, 0) < 0 && errno != ENOENT)
  {
    return CACHE_ERR_IO;
  }
  
  (void)fsync(ctx->dirfd);

  ctx->has_pending = false;
  return CACHE_OK;
}


