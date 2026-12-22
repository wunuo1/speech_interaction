#!/usr/bin/env bash
# 准备 TTS 资源目录。
#
#   scripts/setup_tts_res.sh                       # 软链到 /opt/tros/<TROS_DISTRO|humble>/lib/speech_agent_tts
#   scripts/setup_tts_res.sh --from /data/tts       # 软链到指定目录
#   scripts/setup_tts_res.sh --copy                 # 真拷贝一份（占磁盘，之后不依赖 /opt）
#
# 资源目录里必须有：
#   lib/libtts_sdk.so
#   resource/engine/tts/   （libaikit.so、libaikitwrapper.so、xtts30/ 音色）
#   resource/data/         （Rare_words.json）
#   logs/                  （首次联网授权后写入 device_license；缺了会自动建）
set -euo pipefail

PKG_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="${PKG_DIR}/tts_res"
MODE="link"
SRC=""

usage() {
  sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
  case "$1" in
    --copy) MODE="copy"; shift ;;
    --from) [ $# -ge 2 ] || { echo "--from 需要一个路径" >&2; exit 2; }; SRC="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "未知参数: $1（--help 看用法）" >&2; exit 2 ;;
  esac
done

if [ -z "$SRC" ]; then
  DISTRO="${TROS_DISTRO:-humble}"
  for cand in \
      "/opt/tros/${DISTRO}/lib/speech_agent_tts" \
      "/opt/tros/humble/lib/speech_agent_tts" \
      "/opt/tros/jazzy/lib/speech_agent_tts"; do
    if [ -d "$cand" ]; then SRC="$cand"; break; fi
  done
fi

if [ -z "$SRC" ] || [ ! -d "$SRC" ]; then
  cat >&2 <<EOF
找不到 TTS 资源目录。

资源包不在开源仓库里，先下载并解压（示例）：
  sudo mkdir -p /opt/speech_agent && cd /opt/speech_agent
  sudo wget https://archive.d-robotics.cc/TogetheROS/files/speech_solution/speech_agent_tts/speech_agent_tts_v1.0.0.tar.gz
  sudo tar -zxf speech_agent_tts_v1.0.0.tar.gz

已经有资源时也可以指定：
  $0 --from /opt/speech_agent/speech_agent_tts
EOF
  exit 1
fi

for f in "lib/libtts_sdk.so" "resource/engine/tts"; do
  if [ ! -e "${SRC}/${f}" ]; then
    echo "资源不完整：缺少 ${SRC}/${f}" >&2
    exit 1
  fi
done

# logs/ 只用来放首次联网授权写下的 device_license，不是发行包里必带的目录，
# 缺了就地在资源目录里建一个（软链模式下 DEST/logs 同样可见）。
if [ ! -d "${SRC}/logs" ]; then
  if [ -e "${SRC}/logs" ]; then
    echo "${SRC}/logs 已存在但不是目录，请手工处理" >&2
    exit 1
  fi
  if mkdir -p "${SRC}/logs" 2>/dev/null; then
    echo "创建目录 ${SRC}/logs"
  else
    echo "缺少 ${SRC}/logs 且创建失败（检查 ${SRC} 的写权限，必要时用 sudo 重跑）" >&2
    exit 1
  fi
fi

rm -rf "$DEST"
if [ "$MODE" = "copy" ]; then
  echo "拷贝 ${SRC} -> ${DEST}（约 120 MB）"
  cp -a "$SRC" "$DEST"
else
  echo "软链 ${DEST} -> ${SRC}"
  ln -s "$SRC" "$DEST"
fi

echo "完成。验证："
ls -la "$DEST"
"${PKG_DIR}/build/speech_chat_demo" --list-voices 2>/dev/null || true
