#!/usr/bin/env python3
"""测试用的上游 HTTP CONNECT 代理.

接受 CONNECT host:port, 把目标记录到日志文件, 然后一律连接 127.0.0.1:port.
用法: fake_upstream.py <listen_port> <log_file>
"""
import asyncio
import sys


async def pipe(reader, writer):
    try:
        while data := await reader.read(65536):
            writer.write(data)
            await writer.drain()
        writer.write_eof()
    except (ConnectionError, OSError):
        writer.close()


async def handle(reader, writer, log):
    try:
        head = await reader.readuntil(b"\r\n\r\n")
    except asyncio.IncompleteReadError:
        writer.close()
        return
    method, target, _ = head.split(b"\r\n", 1)[0].decode().split(" ")
    if method != "CONNECT":
        writer.write(b"HTTP/1.1 405 Method Not Allowed\r\n\r\n")
        writer.close()
        return
    with open(log, "a") as f:
        f.write(target + "\n")
    port = int(target.rsplit(":", 1)[1])
    try:
        r2, w2 = await asyncio.open_connection("127.0.0.1", port)
    except OSError:
        writer.write(b"HTTP/1.1 502 Bad Gateway\r\n\r\n")
        writer.close()
        return
    writer.write(b"HTTP/1.1 200 Connection established\r\n\r\n")
    await asyncio.gather(pipe(reader, w2), pipe(r2, writer))
    writer.close()
    w2.close()


async def main():
    port, log = int(sys.argv[1]), sys.argv[2]
    server = await asyncio.start_server(lambda r, w: handle(r, w, log), "127.0.0.1", port)
    async with server:
        await server.serve_forever()


asyncio.run(main())
