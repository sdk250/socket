# 成品脚本

[MLKit](https://github.com/sdk250/MLKit)

# 介绍

这是一个 **`专门`** 用于百度直连的 HTTP 轻量代理。

所有流量都通过上游代理 (默认 `14.215.182.75:443`) 的 `CONNECT` 隧道转发。
程序只依赖标准 C 库和 Linux 系统调用, 单线程 epoll, 转发使用 `splice(2)` 零拷贝。

支持的接入方式:

| 接入方式 | 目标地址来源 |
| --- | --- |
| HTTP 代理 `CONNECT host:port` | 请求行 |
| HTTP 代理 `GET http://host/...` | 绝对 URI |
| 直接把 HTTP 连接指向本程序 | `Host` 头 |
| 直接把 HTTPS 连接指向本程序 | TLS ClientHello 中的 SNI |
| iptables `REDIRECT` | `SO_ORIGINAL_DST` |
| iptables `TPROXY` | socket 本地地址 (需要 root) |

# Compile

```shell
make
make test   # 单元测试 + 端到端测试, 需要 python3 和 curl
```

# Usage

```shell
./esocket -h
Usage: ./esocket [options]
  -p <PORT>        listen port (default 8080)
  -r <IP[:PORT]>   upstream proxy (default 14.215.182.75:443)
  -u <UID>         drop privileges to UID after binding
  -l               print connection log
  -d               run as daemon
  -h               show this message

# 基本使用方法
./esocket -p 8080 -l -r 14.215.182.75

curl -vx 'http://127.0.0.1:8080' 'https://4.ipw.cn/'
```

Android 推荐在 [Termux](https://github.com/termux/termux-app) 中使用。

在 Android 中快速使用 HTTP 代理的方法可以通过自带的 APN 设置, 但是跳点会很大。

# 代码结构

```
src/main.c    参数解析, 监听 socket, 守护进程
src/proxy.c   epoll 事件循环, 会话状态机, splice 转发
src/sniff.c   从首包中解析目标地址 (HTTP / TLS SNI), 解析上游 CONNECT 响应
tests/        解析器单元测试, 端到端测试 (伪造的上游代理和源站)
```

会话状态: `SNIFF` → `CONNECTING` → `TUNNEL` → `RELAY`

- `SNIFF`: 用 `MSG_PEEK` 偷看首包, 数据留在内核里, 之后原样转发; 只有发给本代理的 `CONNECT` 请求头会被读走
- `CONNECTING` / `TUNNEL`: 连接上游并完成 `CONNECT` 握手
- `RELAY`: 每个方向一个 pipe, `socket → pipe → socket` 全程 `splice`, 数据不经过用户态
