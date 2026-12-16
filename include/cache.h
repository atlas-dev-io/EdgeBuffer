#ifndef EDGEBUFFER_CACHE_H
#define EDGEBUFFER_CACHE_H


#include <stddef.h>
#include <stdbool.h>


/*
 * 补发回调函数类型：
 *   data     - 单条原始数据载荷（注意：不保证以 '\0' 结尾）
 *   len      - 载荷字节长度
 *   user_ctx - 调用方传入的不透明上下文，cache 模块绝不拆包偷看
 *
 * 约定返回值：
 *   0   - 调用方已成功消费（发送成功），继续喂下一条
 *   非0 - 调用方发送失败，立刻中止补发；当前这条及后续未发数据全部安全保留
 */
typedef int (*cache_replay_cb_t) (const void *data, size_t len, void *user_ctx) ;


typedef struct
{
  int dirfd;
  //int read_fd;
  int write_fd;
  bool has_pending; /* 快速提示位：避免无离线数据时每秒产生无意义 openat */
}cache_ctx_t;

typedef enum
{
  /********************** Normal state *********************/
  CACHE_OK              =  0, /* Operation successful */
  CACHE_EMPTY           =  1, /* No pending data */

  /********************** Error state **********************/
  CACHE_ERR_INVALID_ARG = -1, /* Invalid arguments */
  CACHE_ERR_IO          = -2, /* Local file or I/O failure */
  CACHE_ERR_ABORTED     = -3, /* Replay aborted by callback */
  CACHE_ERR_NOMEM       = -4, /* Memory allocation failed */
}cache_status_t;

cache_status_t  cache_init(cache_ctx_t *ctx, const char *dirfd);
void            cache_destroy(cache_ctx_t *ctx);

/*************************Business Interface*******************/
cache_status_t  cache_append(cache_ctx_t *ctx, const void *data, size_t len);
cache_status_t  cache_replay(cache_ctx_t *ctx, cache_replay_cb_t cb, void *user_ctx);

#endif /* EDGEBUFFER_CACHE_H */
