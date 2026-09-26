#ifndef ESOCKET_SNIFF_H
#define ESOCKET_SNIFF_H

#include <stddef.h>
#include <stdint.h>

#define HOST_MAX 256

/* 解析结果: 成功 / 数据不完整需要继续等待 / 格式错误 */
enum parse_status {
    PARSE_OK = 0,
    PARSE_AGAIN,
    PARSE_FAIL,
};

/* 客户端首包的类型 */
enum request_kind {
    REQ_CONNECT,    /* 标准 HTTP 代理隧道: CONNECT host:port */
    REQ_HTTP,       /* 普通 HTTP 请求 (代理形式或透明转发) */
    REQ_TLS,        /* TLS ClientHello, 通过 SNI 得到目标 */
};

struct target {
    enum request_kind kind;
    char host[HOST_MAX];
    uint16_t port;
    /* 需要从 socket 中真正读走的字节数, 只有 CONNECT 请求头需要丢弃 */
    size_t consume;
};

/*
 * 从客户端首包中解析目标地址.
 * buf 中的数据不会被修改, 可以直接传入 MSG_PEEK 的结果.
 */
enum parse_status parse_request(const uint8_t *buf, size_t len, struct target *out);

/*
 * 解析上游对 CONNECT 的响应, 只接受 2xx.
 * 成功时 *hdr_len 为响应头 (含结尾空行) 的长度.
 */
enum parse_status parse_connect_reply(const uint8_t *buf, size_t len, size_t *hdr_len);

#endif /* ESOCKET_SNIFF_H */
