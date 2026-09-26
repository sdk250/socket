#define _GNU_SOURCE
#include "sniff.h"

#include <string.h>
#include <strings.h>

/* ============================================================
 *  通用工具
 * ============================================================ */

/* 主机名只允许可见 ASCII, 防止把 \r\n 等注入到发往上游的 CONNECT 请求中 */
static int host_valid(const char *s, size_t n)
{
    if (n == 0 || n >= HOST_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char) s[i];
        if (c <= 0x20 || c >= 0x7f || c == '/' || c == '@') return 0;
    }
    return 1;
}

static int parse_port(const char *s, size_t n, uint16_t *out)
{
    if (n == 0 || n > 5) return 0;
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10 + (unsigned) (s[i] - '0');
    }
    if (v == 0 || v > 65535) return 0;
    *out = (uint16_t) v;
    return 1;
}

/*
 * 解析 "host", "host:port", "[v6]", "[v6]:port".
 * IPv6 地址保存时不带方括号, 由使用方在需要时加上.
 */
static int split_authority(const char *s, size_t n, uint16_t def_port, struct target *t)
{
    const char *host = s;
    size_t host_len;
    const char *rest;

    if (n > 0 && s[0] == '[') {
        const char *rb = memchr(s, ']', n);
        if (rb == NULL) return 0;
        host = s + 1;
        host_len = (size_t) (rb - host);
        rest = rb + 1;
    } else {
        const char *colon = memchr(s, ':', n);
        host_len = colon ? (size_t) (colon - s) : n;
        rest = s + host_len;
    }

    size_t rest_len = (size_t) (s + n - rest);
    if (rest_len == 0) {
        t->port = def_port;
    } else if (rest[0] != ':' || ! parse_port(rest + 1, rest_len - 1, &t->port)) {
        return 0;
    }

    if (! host_valid(host, host_len)) return 0;
    memcpy(t->host, host, host_len);
    t->host[host_len] = '\0';
    return 1;
}

/* ============================================================
 *  HTTP
 * ============================================================ */

/* 请求方法: 1~16 个大写字母后跟一个空格 */
static int looks_like_http(const uint8_t *buf, size_t len)
{
    size_t i = 0;
    for (; i < len && i < 16; i++) {
        if (buf[i] == ' ') return i > 0;
        if (buf[i] < 'A' || buf[i] > 'Z') return 0;
    }
    /* 数据还不够判断时先当作 HTTP, 由后续逻辑等待更多数据 */
    return i == len;
}

/* 在请求头中查找 Host 字段, 范围为 [p, end) */
static int find_host_header(const char *p, const char *end, const char **val, size_t *val_len)
{
    while (p < end) {
        const char *eol = memmem(p, (size_t) (end - p), "\r\n", 2);
        if (eol == NULL) eol = end;

        if ((size_t) (eol - p) > 5 && strncasecmp(p, "host:", 5) == 0) {
            const char *v = p + 5;
            const char *e = eol;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
            *val = v;
            *val_len = (size_t) (e - v);
            return 1;
        }
        p = eol + 2;
    }
    return 0;
}

static enum parse_status parse_http(const uint8_t *buf, size_t len, struct target *t)
{
    const char *s = (const char *) buf;
    const char *hdr_end = memmem(s, len, "\r\n\r\n", 4);
    if (hdr_end == NULL) return PARSE_AGAIN;

    /* 请求行: METHOD SP TARGET SP VERSION */
    const char *line_end = memmem(s, (size_t) (hdr_end + 2 - s), "\r\n", 2);
    const char *sp1 = memchr(s, ' ', (size_t) (line_end - s));
    if (sp1 == NULL) return PARSE_FAIL;
    const char *uri = sp1 + 1;
    const char *sp2 = memchr(uri, ' ', (size_t) (line_end - uri));
    if (sp2 == NULL) return PARSE_FAIL;
    size_t uri_len = (size_t) (sp2 - uri);

    if (sp1 - s == 7 && memcmp(s, "CONNECT", 7) == 0) {
        t->kind = REQ_CONNECT;
        t->consume = (size_t) (hdr_end + 4 - s);
        return split_authority(uri, uri_len, 443, t) ? PARSE_OK : PARSE_FAIL;
    }

    t->kind = REQ_HTTP;
    t->consume = 0;

    /* 代理形式的绝对 URI 优先: GET http://host[:port]/path HTTP/1.1 */
    if (uri_len > 7 && strncasecmp(uri, "http://", 7) == 0) {
        const char *a = uri + 7;
        const char *a_end = memchr(a, '/', (size_t) (sp2 - a));
        if (a_end == NULL) a_end = sp2;
        return split_authority(a, (size_t) (a_end - a), 80, t) ? PARSE_OK : PARSE_FAIL;
    }

    const char *host;
    size_t host_len;
    if (! find_host_header(line_end + 2, hdr_end + 2, &host, &host_len)) return PARSE_FAIL;
    return split_authority(host, host_len, 80, t) ? PARSE_OK : PARSE_FAIL;
}

/* ============================================================
 *  TLS ClientHello / SNI
 * ============================================================ */

/* 带边界检查的只读游标, 任何越界读取都会让 ok 变为 0 */
struct cursor {
    const uint8_t *p;
    const uint8_t *end;
    int ok;
};

static const uint8_t *cur_take(struct cursor *c, size_t n)
{
    if (! c->ok || (size_t) (c->end - c->p) < n) {
        c->ok = 0;
        return NULL;
    }
    const uint8_t *r = c->p;
    c->p += n;
    return r;
}

static unsigned cur_u8(struct cursor *c)
{
    const uint8_t *p = cur_take(c, 1);
    return p ? p[0] : 0;
}

static unsigned cur_u16(struct cursor *c)
{
    const uint8_t *p = cur_take(c, 2);
    return p ? (unsigned) (p[0] << 8 | p[1]) : 0;
}

/* 从当前位置切出长度为 n 的子游标 */
static struct cursor cur_sub(struct cursor *c, size_t n)
{
    const uint8_t *p = cur_take(c, n);
    struct cursor sub = { p, p ? p + n : NULL, p != NULL };
    return sub;
}

static enum parse_status parse_tls(const uint8_t *buf, size_t len, struct target *t)
{
    /* Record 头: type(1) version(2) length(2) */
    if (len < 5) return PARSE_AGAIN;
    if (buf[1] != 0x03) return PARSE_FAIL;
    size_t rec_len = (size_t) (buf[3] << 8 | buf[4]);
    if (len < 5 + rec_len) return PARSE_AGAIN;

    struct cursor c = { buf + 5, buf + 5 + rec_len, 1 };

    /* Handshake 头: type(1) length(3), 只接受 ClientHello */
    if (cur_u8(&c) != 0x01) return PARSE_FAIL;
    cur_take(&c, 3);

    cur_take(&c, 2 + 32);                 /* client_version + random */
    cur_take(&c, cur_u8(&c));             /* session_id */
    cur_take(&c, cur_u16(&c));            /* cipher_suites */
    cur_take(&c, cur_u8(&c));             /* compression_methods */
    struct cursor exts = cur_sub(&c, cur_u16(&c));

    while (exts.ok && exts.p < exts.end) {
        unsigned type = cur_u16(&exts);
        struct cursor ext = cur_sub(&exts, cur_u16(&exts));
        if (type != 0x0000) continue;     /* 只关心 server_name */

        struct cursor list = cur_sub(&ext, cur_u16(&ext));
        while (list.ok && list.p < list.end) {
            unsigned name_type = cur_u8(&list);
            size_t name_len = cur_u16(&list);
            const uint8_t *name = cur_take(&list, name_len);
            if (name != NULL && name_type == 0 && host_valid((const char *) name, name_len)) {
                memcpy(t->host, name, name_len);
                t->host[name_len] = '\0';
                t->port = 443;
                t->kind = REQ_TLS;
                t->consume = 0;
                return PARSE_OK;
            }
        }
        return PARSE_FAIL;
    }
    /* 没有 SNI 就无法知道目标 */
    return PARSE_FAIL;
}

/* ============================================================
 *  对外接口
 * ============================================================ */

enum parse_status parse_request(const uint8_t *buf, size_t len, struct target *out)
{
    if (len == 0) return PARSE_AGAIN;
    memset(out, 0, sizeof(*out));
    if (buf[0] == 0x16) return parse_tls(buf, len, out);
    if (looks_like_http(buf, len)) return parse_http(buf, len, out);
    return PARSE_FAIL;
}

enum parse_status parse_connect_reply(const uint8_t *buf, size_t len, size_t *hdr_len)
{
    const char *s = (const char *) buf;
    /* "HTTP/1.x 2" 共 10 字节, 可以在收全响应头之前就发现错误 */
    size_t n = len < 10 ? len : 10;
    if (memcmp(s, "HTTP/1.", n < 7 ? n : 7) != 0) return PARSE_FAIL;
    if (n >= 9 && s[8] != ' ') return PARSE_FAIL;
    if (n >= 10 && s[9] != '2') return PARSE_FAIL;

    const char *end = memmem(s, len, "\r\n\r\n", 4);
    if (end == NULL) return PARSE_AGAIN;
    *hdr_len = (size_t) (end + 4 - s);
    return PARSE_OK;
}
