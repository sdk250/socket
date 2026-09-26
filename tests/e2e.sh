#!/usr/bin/env bash
# 端到端测试: curl -> esocket -> fake_upstream (CONNECT) -> origin
set -u

cd "$(dirname "$0")"
BIN=../esocket
WORK=$(mktemp -d)
EP=18080        # esocket
UP=18443        # fake upstream
ORIGIN=18081    # origin
PIDS=()
FAILED=0

cleanup() {
    kill "${PIDS[@]}" 2>/dev/null
    wait 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT

pass() { echo "  ok   $1"; }
fail() { echo "  FAIL $1"; FAILED=1; }

wait_port() {
    for _ in $(seq 50); do
        (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null && return 0
        sleep 0.1
    done
    echo "port $1 not ready"; exit 1
}

head -c $((32 * 1024 * 1024)) /dev/urandom > "$WORK/big"
WANT=$(sha256sum < "$WORK/big" | cut -d' ' -f1)

python3 origin.py $ORIGIN "$WORK/big" & PIDS+=($!)
python3 fake_upstream.py $UP "$WORK/upstream.log" & PIDS+=($!)
$BIN -p $EP -r 127.0.0.1:$UP -l 2>"$WORK/esocket.log" >/dev/null & ESOCKET=$!; PIDS+=($ESOCKET)
wait_port $ORIGIN; wait_port $UP; wait_port $EP

FD_BASE=$(ls /proc/$ESOCKET/fd | wc -l)
URL=http://127.0.0.1:$ORIGIN/big

echo "e2e:"

# 1. CONNECT 隧道下载 32MB, 校验内容
GOT=$(curl -sf -p -x http://127.0.0.1:$EP $URL | sha256sum | cut -d' ' -f1)
[ "$GOT" = "$WANT" ] && pass "CONNECT download 32MB" || fail "CONNECT download 32MB"

# 2. 普通 HTTP 代理 (绝对 URI)
GOT=$(curl -sf -x http://127.0.0.1:$EP $URL | sha256sum | cut -d' ' -f1)
[ "$GOT" = "$WANT" ] && pass "HTTP proxy download" || fail "HTTP proxy download"

# 3. 上传方向
GOT=$(curl -sf -p -x http://127.0.0.1:$EP --data-binary @"$WORK/big" $URL)
[ "$GOT" = "$WANT" ] && pass "CONNECT upload 32MB" || fail "CONNECT upload 32MB"

# 4. 无代理配置, 直接把连接指向 esocket, 靠 Host 头嗅探
GOT=$(curl -sf --connect-to h.test:$ORIGIN:127.0.0.1:$EP http://h.test:$ORIGIN/ | sha256sum | cut -d' ' -f1)
[ "$GOT" = "$WANT" ] && pass "sniff Host header" || fail "sniff Host header"

# 5. TLS 直接指向 esocket, 靠 SNI 嗅探 (上游连不上 443, 只检查目标是否正确)
curl -s -m 3 --connect-to sni.test:443:127.0.0.1:$EP https://sni.test/ >/dev/null 2>&1
grep -qx "sni.test:443" "$WORK/upstream.log" && pass "sniff TLS SNI" || fail "sniff TLS SNI"

# 6. 并发
PAR=()
for i in $(seq 20); do
    (curl -sf -p -x http://127.0.0.1:$EP $URL | sha256sum | cut -d' ' -f1 > "$WORK/par.$i") &
    PAR+=($!)
done
wait "${PAR[@]}"
BAD=$(cat "$WORK"/par.* | grep -cvx "$WANT")
[ "$BAD" = 0 ] && pass "20 parallel downloads" || fail "20 parallel downloads ($BAD bad)"

# 7. 上游拒绝 / 垃圾输入 不应影响进程
curl -s -m 3 -p -x http://127.0.0.1:$EP http://127.0.0.1:1/ >/dev/null 2>&1
(exec 3<>/dev/tcp/127.0.0.1/$EP; printf 'garbage\x00\x01\r\n\r\n' >&3; cat <&3 >/dev/null) 2>/dev/null
kill -0 $ESOCKET 2>/dev/null && pass "survives refused / garbage" || fail "survives refused / garbage"

# 8. 所有连接结束后 fd 数量回到初始值
sleep 0.5
FD_NOW=$(ls /proc/$ESOCKET/fd | wc -l)
[ "$FD_NOW" = "$FD_BASE" ] && pass "no fd leak ($FD_NOW)" || fail "fd leak: $FD_BASE -> $FD_NOW"

# 9. SIGTERM 正常退出
kill -TERM $ESOCKET; wait $ESOCKET; RC=$?
[ $RC = 0 ] && pass "graceful SIGTERM" || fail "SIGTERM exit code $RC"

[ $FAILED = 0 ] || { echo "--- esocket log"; cat "$WORK/esocket.log"; }
exit $FAILED
