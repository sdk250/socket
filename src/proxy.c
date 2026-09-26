#define _GNU_SOURCE
#include "proxy.h"
#include "sniff.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netfilter_ipv4.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_EVENTS  128
#define PEEK_SIZE   16384       /* 首包嗅探的最大长度 */
#define SPLICE_LEN  65536       /* 单次 splice 的最大长度, 与默认 pipe 容量一致 */

#define LOG(cfg, ...) do { if ((cfg)->verbose) fprintf(stderr, __VA_ARGS__); } while (0)

volatile sig_atomic_t proxy_stop = 0;

/*
 * 一个会话的生命周期:
 *
 *   SNIFF       等待客户端首包, 解析出目标地址 (透明代理时跳过)
 *   CONNECTING  非阻塞 connect 上游代理中
 *   TUNNEL      已发送 CONNECT, 等待上游响应头
 *   RELAY       双向 splice 转发
 */
enum state {
    ST_SNIFF,
    ST_CONNECTING,
    ST_TUNNEL,
    ST_RELAY,
};

struct session;

/* 注册到 epoll 的对象. listener 的 s 为 NULL */
struct endpoint {
    int fd;
    struct session *s;
};

/* 单向数据流: from -> pipe -> to */
struct flow {
    int from, to;
    int pipe_r, pipe_w;
    size_t pending;             /* pipe 中尚未写出的字节数 */
    bool eof;                   /* from 已读到 EOF */
    bool done;                  /* EOF 已传递给 to (shutdown) */
};

struct session {
    enum state state;
    bool closed;
    struct endpoint client;
    struct endpoint upstream;
    struct flow up;             /* client -> upstream */
    struct flow down;           /* upstream -> client */
    struct target target;
    struct session *next_dead;
};

struct proxy {
    int epfd;
    const struct proxy_config *cfg;
    struct session *dead;       /* 本轮事件处理完后再释放, 避免悬空指针 */
};

/* ============================================================
 *  会话管理
 * ============================================================ */

static void close_fd(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

/*
 * 关闭会话的所有 fd, 但延迟释放内存:
 * 同一批 epoll_wait 结果中可能还有指向该会话的事件.
 */
static void session_close(struct proxy *px, struct session *s)
{
    if (s->closed) return;
    s->closed = true;
    close_fd(&s->client.fd);
    close_fd(&s->upstream.fd);
    close_fd(&s->up.pipe_r);
    close_fd(&s->up.pipe_w);
    close_fd(&s->down.pipe_r);
    close_fd(&s->down.pipe_w);
    s->next_dead = px->dead;
    px->dead = s;
}

static void reap_dead(struct proxy *px)
{
    while (px->dead) {
        struct session *s = px->dead;
        px->dead = s->next_dead;
        free(s);
    }
}

static int watch(struct proxy *px, struct endpoint *ep)
{
    struct epoll_event ev = {
        .events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET,
        .data.ptr = ep,
    };
    return epoll_ctl(px->epfd, EPOLL_CTL_ADD, ep->fd, &ev);
}

/* ============================================================
 *  RELAY: splice 转发
 * ============================================================ */

/*
 * 尽可能多地搬运数据, 直到某一端返回 EAGAIN.
 *
 * 只在 pipe 为空时才从 from 读取, 因此:
 *   socket -> pipe 返回 EAGAIN 一定表示 socket 无数据,
 *   pipe -> socket 返回 EAGAIN 一定表示 socket 发送缓冲区已满.
 * 配合边沿触发, 下一次可读/可写事件到来时再继续.
 */
static int flow_pump(struct flow *f)
{
    const unsigned flags = SPLICE_F_MOVE | SPLICE_F_NONBLOCK;

    while (! f->done) {
        ssize_t n;
        if (f->pending > 0) {
            n = splice(f->pipe_r, NULL, f->to, NULL, f->pending, flags);
            if (n > 0) {
                f->pending -= (size_t) n;
                continue;
            }
        } else if (f->eof) {
            shutdown(f->to, SHUT_WR);   /* 半关闭, 把 EOF 传给对端 */
            f->done = true;
            break;
        } else {
            n = splice(f->from, NULL, f->pipe_w, NULL, SPLICE_LEN, flags);
            if (n > 0) {
                f->pending = (size_t) n;
                continue;
            }
            if (n == 0) {
                f->eof = true;
                continue;
            }
        }

        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        return -1;
    }
    return 0;
}

static void relay(struct proxy *px, struct session *s)
{
    if (flow_pump(&s->up) != 0 || flow_pump(&s->down) != 0 ||
        (s->up.done && s->down.done)) {
        session_close(px, s);
    }
}

static int flow_init(struct flow *f, int from, int to)
{
    int p[2];
    if (pipe2(p, O_NONBLOCK | O_CLOEXEC) != 0) return -1;
    *f = (struct flow) { .from = from, .to = to, .pipe_r = p[0], .pipe_w = p[1] };
    return 0;
}

static void start_relay(struct proxy *px, struct session *s)
{
    if (flow_init(&s->up, s->client.fd, s->upstream.fd) != 0 ||
        flow_init(&s->down, s->upstream.fd, s->client.fd) != 0) {
        perror("pipe2");
        session_close(px, s);
        return;
    }
    s->state = ST_RELAY;
    /* 边沿触发不会为已在缓冲区里的数据 (例如被 PEEK 过的首包) 再次通知, 主动搬一次 */
    relay(px, s);
}

/* ============================================================
 *  TUNNEL: 与上游代理握手
 * ============================================================ */

/* 发送一小段握手数据, 新连接的发送缓冲区足够, 写不完直接视为失败 */
static int send_all(int fd, const char *buf, size_t len)
{
    ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
    return n == (ssize_t) len ? 0 : -1;
}

static void on_upstream_connected(struct proxy *px, struct session *s)
{
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(s->upstream.fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
        fprintf(stderr, "connect upstream: %s\n", strerror(err ? err : errno));
        session_close(px, s);
        return;
    }

    const struct target *t = &s->target;
    bool v6 = strchr(t->host, ':') != NULL;
    char req[HOST_MAX + 64];
    int n = snprintf(req, sizeof(req), "CONNECT %s%s%s:%u HTTP/1.1\r\n\r\n",
                     v6 ? "[" : "", t->host, v6 ? "]" : "", t->port);

    if (send_all(s->upstream.fd, req, (size_t) n) != 0) {
        session_close(px, s);
        return;
    }
    s->state = ST_TUNNEL;
}

static void on_tunnel_reply(struct proxy *px, struct session *s)
{
    char buf[4096];
    ssize_t n = recv(s->upstream.fd, buf, sizeof(buf), MSG_PEEK);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (n <= 0) {
        session_close(px, s);
        return;
    }

    size_t hdr_len;
    enum parse_status st = parse_connect_reply((const uint8_t *) buf, (size_t) n, &hdr_len);
    /* 响应头未收全就等下一次可读; 缓冲区已满仍不完整则放弃 */
    if (st == PARSE_AGAIN && (size_t) n < sizeof(buf)) return;
    if (st != PARSE_OK) {
        fprintf(stderr, "upstream refused %s:%u\n", s->target.host, s->target.port);
        session_close(px, s);
        return;
    }

    /* 只读走响应头, 之后的数据 (如果有) 留给 splice */
    if (recv(s->upstream.fd, buf, hdr_len, 0) != (ssize_t) hdr_len) {
        session_close(px, s);
        return;
    }

    if (s->target.kind == REQ_CONNECT) {
        static const char ok[] = "HTTP/1.1 200 Connection established\r\n\r\n";
        if (send_all(s->client.fd, ok, sizeof(ok) - 1) != 0) {
            session_close(px, s);
            return;
        }
    }
    start_relay(px, s);
}

static void connect_upstream(struct proxy *px, struct session *s)
{
    static const char *kinds[] = { "CONNECT", "HTTP", "TLS" };
    LOG(px->cfg, "%s %s:%u\n", kinds[s->target.kind], s->target.host, s->target.port);

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("socket");
        session_close(px, s);
        return;
    }
    s->upstream.fd = fd;
    s->state = ST_CONNECTING;

    const struct sockaddr *addr = (const struct sockaddr *) &px->cfg->upstream;
    int rc = connect(fd, addr, sizeof(px->cfg->upstream));
    if ((rc != 0 && errno != EINPROGRESS) || watch(px, &s->upstream) != 0) {
        perror("connect");
        session_close(px, s);
        return;
    }
    /* connect 成功或失败都会产生 EPOLLOUT 边沿, 在 on_upstream_connected 中处理 */
}

/* ============================================================
 *  SNIFF: 确定目标地址
 * ============================================================ */

static bool is_private(in_addr_t addr)
{
    uint32_t a = ntohl(addr);
    return (a >> 24) == 0 ||                    /* 0.0.0.0/8 */
           (a >> 24) == 10 ||                   /* 10.0.0.0/8 */
           (a >> 24) == 127 ||                  /* 127.0.0.0/8 */
           (a >> 20) == (172 << 4 | 1) ||       /* 172.16.0.0/12 */
           (a >> 16) == (192 << 8 | 168) ||     /* 192.168.0.0/16 */
           (a >> 16) == (169 << 8 | 254) ||     /* 169.254.0.0/16 */
           (a >> 28) == 0xe;                    /* 224.0.0.0/4 */
}

/*
 * 透明代理时从内核取回原始目的地址:
 *   TPROXY:   socket 本地地址就是原始目的地址, 端口与监听端口不同
 *   REDIRECT: 通过 SO_ORIGINAL_DST 取回 NAT 前的地址
 * 直接连到本代理的连接返回 false, 需要嗅探首包.
 */
static bool original_dst(int fd, uint16_t listen_port, struct sockaddr_in *dst)
{
    struct sockaddr_in local;
    socklen_t len = sizeof(local);
    if (getsockname(fd, (struct sockaddr *) &local, &len) != 0) return false;

    if (ntohs(local.sin_port) != listen_port) {
        *dst = local;
    } else {
        len = sizeof(*dst);
        if (getsockopt(fd, SOL_IP, SO_ORIGINAL_DST, dst, &len) != 0) return false;
        if (dst->sin_addr.s_addr == local.sin_addr.s_addr && dst->sin_port == local.sin_port)
            return false;
    }
    /* 目标是内网地址时视为直连, 避免把流量绕回自己 */
    return ! is_private(dst->sin_addr.s_addr);
}

static void on_client_data(struct proxy *px, struct session *s)
{
    uint8_t buf[PEEK_SIZE];
    ssize_t n = recv(s->client.fd, buf, sizeof(buf), MSG_PEEK);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (n <= 0) {
        session_close(px, s);
        return;
    }

    enum parse_status st = parse_request(buf, (size_t) n, &s->target);
    /* 数据未收全就等下一次可读; 缓冲区已满仍不完整则放弃 */
    if (st == PARSE_AGAIN && (size_t) n < sizeof(buf)) return;
    if (st != PARSE_OK) {
        LOG(px->cfg, "unrecognized request, dropped\n");
        session_close(px, s);
        return;
    }

    /* CONNECT 请求头是发给本代理的, 不转发 */
    size_t consume = s->target.consume;
    if (consume > 0 && recv(s->client.fd, buf, consume, 0) != (ssize_t) consume) {
        session_close(px, s);
        return;
    }
    connect_upstream(px, s);
}

static void accept_clients(struct proxy *px, int listen_fd)
{
    for (;;) {
        int fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                perror("accept");
            return;
        }

        struct session *s = calloc(1, sizeof(*s));
        if (s == NULL) {
            close(fd);
            continue;
        }
        s->client = (struct endpoint) { fd, s };
        s->upstream = (struct endpoint) { -1, s };
        s->up.pipe_r = s->up.pipe_w = s->down.pipe_r = s->down.pipe_w = -1;
        s->state = ST_SNIFF;

        if (watch(px, &s->client) != 0) {
            perror("epoll_ctl");
            session_close(px, s);
            continue;
        }

        struct sockaddr_in dst;
        if (original_dst(fd, px->cfg->listen_port, &dst)) {
            inet_ntop(AF_INET, &dst.sin_addr, s->target.host, sizeof(s->target.host));
            s->target.port = ntohs(dst.sin_port);
            s->target.kind = REQ_TLS;   /* 与 TLS 一样: 原样转发, 不回 200 */
            connect_upstream(px, s);
        }
        /* 否则等待客户端首包, 注册时已可读的话 epoll 会立即通知 */
    }
}

/* ============================================================
 *  事件分发
 * ============================================================ */

static void dispatch(struct proxy *px, struct endpoint *ep, uint32_t events)
{
    struct session *s = ep->s;
    bool is_client = ep == &s->client;

    switch (s->state) {
    case ST_SNIFF:
        on_client_data(px, s);
        break;

    case ST_CONNECTING:
        if (! is_client) on_upstream_connected(px, s);
        else if (events & (EPOLLHUP | EPOLLERR)) session_close(px, s);
        break;

    case ST_TUNNEL:
        if (! is_client) on_tunnel_reply(px, s);
        else if (events & (EPOLLHUP | EPOLLERR)) session_close(px, s);
        break;

    case ST_RELAY:
        relay(px, s);
        break;
    }
}

int proxy_run(int listen_fd, const struct proxy_config *cfg)
{
    struct proxy px = { .cfg = cfg };
    struct endpoint listener = { listen_fd, NULL };

    px.epfd = epoll_create1(EPOLL_CLOEXEC);
    if (px.epfd < 0) {
        perror("epoll_create1");
        return -1;
    }
    struct epoll_event ev = { .events = EPOLLIN, .data.ptr = &listener };
    if (epoll_ctl(px.epfd, EPOLL_CTL_ADD, listen_fd, &ev) != 0) {
        perror("epoll_ctl");
        close(px.epfd);
        return -1;
    }

    struct epoll_event events[MAX_EVENTS];
    while (! proxy_stop) {
        int n = epoll_wait(px.epfd, events, MAX_EVENTS, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < n; i++) {
            struct endpoint *ep = events[i].data.ptr;
            if (ep->s == NULL)
                accept_clients(&px, ep->fd);
            else if (! ep->s->closed)
                dispatch(&px, ep, events[i].events);
        }
        reap_dead(&px);
    }

    close(px.epfd);
    return 0;
}
