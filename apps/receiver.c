#define _POSIX_C_SOURCE 200809L


#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#include "network.h"

/*
 * 服务端运行参数集中定义，避免魔数散落在业务代码中
 */
#define LISTEN_BACKLOG        16      /* TCP 全连接队列上限 */
#define RECV_BUF_SIZE         1024    /* 单次探测读缓冲区大小 */
#define CLIENT_RCV_TIMEOUT_MS 30000U  /* 30秒无数据主动踢掉，防对端掉电造成半开僵尸连接 */
#define CLIENT_SND_TIMEOUT_MS 5000U   /* 为 V2 协议回发 ACK 预留写超时 */


/*
 * 信号安全退出标志：
 * volatile 防止编译器把循环条件优化进寄存器；
 * sig_atomic_t 保证信号处理函数中的写入是原子的。
 */
static volatile sig_atomic_t g_running = 1;

static
void
handle_stop_signal(int sig)
{
  (void)sig;
  /* 信号处理函数内严禁调用 printf / free 等非异步信号安全函数，只改标志位 */
  g_running = 0;
}


/*
 * 生产级端口解析：替代 atoi()
 * 拦截空串、溢出、拖尾垃圾字符（如 "8080abc"）及非法端口 0 / >65535。
 * 注：底层 net_listen 允许 port == 0 供单测分配临时端口，但命令行服务端必须显式指定 1..65535。
 */
static
bool
parse_port(const char *str, uint16_t *out_port)
{
  if(str == NULL || str[0] == '\0')
  {
    return false;
  }

  errno = 0;
  char *endptr = NULL;
  long val = strtol(str, &endptr, 10);

  if(errno != 0 ||
     endptr == str ||
     *endptr != '\0')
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


/*
 * 信号初始化：
 * 1. 忽略 SIGPIPE（与底层 MSG_NOSIGNAL 形成双保险）
 * 2. 注册 SIGINT / SIGTERM，且显式设置 sa_flags = 0（禁用 SA_RESTART），
 *    保证 Ctrl+C 能立刻打断阻塞中的 accept() / recv() 并返回 NET_ERR_INTR。
 */
static
bool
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
  sa_stop.sa_flags = 0;

  if (sigaction(SIGINT, &sa_stop, NULL) != 0 ||
      sigaction(SIGTERM, &sa_stop, NULL) != 0)
  {
    perror("[SYS] sigaction SIGINT/SIGTERM failed");
    return false;
  }

  return true;
}


/*
 * 单个客户端会话处理：
 * 拆成独立函数，保持 main() 主循环平直清晰；
 * 未来 V2 升级二进制协议时，只需将此处的 net_recv_some 替换为 protocol 层（底层调 net_recv_exact）。
 */
static
void
handle_client_session(net_conn_t *conn)
{
  /* 接入后立刻配置收发超时，避免设备异常掉电导致单线程服务永久卡死在 recv */
  if(net_conn_set_timeout(conn,
                          CLIENT_RCV_TIMEOUT_MS,
                          CLIENT_SND_TIMEOUT_MS) != NET_OK)
  {
    fprintf(stderr,
            "[WARN] set timeout failed for [%s:%u]: %s\n",
            conn -> peer_ip,
            (unsigned int)conn -> peer_port,
            strerror(errno));
  }

  uint8_t buf[RECV_BUF_SIZE];

  while(g_running)
  {
    size_t n = 0;
    net_status_t st = net_recv_some(conn, buf, sizeof(buf), &n);

    if(st == NET_OK)
    {
      /*
       * TCP 是无边界字节流：buf 不保证以 '\0' 结尾，且离线补发时可能多条粘在一起。
       * 用 %.*s 按实际收到的字节数精确打印，既安全又省去每轮 memset 清零整块缓冲。
       */
      printf("[RECV %s:%u (%zu B)] %.*s",
             conn -> peer_ip,
             (unsigned int)conn -> peer_port,
             n,
             (int)n,
             (const char *)buf);

      if(buf[n - 1] != '\n')
      {
        putchar('\n');
      }

      fflush(stdout);
      continue;
    }

    if (st == NET_EOF)
    {
      printf("[NET] client [%s:%u] disconnected cleanly\n",
             conn->peer_ip,
             (unsigned int)conn->peer_port);
      break;
    }

    if (st == NET_ERR_TIMEOUT)
    {
      fprintf(stderr,
              "[WARN] client [%s:%u] idle timeout (%u ms), closing stale connection\n",
              conn->peer_ip,
              (unsigned int)conn->peer_port,
              (unsigned int)CLIENT_RCV_TIMEOUT_MS);
      break;
    }

    if (st == NET_ERR_INTR)
    {
      /* 收到信号立刻回到 while(g_running) 判定：若是 Ctrl+C 则自然退出，否则继续 */
      continue;
    }

    fprintf(stderr,
            "[ERR] recv from [%s:%u] failed (%s): %s\n",
            conn->peer_ip,
            (unsigned int)conn->peer_port,
            net_status_str(st),
            strerror(errno));
    break;
  }
}


int
main(int argc, const char *argv[])
{
  if (argc != 2)
  {
    fprintf(stderr,
            "Usage: %s <listen_port>\n",
            argv[0]);

    return EXIT_FAILURE;
  }

  uint16_t port = 0;
  if(!parse_port(argv[1], &port))
  {
    fprintf(stderr,
            "[ERR] Invalid port: %s (expected 1..65535)\n",
            argv[1]);
    return EXIT_FAILURE;
  }

  if(!setup_signals())
  {
    return EXIT_FAILURE;
  }

  /* 监听本机所有网卡（bind_ip 传 NULL 即 INADDR_ANY） */
  net_listener_t listener = NET_LISTENER_INIT;
  net_status_t st = net_listen(&listener,
                               NULL,
                               port,
                               LISTEN_BACKLOG);

  if(st != NET_OK)
  {
    fprintf(stderr,
            "[ERR] net_listen(port=%u) failed (%s): %s\n",
            (unsigned int)port,
            net_status_str(st),
            strerror(errno));
    return EXIT_FAILURE;
  }

  printf("[MAIN] EdgeBuffer receiver listening on 0.0.0.0:%u ...\n",
         (unsigned int)listener.port);
  fflush(stdout);
  
  int exit_code = EXIT_SUCCESS;

  /*
   * 常驻接入主循环：
   * 单个客户端断开或超时被踢后，服务不退出，继续等待下一次重连。
   */
  while (g_running)
  {
    net_conn_t client = NET_CONN_INIT;
    st = net_accept(&listener, &client);

    if (st == NET_OK)
    {
      printf("[NET] client connected: %s:%u\n",
             client.peer_ip,
             (unsigned int)client.peer_port);
      fflush(stdout);

      handle_client_session(&client);

      /* 无论会话因何结束，由外层统一回收连接句柄，杜绝泄漏 */
      net_conn_close(&client);
      continue;
    }

    if (st == NET_ERR_INTR)
    {
      /* Ctrl+C 唤醒阻塞的 accept，continue 回到 while(g_running) 优雅退出 */
      continue;
    }

    /*
     * 生产防线：区分“瞬时资源紧张”与“监听句柄不可恢复故障”
     * - 句柄满 / 内存临时吃紧：打告警并退避 1 秒，防止单核 CPU 100% 空转刷爆日志；
     *   sleep(1) 期间按 Ctrl+C 也会被立刻打断退出，不阻塞停机。
     * - 监听句柄损坏（EBADF/EINVAL 等）：继续重试毫无意义，记录致命错误并退出。
     */
    if (st == NET_ERR_SYS &&
        (errno == EMFILE || errno == ENFILE ||
         errno == ENOMEM || errno == ENOBUFS ||
         errno == EAGAIN || errno == EWOULDBLOCK))
    {
      fprintf(stderr,
              "[WARN] net_accept transient error (%s): %s, backing off 1s\n",
              net_status_str(st),
              strerror(errno));
      sleep(1);
      continue;
    }

    fprintf(stderr,
            "[ERR] net_accept fatal error (%s): %s, stopping receiver\n",
            net_status_str(st),
            strerror(errno));
    exit_code = EXIT_FAILURE;
    break;
  
  }

  printf("\n[MAIN] shutting down receiver cleanly...\n");
  net_listener_close(&listener);

  return exit_code;
}

