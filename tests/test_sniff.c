#include "../src/sniff.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (! (cond)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

static enum parse_status req(const char *s, struct target *t)
{
    return parse_request((const uint8_t *) s, strlen(s), t);
}

static void test_http(void)
{
    struct target t;

    CHECK(req("CONNECT example.com:8443 HTTP/1.1\r\nHost: x\r\n\r\nTAIL", &t) == PARSE_OK);
    CHECK(t.kind == REQ_CONNECT && strcmp(t.host, "example.com") == 0 && t.port == 8443);
    CHECK(t.consume == strlen("CONNECT example.com:8443 HTTP/1.1\r\nHost: x\r\n\r\n"));

    CHECK(req("CONNECT [2001:db8::1]:443 HTTP/1.1\r\n\r\n", &t) == PARSE_OK);
    CHECK(strcmp(t.host, "2001:db8::1") == 0 && t.port == 443);

    CHECK(req("GET http://a.com:81/x HTTP/1.1\r\nHost: b.com\r\n\r\n", &t) == PARSE_OK);
    CHECK(t.kind == REQ_HTTP && strcmp(t.host, "a.com") == 0 && t.port == 81 && t.consume == 0);

    CHECK(req("GET / HTTP/1.1\r\nUser-Agent: x\r\nhOsT:  b.com \r\n\r\n", &t) == PARSE_OK);
    CHECK(strcmp(t.host, "b.com") == 0 && t.port == 80);

    /* 不完整: 需要继续等待 */
    CHECK(req("GE", &t) == PARSE_AGAIN);
    CHECK(req("GET / HTTP/1.1\r\nHost: b.com\r\n", &t) == PARSE_AGAIN);

    /* 错误输入 */
    CHECK(req("GET / HTTP/1.1\r\n\r\n", &t) == PARSE_FAIL);                   /* 无 Host */
    CHECK(req("CONNECT a.com:0 HTTP/1.1\r\n\r\n", &t) == PARSE_FAIL);         /* 端口非法 */
    CHECK(req("CONNECT a.com:99999 HTTP/1.1\r\n\r\n", &t) == PARSE_FAIL);
    CHECK(req("CONNECT a\x01.com:1 HTTP/1.1\r\n\r\n", &t) == PARSE_FAIL);     /* 控制字符 */
    CHECK(req("get / HTTP/1.1\r\n\r\n", &t) == PARSE_FAIL);
    CHECK(req("\x05\x01\x00", &t) == PARSE_FAIL);                             /* SOCKS5 */
}

/* 构造一个最小的 ClientHello, 只带 SNI 扩展 */
static size_t build_client_hello(uint8_t *out, const char *sni)
{
    size_t n = strlen(sni);
    uint8_t body[512];
    size_t b = 0;

    body[b++] = 0x03; body[b++] = 0x03;             /* client_version */
    memset(body + b, 0xaa, 32); b += 32;            /* random */
    body[b++] = 0;                                  /* session_id */
    body[b++] = 0; body[b++] = 2;                   /* cipher_suites */
    body[b++] = 0x13; body[b++] = 0x01;
    body[b++] = 1; body[b++] = 0;                   /* compression */

    size_t ext_len = 4 + 2 + 3 + n;
    body[b++] = (uint8_t) (ext_len >> 8); body[b++] = (uint8_t) ext_len;
    body[b++] = 0; body[b++] = 0;                   /* server_name */
    body[b++] = (uint8_t) ((5 + n) >> 8); body[b++] = (uint8_t) (5 + n);
    body[b++] = (uint8_t) ((3 + n) >> 8); body[b++] = (uint8_t) (3 + n);
    body[b++] = 0;                                  /* host_name */
    body[b++] = (uint8_t) (n >> 8); body[b++] = (uint8_t) n;
    memcpy(body + b, sni, n); b += n;

    size_t o = 0;
    size_t hs_len = 4 + b;
    out[o++] = 0x16; out[o++] = 0x03; out[o++] = 0x01;
    out[o++] = (uint8_t) (hs_len >> 8); out[o++] = (uint8_t) hs_len;
    out[o++] = 0x01;
    out[o++] = 0; out[o++] = (uint8_t) (b >> 8); out[o++] = (uint8_t) b;
    memcpy(out + o, body, b);
    return o + b;
}

static void test_tls(void)
{
    uint8_t hello[600];
    struct target t;
    size_t len = build_client_hello(hello, "www.baidu.com");

    CHECK(parse_request(hello, len, &t) == PARSE_OK);
    CHECK(t.kind == REQ_TLS && strcmp(t.host, "www.baidu.com") == 0 && t.port == 443);

    /* 任意截断都应当返回 AGAIN 而不是越界或误判 */
    for (size_t i = 1; i < len; i++)
        CHECK(parse_request(hello, i, &t) == PARSE_AGAIN);

    /* 内部长度字段被篡改 */
    hello[5 + 4 + 34 + 1 + 1] = 0xff;               /* cipher_suites 长度 */
    CHECK(parse_request(hello, len, &t) == PARSE_FAIL);
}

static void test_reply(void)
{
    size_t n;
    const char *ok = "HTTP/1.1 200 Connection established\r\n\r\nDATA";
    CHECK(parse_connect_reply((const uint8_t *) ok, strlen(ok), &n) == PARSE_OK);
    CHECK(n == strlen(ok) - 4);
    CHECK(parse_connect_reply((const uint8_t *) "HTTP/1.0 200 OK\r\n", 17, &n) == PARSE_AGAIN);
    CHECK(parse_connect_reply((const uint8_t *) "HTTP/1.1 403", 12, &n) == PARSE_FAIL);
    CHECK(parse_connect_reply((const uint8_t *) "SSH-2.0", 7, &n) == PARSE_FAIL);
    CHECK(parse_connect_reply((const uint8_t *) "HT", 2, &n) == PARSE_AGAIN);
}

int main(void)
{
    test_http();
    test_tls();
    test_reply();
    if (failures == 0) puts("test_sniff: all passed");
    return failures != 0;
}
