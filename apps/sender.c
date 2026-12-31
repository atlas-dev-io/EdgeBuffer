#define _POSIX_C_SOURCE 200809L


#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#include "cache.h"
#include "network.h"



/*
 * 边缘节点运行参数
 */
#define CACHE_DIR_PATH "./edgebuffer_cache"
#define CONNECT_TIMEOUT_MS    3000U  /* 非阻塞建连超时 3 秒，防拔网线卡死 127 秒 */
#define SND_TIMEOUT_MS        5000U  /* 发送超时 5 秒，防发送缓冲满后永久挂死 */
#define RCV_TIMEOUT_MS        5000U  /* 为 V2 协议等待服务端 ACK 预留读超时 */
#define SAMPLE_INTERVAL_SEC   1U     /* 模拟采样周期：1 秒/条 */

#define MSG_UNSEND 0
#define MSG_SEND_SUCCESS 1

static volatile sig_atomic_t g_running = 1;



static
void
handle_stop_signal(int sig)
{
  (void)sig;
  g_running = 0;
}

static bool
parse_port(const char *str, uint16_t *out_port)
{
  if (str == NULL || *str == '\0')
  {
    return false;
  }

  errno = 0;
  char *endptr = NULL;
  long val = strtol(str, &endptr, 10);

  if (errno != 0 || endptr == str || *endptr != '\0')
  {
    return false;
  }

  if (val < 1 || val > 65535)
  {
    return false;
  }

  *out_port = (uint16_t)val;
  return true;
}

static bool
setup_signals(void)
{
  struct sigaction sa_ign;
  memset(&sa_ign, 0, sizeof(sa_ign));
  sa_ign.sa_handler = SIG_IGN;
  if (sigaction(SIGPIPE, &sa_ign, NULL) != 0)
  {
    perror("[SYS] sigaction SIGPIPE failed");
    return false;
  }

  struct sigaction sa_stop;
  memset(&sa_stop, 0, sizeof(sa_stop));
  sa_stop.sa_handler = handle_stop_signal;
  sa_stop.sa_flags = 0; /* 禁用 SA_RESTART，保证 Ctrl+C 立刻唤醒 poll/send/sleep */

  if (sigaction(SIGINT, &sa_stop, NULL) != 0 ||
      sigaction(SIGTERM, &sa_stop, NULL) != 0)
  {
    perror("[SYS] sigaction SIGINT/SIGTERM failed");
    return false;
  }

  return true;
}


/*
 * 注入给 cache_replay 的北向补发回调（控制反转粘合层）：
 * cache.c 与 network.c 互相完全不可见，由这里把两者桥接起来。
 *
 * 严格遵守 network.h 硬契约：
 *   net_send_all 返回任何非 NET_OK（含超时/信号打断）都可能造成半包污染，
 *   必须立刻 net_conn_close(conn) 销毁连接，再返回 -1 通知 cache_replay 保留未发记录。
 */
static int
tcp_replay_cb(const void *data, size_t len, void *user_ctx)
{
  net_conn_t *conn = (net_conn_t *)user_ctx;

  if (!net_conn_is_open(conn))
  {
    return -1;
  }

  net_status_t st = net_send_all(conn, data, len);
  if (st != NET_OK)
  {
    fprintf(stderr,
            "[REPLAY] send failed (%s): %s, closing connection and aborting replay\n",
            net_status_str(st),
            strerror(errno));
    net_conn_close(conn);
    return -1;
  }

  /* data 为原始字节载荷，不保证以 '\0' 结尾，必须按长度打印 */
  printf("[REPLAY] %.*s", (int)len, (const char *)data);
  fflush(stdout);
  return 0;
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

  const char *server_ip = argv[1];
  uint16_t port = 0;
  if (!parse_port(argv[2], &port))
  {
    fprintf(stderr,
            "[ERR] Invalid port: %s (expected 1..65535)\n",
            argv[2]);
    return EXIT_FAILURE;
  }

  if (!setup_signals())
  {
    return EXIT_FAILURE;
  }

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

  net_conn_t conn =NET_CONN_INIT;
	char buf[128] = {0};
  // Simulated data
  int msg_id = 0;
  int exit_code = EXIT_SUCCESS;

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
    int send_ok = false;


    /* 步骤 A：断线则发起带超时的非阻塞重连 */
    if(!net_conn_is_open(&conn))
    {
      net_status_t cst = net_connect(&conn,
                                   conn.peer_ip,
                                   conn.peer_port,
                                   CONNECT_TIMEOUT_MS);
      if(cst == NET_OK)
      {
        printf("[NET] connected to %s:%u\n",
               conn.peer_ip,
               (unsigned int)conn.peer_port);

        /* 建连成功后立刻挂载收发超时护盾 */
        if(net_conn_set_timeout(&conn,
                                RCV_TIMEOUT_MS,
                                SND_TIMEOUT_MS) != NET_OK)
        {
          fprintf(stderr,
                  "[WARN] net_conn_set_timeout failed: %s\n",
                  strerror(errno));
        }
      }
      else if(cst == NET_ERR_INVAL)
      {
        /*
         * 端口已提前校验，此处返回 NET_ERR_INVAL 必然是命令行传入了非法 IP。
         * 直接快速失败退出，不将本条无效启动数据写入离线缓存。
         */
        fprintf(stderr,
                "[ERR] Invalid server IP address: %s\n",
                server_ip);
        exit_code = EXIT_FAILURE;
        break;
      }
      else if(cst == NET_ERR_INTR)
      {
        fprintf(stderr,
                "[MAIN] connect interrupted by signal\n");
      }
      else
      {
        /* NET_ERR_TIMEOUT（如拔网线 3 秒超时）或 NET_ERR_SYS（如服务端未启动 ECONNREFUSED） */
        fprintf(stderr,
                "[WARN] connect to %s:%u failed (%s): %s\n",
                server_ip,
                (unsigned int)port,
                net_status_str(cst),
                strerror(errno));
      }
    }

    /*
     * 步骤 B：严格 FIFO 闸门
     * 只要连接建立且启用了缓存，必须先清空历史离线记录，未清空前禁止新数据插队直发。
     */

    /* 默认放行；如果开了缓存，必须经过步骤 B 验收通过才能保持 true */
    bool can_send_live = true;

    if(net_conn_is_open(&conn) && cache_enabled)
    {
      cache_status_t rst = cache_replay(&cache,
                                        tcp_replay_cb,
                                        &conn);
      if(rst == CACHE_OK)
      {
        printf("[CACHE] all offline records replayed and cleared\n");
      }
      else if(rst == CACHE_EMPTY)
      {
        /* 无积压历史缓存，放行实时数据 */
      }
      else if(rst == CACHE_ERR_ABORTED)
      {
        /* tcp_replay_cb 失败时已经按契约关闭了 conn，禁止直发 */
        can_send_live = false;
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
    if(net_conn_is_open(&conn) && can_send_live)
    {
      net_status_t sst = net_send_all(&conn, buf, buf_len);
      if(sst == NET_OK)
      {
        send_ok = true;
        printf("[SENT] %s", buf);
        fflush(stdout);
      }
      else
      {
        fprintf(stderr,
                "[NET] send failed (%s): %s, closing connection\n",
                net_status_str(sst),
                strerror(errno));
        /* 硬契约：非 NET_OK 一律立即关连接，杜绝半包流复用 */
        net_conn_close(&conn);
      }
    }

    /*
     * 步骤 D：兜底落盘
     * 即使刚才因为 Ctrl+C 触发了 NET_ERR_INTR，只要这条已采集数据没发出去，
     * 依然先安全落盘再退出主循环，保证停机零丢包。
     */
    if(!send_ok)
    {
      if(cache_enabled)
      {
        if (cache_append(&cache,
                         buf,
                         buf_len) == CACHE_OK)
        {
          printf("[CACHE] saved: %s", buf);
          fflush(stdout);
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
    
    if(g_running)
    {
      sleep(SAMPLE_INTERVAL_SEC);
    }
  }

  printf("\n[MAIN] shutting down cleanly...\n");
  
  net_conn_close(&conn);
  if(cache_enabled)
  {
    cache_destroy(&cache);
  }

  return exit_code;
}
