#ifndef ESOCKET_PROXY_H
#define ESOCKET_PROXY_H

#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

struct proxy_config {
    struct sockaddr_in upstream;    /* 上游 HTTP 代理 (默认百度直连 IP:443) */
    uint16_t listen_port;           /* 本地监听端口, 用于识别 TPROXY 连接 */
    bool verbose;
};

extern volatile sig_atomic_t proxy_stop;

/* 运行事件循环, 直到 proxy_stop 被置位. 返回 0 为正常退出 */
int proxy_run(int listen_fd, const struct proxy_config *cfg);

#endif /* ESOCKET_PROXY_H */
