#define _POSIX_C_SOURCE 200809L


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


#include "cache.h"


#define CACHE_DIR_PATH "./edgebuffer_cache"
#define MSG_UNSEND 0
#define MSG_SEND_SUCCESS 1

static volatile sig_atomic_t g_running = 1;


/* 传给回调的上下文结构体：以后想加超时、统计计数、TLS句柄，全塞这里就行 */
typedef struct
{
  int sockfd;
}net_ctx_t;


static
void
handle_stop_signal(int sig)
{
  (void)sig;
  g_running = 0;
}

static
void
net_close(net_ctx_t *net)
{
  if(net -> sockfd >= 0)
  {
    close(net -> sockfd);
    net -> sockfd = -1;
  }
}


/* 生产级 TCP 发送：循环处理短写与 EINTR */
static
int
send_all(int sockfd, const void *buf, size_t len)
{
  const uint8_t *p = (const uint8_t *)buf;
  size_t sent = 0;

  while(sent < len)
  {
    ssize_t n = send(sockfd, 
                     p + sent, 
                     len - sent, 
                     0);
    if(n < 0)
    {
      if (errno == EINTR)
      {
        continue;
      }
      return -1;
    }

    if(n == 0)
    {
      return -1;
    }
    sent += (size_t)n;
  }
  return 0;
}


static
int
net_try_connect(net_ctx_t *net,
                const struct sockaddr_in *dest_addr)
{
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if(fd < 0)
  {
    perror("[NET] socket failed");
    return -1;
  }

  if(connect(fd, 
             (const struct sockaddr *)dest_addr, 
             sizeof(*dest_addr)) != 0)
  {
    perror("[NET] connect failed");
    close(fd);
    return -1;
  }

  net->sockfd = fd;
  printf("[NET] connected to server\n");
  return 0;
}


/*
 * 注入给 cache_replay 的回调函数：
 * cache.c 负责读出一条 (data, len)，然后在这里反调我们的发送逻辑
 */
static
int
tcp_replay_cb(const void *data, size_t len, void *user_ctx)
{
  net_ctx_t *net = (net_ctx_t *)user_ctx;

  if(net == NULL || net -> sockfd < 0)
  {
    return -1;
  }

  if(send_all(net -> sockfd, data, len) != 0)
  {
    perror("[REPLAY] send failed, aborting replay");
    net_close(net);
    return -1; /* 返回非 0：通知 cache_replay 立刻停手并保留本条及剩余数据 */
  }

  /* data 不保证以 '\0' 结尾，必须用 %.*s 按长度打印 */
  printf("[REPLAY] %.*s", (int)len, (const char *)data);
  return 0; /* 返回 0：通知 cache_replay 继续喂下一条 */
}


int
main(int argc, char *argv[])
{
  // Check the number of parameters
  if (argc != 3)
  {
    fprintf(stderr,
            "Usage: %s <server_ip> <server_port>\n",
            argv[0]);
    return EXIT_FAILURE;
  }


  /* 屏蔽 SIGPIPE，并注册 SIGINT/SIGTERM 以便优雅关闭句柄 */
  struct sigaction sa_ign;
  memset(&sa_ign, 0, sizeof(sa_ign));
  sa_ign.sa_handler = SIG_IGN;
  if(sigaction(SIGPIPE, &sa_ign, NULL) != 0)
  {
    perror("sigaction SIGPIPE");
    return EXIT_FAILURE;
  }

  struct sigaction sa_stop;
  memset(&sa_stop, 0, sizeof(sa_stop));
  sa_stop.sa_handler = handle_stop_signal;
  sigaction(SIGINT, &sa_stop, NULL);
  sigaction(SIGTERM, &sa_stop, NULL);

  
  /* 解析服务端地址 */
  struct sockaddr_in dest_addr;
  memset(&dest_addr, 0, sizeof(dest_addr));

  dest_addr.sin_family = AF_INET;
  if(inet_pton(AF_INET, argv[1], &dest_addr.sin_addr) != 1)
  {
    fprintf(stderr, "Invalid IP address: %s\n", argv[1]);
    return EXIT_FAILURE;
  }

  int port = atoi(argv[2]);
  if(port <= 0 || port > 65535)
  {
    fprintf(stderr, "Invalid port: %s\n", argv[2]);
    return EXIT_FAILURE;
  }

  dest_addr.sin_port = htons((uint16_t)port);

  /* 初始化离线缓存：失败时降级运行，不杀掉主采集进程 */
  cache_ctx_t cache;
  bool cache_enabled = true;
  if(cache_init(&cache, CACHE_DIR_PATH) != CACHE_OK)
  {
    fprintf(stderr,
            "[WARN] cache_init(%s) failed: %s. Running without offline cache.\n",
            CACHE_DIR_PATH,
            strerror(errno));

    cache_enabled = false;
  }

  net_ctx_t net = {.sockfd = -1};

	char buf[128] = {0};

  // Simulated data
  int msg_id = 0;

  while(g_running)
	{
    memset(buf, 0, sizeof(buf));
   
    int n = snprintf(buf, 
                     sizeof(buf),
                     "sensor_data, id = %d\n",
                     msg_id++);

    if(n <= 0 || (size_t)n >= sizeof(buf))
    {
      continue;
    }

    size_t buf_len = (size_t)n;
    int send_ok = MSG_UNSEND;


    /* 步骤 A：断线则尝试重连 */
    if(net.sockfd < 0)
    {
      (void)net_try_connect(&net, &dest_addr);
    }

    /* 默认放行；如果开了缓存，必须经过步骤 B 验收通过才能保持 true */
    bool can_send_live = true;

    /* 步骤 B：只要连上了，必须先按 FIFO 顺序补发旧缓存 */
    if(net.sockfd >= 0 && cache_enabled)
    {
      cache_status_t rst = cache_replay(&cache,
                                        tcp_replay_cb,
                                        &net);
      if(rst == CACHE_OK)
      {
        printf("[CACHE] all offline records replayed and cleared\n");
      }
      else if(rst == CACHE_EMPTY)
      {
        //printf("[CACHE] No data to process\n");
      }
      else if(rst == CACHE_ERR_ABORTED)
      {
        can_send_live = false;
        /* 若 rst == CACHE_ERR_ABORTED，tcp_replay_cb 已经把 net.sockfd 置 -1 了 */

      }
      else
      {
        /* 只要没彻底清空（不管是 ABORTED、IO 还是 NOMEM），一律禁止新数据插队 */
        can_send_live = false;

        fprintf(stderr,
                "[WARN] cache_replay error (%d): %s\n",
                rst,
                strerror(errno));
      }
    }


    /* 步骤 C：只有连接健康 且 旧缓存已彻底清空（或未启用缓存），才直发新数据 */
    if(net.sockfd >= 0 && can_send_live)
    {
      if(send_all(net.sockfd, buf, buf_len) == 0)
      {
        send_ok = MSG_SEND_SUCCESS;
        printf("[SENT] %s", buf);
      }
      else
      {
        perror("[NET] send failed");
        net_close(&net);
      }
    }

    /* 步骤 D：发送未成功（离线或刚断线），追加落盘 */
    if(send_ok == MSG_UNSEND)
    {
      if(cache_enabled)
      {
        if (cache_append(&cache,
                         buf,
                         buf_len) == CACHE_OK)
        {
          printf("[CACHE] saved: %s", buf);
        }
        else
        {
          fprintf(stderr,
                  "[ERR] cache_append failed: %s (data dropped)\n",
                  strerror(errno));
        }
      }
      else
      {
        fprintf(stderr, "[DROP] %s", buf);
      }
    }


    sleep(1);
  }

  printf("\n[MAIN] shutting down cleanly...\n");
  
  net_close(&net);
  if(cache_enabled)
  {
    cache_destroy(&cache);
  }

  return EXIT_SUCCESS;
}
