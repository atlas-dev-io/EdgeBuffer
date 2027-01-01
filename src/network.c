#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "network.h"


/**********************************Internal static helper function**************************************/


static
void
close_preserve_errno(int fd)
{
  int saved = errno;
  close(fd);
  errno = saved;
}


static
int
set_fd_cloexec(int fd)
{
  int flags = fcntl(fd, F_GETFD);
  if (flags < 0)
  {
    return -1;
  }
  return fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}


/*
 * 清除 O_NONBLOCK，把非阻塞 socket 恢复成阻塞模式。
 * 注意：O_NONBLOCK 属于文件状态标志，必须用 F_GETFL / F_SETFL（不能写成 F_GETFD）。
 */
static
int
clear_fd_nonblock(int fd)
{
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0)
  {
    return -1;
  }
  return fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
}


/************************************Publicly exposed interface*******************************************/


const
char *
net_status_str(net_status_t status)
{
  switch (status)
  {
    case NET_OK:          return "OK";
    case NET_EOF:         return "EOF";
    case NET_ERR_TIMEOUT: return "TIMEOUT";
    case NET_ERR_INTR:    return "INTERRUPTED";
    case NET_ERR_INVAL:   return "INVALID_ARG";
    case NET_ERR_SYS:     return "SYSTEM_ERROR";
    default:              return "UNKNOWN";
  }
}


net_status_t
net_listen(net_listener_t *listener,
           const char *bind_ip,
           uint16_t port,
           int backlog)
{
  if (listener == NULL)
  {
    return NET_ERR_INVAL;
  }

  if (backlog <= 0)
  {
    backlog = 128;
  }

  *listener = (net_listener_t)NET_LISTENER_INIT;

  struct sockaddr_in host_addr;
  memset(&host_addr, 0, sizeof(host_addr));
  host_addr.sin_family = AF_INET;

  if (bind_ip == NULL || bind_ip[0] == '\0')
  {
    host_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  }
  else if (inet_pton(AF_INET,
                     bind_ip,
                     &host_addr.sin_addr) != 1)
  {
    return NET_ERR_INVAL;
  }

  host_addr.sin_port = htons(port);

  int listen_socket_fd = socket(AF_INET,
                                SOCK_STREAM | SOCK_CLOEXEC,
                                0);
  if (listen_socket_fd < 0)
  {
    return NET_ERR_SYS;
  }

  int opt = 1;
  if (setsockopt(listen_socket_fd,
                 SOL_SOCKET,
                 SO_REUSEADDR,
                 &opt,
                 sizeof(opt)) < 0)
  {
    close_preserve_errno(listen_socket_fd);
    return NET_ERR_SYS;
  }

  if (bind(listen_socket_fd,
           (const struct sockaddr *)&host_addr,
           sizeof(host_addr)) != 0)
  {
    close_preserve_errno(listen_socket_fd);
    return NET_ERR_SYS;
  }

  if (listen(listen_socket_fd, backlog) != 0)
  {
    close_preserve_errno(listen_socket_fd);
    return NET_ERR_SYS;
  }

  /*
   * 如果调用方传了 port == 0，说明是让内核随机分配临时端口；
   * 必须用 getsockname() 把内核实际绑定的端口查出来，否则 listener->port 一直是 0。
   */
  uint16_t actual_port = port;
  if(actual_port == 0)
  {
    struct sockaddr_in bound_addr;
    memset(&bound_addr, 0, sizeof(bound_addr));
    socklen_t bound_len = sizeof(bound_addr);

    if(getsockname(listen_socket_fd,
                   (struct sockaddr *)&bound_addr,
                   &bound_len) != 0)
    {
      close_preserve_errno(listen_socket_fd);
      return NET_ERR_SYS;
    }

    actual_port = ntohs(bound_addr.sin_port);
  }


  listener->fd = listen_socket_fd;
  listener->port = actual_port;

  return NET_OK;
}


net_status_t
net_accept(const net_listener_t *listener,
           net_conn_t *out_conn)
{
  if (listener == NULL ||
      out_conn == NULL ||
      listener->fd < 0)
  {
    return NET_ERR_INVAL;
  }

  *out_conn = (net_conn_t)NET_CONN_INIT;

  struct sockaddr_in client_addr;
  socklen_t client_len;
  int client_fd = -1;

  for (;;)
  {
    memset(&client_addr, 0, sizeof(client_addr));
    client_len = sizeof(client_addr);

    client_fd = accept(listener->fd,
                       (struct sockaddr *)&client_addr,
                       &client_len);
    if (client_fd >= 0)
    {
      break;
    }

    if (errno == ECONNABORTED)
    {
      /* 客户端握手完成后在 accept 取走前秒断，属于常态网络噪音，直接继续等下一个 */
      continue;
    }

    if (errno == EINTR)
    {
      return NET_ERR_INTR;
    }

    return NET_ERR_SYS;
  }

  if (set_fd_cloexec(client_fd) != 0)
  {
    close_preserve_errno(client_fd);
    return NET_ERR_SYS;
  }

  out_conn->fd = client_fd;
  out_conn->peer_port = ntohs(client_addr.sin_port);

  if (inet_ntop(AF_INET,
                &client_addr.sin_addr,
                out_conn->peer_ip,
                sizeof(out_conn->peer_ip)) == NULL)
  {
    out_conn->peer_ip[0] = '\0';
  }

  return NET_OK;
}


void
net_listener_close(net_listener_t *listener)
{
  if (listener == NULL)
  {
    return;
  }

  if (listener->fd >= 0)
  {
    close_preserve_errno(listener->fd);
  }

  *listener = (net_listener_t)NET_LISTENER_INIT;
}


net_status_t
net_connect(net_conn_t *conn,
            const char *server_ip,
            uint16_t port,
            uint32_t timeout_ms)
{
  if (conn == NULL ||
      server_ip == NULL ||
      port == 0)
  {
    return NET_ERR_INVAL;
  }

  *conn = (net_conn_t)NET_CONN_INIT;

  struct sockaddr_in dest_addr;
  memset(&dest_addr, 0, sizeof(dest_addr));

  dest_addr.sin_family = AF_INET;
  if (inet_pton(AF_INET, server_ip, &dest_addr.sin_addr) != 1)
  {
    return NET_ERR_INVAL;
  }

  dest_addr.sin_port = htons(port);

   /*
   * 1. 申请套接字：
   *    - 始终开启 SOCK_CLOEXEC 防子进程泄漏；
   *    - 仅当需要超时控制（timeout_ms > 0）时额外开启 SOCK_NONBLOCK，省去一次 fcntl 调用。
   */
  int sock_type = SOCK_STREAM | SOCK_CLOEXEC;
  if(timeout_ms > 0)
  {
    sock_type |= SOCK_NONBLOCK;
  }

  int client_fd = socket(AF_INET,
                         sock_type,
                         0);
  if (client_fd < 0)
  {
    return NET_ERR_SYS;
  }
  
    /* 2. 发起建连 */
  int rc = connect(client_fd,
                   (const struct sockaddr *)&dest_addr,
                   sizeof(dest_addr));

  if(rc != 0)
  {
    /*
     * 情况 A：阻塞模式直接失败，或者非阻塞模式下立刻报出硬错误（如 ENETUNREACH）。
     * 注意：无论哪种模式，connect() 遇 EINTR 都不能在同一个 fd 上重试，必须关掉返回 NET_ERR_INTR。
     */
    if(timeout_ms == 0 || errno != EINPROGRESS)
    {
      close_preserve_errno(client_fd);
      return (errno == EINTR) ? NET_ERR_INTR : NET_ERR_SYS;
    }

    /*
     * 情况 B：errno == EINPROGRESS，三次握手正在后台进行，交给 poll() 限时等待。
     * 防溢出保护：poll() 的超时参数是有符号 int，负数代表永久阻塞，必须钳位到 INT_MAX。
     */
    struct pollfd pfd ={
      .fd = client_fd,
      .events = POLLOUT,
      .revents = 0
    };

    int poll_ms = (timeout_ms > (uint32_t)INT_MAX) ? INT_MAX : (int)timeout_ms;
    int prc = poll(&pfd, 1, poll_ms);

    if (prc < 0)
    {
      close_preserve_errno(client_fd);
      return (errno == EINTR) ? NET_ERR_INTR : NET_ERR_SYS;
    }
    else if (prc == 0)
    {
      /* 超时了！poll 返回 0 不会设 errno，先关句柄再显式赋 ETIMEDOUT */
      close(client_fd);
      errno = ETIMEDOUT;
      return NET_ERR_TIMEOUT;
    }

    /*
     * 3. 关键验尸步骤：
     *    非阻塞建连成功和失败都会让 poll() 返回 > 0，
     *    必须通过 getsockopt(SO_ERROR) 从内核取回真正的握手结果。
     */
    int so_err = 0;
    socklen_t so_len = sizeof(so_err);
    if(getsockopt(client_fd,
                  SOL_SOCKET,
                  SO_ERROR,
                  &so_err,
                  &so_len) != 0)
    {
      close_preserve_errno(client_fd);
      return NET_ERR_SYS;
    }

    if(so_err != 0)
    {
      /* 真实死因（如 ECONNREFUSED）在 so_err 里，先关句柄再回填 errno 供上层打印 */
      close(client_fd);
      errno = so_err;
      return NET_ERR_SYS;
    }
  }

  /*
   * 4. 恢复阻塞模式：
   *    必须放在 if (rc != 0) 外面！因为本机 127.0.0.1 建连常常瞬间返回 rc == 0，
   *    如果不在这里统一清掉 O_NONBLOCK，后续的 net_send_all / net_recv_exact 全会失效。
   */
  if (timeout_ms > 0 && clear_fd_nonblock(client_fd) != 0)
  {
    close_preserve_errno(client_fd);
    return NET_ERR_SYS;
  }

  conn->fd = client_fd;

  if (inet_ntop(AF_INET,
                &dest_addr.sin_addr,
                conn->peer_ip,
                sizeof(conn->peer_ip)) == NULL)
  {
    conn->peer_ip[0] = '\0';
  }

  conn->peer_port = port;
  return NET_OK;
}


net_status_t
net_conn_set_timeout(net_conn_t *conn,
                     uint32_t rcv_timeout_ms,
                     uint32_t snd_timeout_ms)
{
  if (conn == NULL || conn->fd < 0)
  {
    return NET_ERR_INVAL;
  }

  struct timeval rcv_tv;
  rcv_tv.tv_sec  = (time_t)(rcv_timeout_ms / 1000U);
  rcv_tv.tv_usec = (suseconds_t)((rcv_timeout_ms % 1000U) * 1000U);

  if (setsockopt(conn->fd,
                 SOL_SOCKET,
                 SO_RCVTIMEO,
                 &rcv_tv,
                 sizeof(rcv_tv)) < 0)
  {
    return NET_ERR_SYS;
  }

  struct timeval snd_tv;
  snd_tv.tv_sec  = (time_t)(snd_timeout_ms / 1000U);
  snd_tv.tv_usec = (suseconds_t)((snd_timeout_ms % 1000U) * 1000U);

  if (setsockopt(conn->fd,
                 SOL_SOCKET,
                 SO_SNDTIMEO,
                 &snd_tv,
                 sizeof(snd_tv)) < 0)
  {
    return NET_ERR_SYS;
  }

  return NET_OK;
}


void
net_conn_close(net_conn_t *conn)
{
  if (conn == NULL)
  {
    return;
  }

  if (conn->fd >= 0)
  {
    close_preserve_errno(conn->fd);
  }

  *conn = (net_conn_t)NET_CONN_INIT;
}


net_status_t
net_send_all(net_conn_t *conn,
             const void *buf,
             size_t len)
{
  if (conn == NULL ||
      conn->fd < 0 ||
      (buf == NULL && len > 0))
  {
    return NET_ERR_INVAL;
  }

  if (len == 0)
  {
    return NET_OK;
  }

  const uint8_t *p = (const uint8_t *)buf;
  size_t sent = 0;

  while (sent < len)
  {
    ssize_t n = send(conn->fd,
                     p + sent,
                     len - sent,
                     MSG_NOSIGNAL);
    if (n < 0)
    {
      if (errno == EINTR)
      {
        return NET_ERR_INTR;
      }

      if (errno == EAGAIN || errno == EWOULDBLOCK)
      {
        errno = ETIMEDOUT;
        return NET_ERR_TIMEOUT;
      }

      return NET_ERR_SYS;
    }
    else if (n == 0)
    {
      /* send() 返回 0 时内核不设置 errno，显式置 EIO 保证上层 strerror(errno) 不打出 Success */
      errno = EIO;
      return NET_ERR_SYS;
    }

    sent += (size_t)n;
  }

  return NET_OK;
}


net_status_t
net_recv_some(net_conn_t *conn,
              void *buf,
              size_t cap,
              size_t *out_len)
{
  if (conn == NULL ||
      buf == NULL ||
      out_len == NULL ||
      conn->fd < 0 ||
      cap == 0)
  {
    return NET_ERR_INVAL;
  }

  /* 一进门先清零出参，防止出错返回后调用方误读到栈上垃圾值 */
  *out_len = 0;

  ssize_t n = recv(conn->fd,
                   buf,
                   cap,
                   0);
  if (n > 0)
  {
    *out_len = (size_t)n;
    return NET_OK;
  }
  else if (n == 0)
  {
    return NET_EOF;
  }
  else
  {
    if (errno == EINTR)
    {
      /* 阻塞等数据时收到信号，立刻抛回给主循环检查 g_running */
      return NET_ERR_INTR;
    }

    if (errno == EAGAIN || errno == EWOULDBLOCK)
    {
      /* 触发了 SO_RCVTIMEO，通知上层踢掉僵尸连接 */
      errno = ETIMEDOUT;
      return NET_ERR_TIMEOUT;
    }

    /* 真正的底层网络错误（如对端强制复位 ECONNRESET），细节留在 errno 里 */
    return NET_ERR_SYS;
  }
}


net_status_t
net_recv_exact(net_conn_t *conn,
               void *buf,
               size_t len)
{
  if (conn == NULL ||
      conn->fd < 0 ||
      (buf == NULL && len > 0))
  {
    return NET_ERR_INVAL;
  }

  if (len == 0)
  {
    return NET_OK;
  }

  size_t total = 0;
  uint8_t *p = (uint8_t *)buf;

  while (total < len)
  {
    ssize_t n = recv(conn->fd,
                     p + total,
                     len - total,
                     0);
    if (n < 0)
    {
      if (errno == EINTR)
      {
        return NET_ERR_INTR;
      }

      if (errno == EAGAIN || errno == EWOULDBLOCK)
      {
        errno = ETIMEDOUT;
        return NET_ERR_TIMEOUT;
      }

      return NET_ERR_SYS;
    }
    else if (n == 0)
    {
      return NET_EOF;
    }

    total += (size_t)n;
  }

  return NET_OK;
}

