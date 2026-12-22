#!/usr/bin/env bash
# 一键自检：
#   1) 二进制不依赖 ROS2
#   2) TTS 合成 → ASR 识别 → 大模型回答（--selftest，约 60~90 秒）
#   3) 起服务：/healthz、/api/state、/api/chat、SSE 全链路
set -uo pipefail

PKG_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="$PKG_DIR/build/speech_chat_demo"
FAIL=0

[ -x "$BIN" ] || { echo "FAIL: 没找到 $BIN，先跑 scripts/build.sh"; exit 1; }

echo "== 1) 检查是否残留 ROS2 依赖 =="
if ldd "$BIN" 2>/dev/null | grep -qiE 'rclcpp|rcutils|rosidl|fastrtps|rmw|ament'; then
  echo "FAIL: 仍链接 ROS2 库："
  ldd "$BIN" | grep -iE 'rclcpp|rcutils|rosidl|fastrtps|rmw|ament'
  FAIL=1
else
  echo "PASS: 动态依赖里没有 ROS2 库"
fi

echo
echo "== 2) TTS / ASR / 大模型 自检 =="
if "$BIN" --selftest 2>&1 | tee /tmp/speech_interaction_selftest.log | tail -12; then
  grep -q '自检结果：PASS' /tmp/speech_interaction_selftest.log && echo "PASS: 自检通过" || { echo "FAIL: 自检未通过"; FAIL=1; }
else
  echo "FAIL: 自检进程失败"
  FAIL=1
fi

echo
echo "== 3) 网页 + 对话链路 =="
PORT=$(python3 - <<'PY' 2>/dev/null
import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()
PY
)
[ -n "${PORT:-}" ] || PORT=18080

"$BIN" --no-asr --no-tts --duration 75 --web-port "$PORT" > /tmp/speech_interaction_web.log 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null' EXIT

for i in $(seq 1 120); do
  sleep 0.5
  curl -s -m 1 -o /dev/null "http://127.0.0.1:${PORT}/healthz" && break
done

if [ "$(curl -s -m 3 "http://127.0.0.1:${PORT}/healthz")" = "ok" ]; then
  echo "PASS: /healthz -> ok"
else
  echo "FAIL: /healthz 无响应（见 /tmp/speech_interaction_web.log）"
  FAIL=1
fi

STATE=$(curl -s -m 3 "http://127.0.0.1:${PORT}/api/state")
echo "$STATE" | grep -q '"ok":true' && echo "PASS: /api/state 正常" || { echo "FAIL: /api/state 异常"; FAIL=1; }

# SSE 起一个后台收集
timeout 45 curl -sN "http://127.0.0.1:${PORT}/api/events" > /tmp/speech_interaction_sse.log 2>&1 &
SSE_PID=$!
sleep 1

curl -s -m 5 -X POST "http://127.0.0.1:${PORT}/api/chat" \
  -H 'Content-Type: application/json' -d '{"text":"用一句话介绍你自己"}' | grep -q '"ok":true' \
  && echo "PASS: /api/chat 已受理" || { echo "FAIL: /api/chat 失败"; FAIL=1; }

for i in $(seq 1 40); do
  sleep 0.5
  grep -q '"kind":"asst_done"' /tmp/speech_interaction_sse.log && break
done
if grep -q '"kind":"asst_done"' /tmp/speech_interaction_sse.log; then
  echo "PASS: SSE 收到完整回复"
  grep '"kind":"asst_done"' /tmp/speech_interaction_sse.log | tail -1 | cut -c1-200
else
  echo "FAIL: 没等到 asst_done（见 /tmp/speech_interaction_sse.log）"
  FAIL=1
fi

kill "$SSE_PID" 2>/dev/null
kill "$PID" 2>/dev/null
wait "$PID" 2>/dev/null

echo
if [ "$FAIL" = 0 ]; then echo "== 全部通过 =="; else echo "== 有失败项 =="; fi
exit "$FAIL"
