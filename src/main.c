#define _GNU_SOURCE
#include "proxy.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define DEFAULT_UPSTREAM "14.215.182.75"
#define DEFAULT_UPSTREAM_PORT 443
#define DEFAULT_LISTEN_PORT 8080

static void usage(const char *prog, int code)
{
    fprintf(code ? stderr : stdout,
        "Usage: %s [options]\n"
        "  -p <PORT>        listen port (default %d)\n"
        "  -r <IP[:PORT]>   upstream proxy (default " DEFAULT_UPSTREAM ":%d)\n"
        "  -u <UID>         drop privileges to UID after binding\n"
        "  -l               print connection log\n"
        "  -d               run as daemon\n"
        "  -h               show this message\n",
        prog, DEFAULT_LISTEN_PORT, DEFAULT_UPSTREAM_PORT);
    exit(code);
}

static int parse_u16(const char *s, uint16_t *out)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0' || v <= 0 || v > 65535) return -1;
    *out = (uint16_t) v;
    return 0;
}

/* 解析 "IP" 或 "IP:PORT" */
static int parse_upstream(const char *arg, struct sockaddr_in *addr)
{
    char ip[INET_ADDRSTRLEN];
    uint16_t port = DEFAULT_UPSTREAM_PORT;
    const char *colon = strchr(arg, ':');
    size_t ip_len = colon ? (size_t) (colon - arg) : strlen(arg);

    if (ip_len >= sizeof(ip)) return -1;
    memcpy(ip, arg, ip_len);
    ip[ip_len] = '\0';
    if (colon && parse_u16(colon + 1, &port) != 0) return -1;

    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons(port);
    return inet_pton(AF_INET, ip, &addr->sin_addr) == 1 ? 0 : -1;
}

static int listen_on(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    /* 接收 TPROXY 流量, 需要 CAP_NET_ADMIN; 失败不影响普通代理功能 */
    setsockopt(fd, SOL_IP, IP_TRANSPARENT, &on, sizeof(on));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0 ||
        listen(fd, SOMAXCONN) != 0) {
        fprintf(stderr, "listen on port %u: ", port);
        perror(NULL);
        close(fd);
        return -1;
    }
    return fd;
}

/* 标准输入输出重定向到 /dev/null, 而不是直接 close:
 * 否则 fd 0/1 会被之后的 socket 复用, printf 会把日志写进连接里 */
static void daemonize(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(EXIT_FAILURE);
    }
    if (pid > 0) {
        printf("daemon started, pid %d\n", pid);
        exit(EXIT_SUCCESS);
    }
    setsid();
    int null = open("/dev/null", O_RDWR);
    if (null >= 0) {
        dup2(null, STDIN_FILENO);
        dup2(null, STDOUT_FILENO);
        if (null > STDERR_FILENO) close(null);
    }
}

static void on_signal(int sig)
{
    (void) sig;
    proxy_stop = 1;
}

int main(int argc, char **argv)
{
    struct proxy_config cfg = { .listen_port = DEFAULT_LISTEN_PORT };
    const char *uid = NULL;
    bool daemon_mode = false;
    int opt;

    parse_upstream(DEFAULT_UPSTREAM, &cfg.upstream);

    while ((opt = getopt(argc, argv, "p:r:u:ldh")) != -1) {
        switch (opt) {
        case 'p':
            if (parse_u16(optarg, &cfg.listen_port) != 0) usage(argv[0], EXIT_FAILURE);
            break;
        case 'r':
            if (parse_upstream(optarg, &cfg.upstream) != 0) {
                fprintf(stderr, "invalid upstream: %s\n", optarg);
                exit(EXIT_FAILURE);
            }
            break;
        case 'u':
            uid = optarg;
            break;
        case 'l':
            cfg.verbose = true;
            break;
        case 'd':
            daemon_mode = true;
            break;
        case 'h':
            usage(argv[0], EXIT_SUCCESS);
            break;
        default:
            usage(argv[0], EXIT_FAILURE);
        }
    }

    int listen_fd = listen_on(cfg.listen_port);
    if (listen_fd < 0) return EXIT_FAILURE;

    /* 绑定端口之后再降权, 否则无法监听特权端口或设置 IP_TRANSPARENT */
    if (uid && setuid((uid_t) atoi(uid)) != 0) {
        perror("setuid");
        return EXIT_FAILURE;
    }

    char up[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &cfg.upstream.sin_addr, up, sizeof(up));
    printf("listening on 0.0.0.0:%u, upstream %s:%u\n",
           cfg.listen_port, up, ntohs(cfg.upstream.sin_port));
    fflush(stdout);

    if (daemon_mode) daemonize();

    /* 不设置 SA_RESTART, 让 epoll_wait 被信号打断后检查退出标志 */
    struct sigaction sa = { .sa_handler = on_signal };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int rc = proxy_run(listen_fd, &cfg);
    close(listen_fd);
    return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
