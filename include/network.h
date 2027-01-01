#ifndef EDGEBUFFER_NETWORK_H
#define EDGEBUFFER_NETWORK_H

#include <stddef.h>
#include <stdint.h>


/*
 * 设计要点 1：头文件最小暴露原则
 * 这里不直接 #include <sys/socket.h> 或 <netinet/in.h>，
 * 让上层业务（sender.c / receiver.c / protocol.c）彻底脱离 POSIX Socket 细节。
 * IPv4 字符串最大长度为 "255.255.255.255\0" = 16 字节。
 */
#define NET_IP_STR_LEN 16


/*
 * 设计要点 2：强语义状态码
 * 不直接返回 0 / -1 逼着调用方自己猜 errno，而是把底层差异收口成“上层决策分支”。
 */
typedef enum
{
  NET_OK = 0,          /* 操作成功 */
  NET_EOF,             /* 对端正常关闭连接（TCP FIN），属于正常生命周期事件，非异常 */
  NET_ERR_TIMEOUT,     /* 收发超时（SO_RCVTIMEO / SO_SNDTIMEO 触发），用于踢掉半开僵尸连接 */
  NET_ERR_INTR,        /* 阻塞调用被信号打断（EINTR），抛给主循环检查 g_running 实现优雅退出 */
  NET_ERR_INVAL,       /* 参数非法（空指针、非法 IP/端口、无效句柄等） */
  NET_ERR_SYS          /* 系统调用或底层网络硬错误（细节见 errno，如 EADDRINUSE / ECONNRESET） */
} net_status_t;


/*
 * 设计要点 3：按职责拆分结构体，利用编译器做类型防呆
 * 监听句柄只负责接人，连接句柄只负责收发，传错类型直接编译报错。
 */
typedef struct
{
  int fd;
  uint16_t port;
} net_listener_t;


typedef struct
{
  int fd;
  char peer_ip[NET_IP_STR_LEN]; /* 在 accept/connect 成功时用 inet_ntop 填好，替代危险的 inet_ntoa */
  uint16_t peer_port;           /* 对端端口（主机字节序），方便排查多客户端来源 */
} net_conn_t;


/*
 * 设计要点 4：安全初始化宏
 * Linux 下 0 是标准输入 STDIN_FILENO！如果结构体 memset 为 0 后误调 close(0)，
 * 会把终端输入关掉。未初始化的 socket 句柄必须显式设为 -1。
 */
#define NET_LISTENER_INIT { .fd = -1, .port = 0 }
#define NET_CONN_INIT     { .fd = -1, .peer_ip = {0}, .peer_port = 0 }


/* 将状态码转为可读字符串，方便统一日志格式（实现时用 switch 返回静态字符串） */
const char *net_status_str(net_status_t status);


/* ==================== 服务端监听生命周期 ==================== */

/*
 * 创建 TCP 监听句柄并绑定端口。
 * 前置条件：调用前需保证 listener 未处于打开状态（若已打开请先 net_listener_close），
 *           否则内部重置结构体会导致旧 fd 静默泄漏。
 * bind_ip 传 NULL 或 "" 表示监听本机所有网卡（INADDR_ANY）。
 * port 传 0 时由内核自动分配空闲临时端口，成功后实际端口号会回填到 listener->port（便于单元测试）。
 *
 * 内部必须保证：
 *   1. 开启 SO_REUSEADDR（防重启时 TIME_WAIT 触发 EADDRINUSE）
 *   2. 设置 FD_CLOEXEC（防子进程继承泄漏）
 *   3. 任意一步失败都负责清理已创建的 fd 并保留真实 errno
 */
net_status_t net_listen(net_listener_t *listener,
                        const char *bind_ip,
                        uint16_t port,
                        int backlog);


/*
 * 阻塞等待并接入一个新客户端连接。
 * 前置条件：调用前需保证 out_conn 未处于打开状态（若已打开请先 net_conn_close）。
 * 行为约定：
 *   - 内部自动吸收握手后对端秒断导致的 ECONNABORTED 并继续等待
 *   - 遇到 EINTR 时必须返回 NET_ERR_INTR，不要吞掉信号
 *   - 成功时 out_conn 会被填好 fd（已设 FD_CLOEXEC）、peer_ip 和 peer_port
 */
net_status_t net_accept(const net_listener_t *listener,
                        net_conn_t *out_conn);

/* 安全关闭监听句柄，内部检查 fd >= 0、保护 errno 并在关闭后统一重置结构体，保证幂等 */
void net_listener_close(net_listener_t *listener);


/* ==================== 客户端建连与连接配置 ==================== */

/*
 * 客户端发起 TCP 连接。
 * 前置条件：调用前需保证 conn 未处于打开状态（若已打开请先 net_conn_close）。
 * 参数 timeout_ms：
 *   - 传 0：使用传统阻塞建连（依赖内核默认 SYN 重传超时）
 *   - 传正数：使用非阻塞 connect + poll 实现毫秒级建连超时，超时返回 NET_ERR_TIMEOUT（errno = ETIMEDOUT）
 * 成功返回后，conn->fd 保证已恢复为阻塞模式且已设置 FD_CLOEXEC。
 */
net_status_t net_connect(net_conn_t *conn,
                         const char *server_ip,
                         uint16_t port,
                         uint32_t timeout_ms);

/*
 * 为已建立的连接设置收发超时（单位：毫秒）。
 * 传 0 表示取消超时（恢复永久阻塞）；注意每次调用会同时更新收发两个方向的超时。
 * 典型用法：receiver 设 rcv_timeout_ms = 30000，防设备断电留下半开僵尸连接。
 */
net_status_t net_conn_set_timeout(net_conn_t *conn,
                                  uint32_t rcv_timeout_ms,
                                  uint32_t snd_timeout_ms);

/* 安全关闭连接句柄、保护 errno 并重置结构体，保证幂等 */
void net_conn_close(net_conn_t *conn);

/* 判断连接句柄当前是否有效，避免上层直接写 conn.fd >= 0 耦合内部字段 */
static inline int net_conn_is_open(const net_conn_t *conn)
{
  return (conn != NULL && conn->fd >= 0);
}


/* ==================== 核心字节流收发原语 ==================== */

/*
 * 可靠发送：循环处理 TCP 短写，直到 len 字节全部送进内核发送缓冲区；
 * 遇 EINTR / 发送超时立即返回 NET_ERR_INTR / NET_ERR_TIMEOUT，支持进程快速响应退出信号。
 * 内部给 send() 带上 MSG_NOSIGNAL，不依赖调用方是否屏蔽了 SIGPIPE。
 * 当 len == 0 时直接返回 NET_OK。
 *
 * 硬约束（防半包污染）：
 *   只要返回任何非 NET_OK（含 NET_ERR_TIMEOUT / NET_ERR_INTR），
 *   可能已有部分字节发出导致 TCP 流边界错位，调用方必须立刻 net_conn_close，严禁复用该连接。
 */
net_status_t net_send_all(net_conn_t *conn,
                          const void *buf,
                          size_t len);

/*
 * 读原语 A（V1 文本流 / 探测读）：读取当前内核缓冲区里已到达的数据，最多 cap 字节。
 * 仅当返回 NET_OK 时，*out_len 保证 > 0 且 <= cap；其他情况 *out_len 置 0。
 * 注：返回 NET_ERR_INTR 或 NET_ERR_TIMEOUT 时未消费任何字节，连接流本身仍完好。
 */
net_status_t net_recv_some(net_conn_t *conn,
                           void *buf,
                           size_t cap,
                           size_t *out_len);

/*
 * 读原语 B（V2 二进制定长帧）：循环读取，直到精确收满 len 字节才返回 NET_OK；
 * 遇 EINTR / 接收超时立即返回 NET_ERR_INTR / NET_ERR_TIMEOUT。
 * 当 len == 0 时直接返回 NET_OK。
 *
 * 硬约束（防半包污染）：
 *   只要返回任何非 NET_OK（含 NET_EOF / NET_ERR_TIMEOUT / NET_ERR_INTR），
 *   可能已有部分字节被读走导致 TCP 流边界错位，调用方必须立刻 net_conn_close，严禁复用该连接。
 */
net_status_t net_recv_exact(net_conn_t *conn,
                            void *buf,
                            size_t len);

#endif /* EDGEBUFFER_NETWORK_H */

