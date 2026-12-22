#!/usr/bin/env bash
# 创建一个指向官方 ASR 资源包的 asr_res 软链（或直接拷贝）。
#
#   scripts/setup_asr_res.sh                     # 自动探测 /opt/tros/<distro>/lib/speech_agent_asr
#   scripts/setup_asr_res.sh /path/to/speech_agent_asr
#   scripts/setup_asr_res.sh --copy /path/to/dir # 真拷贝（约 700MB，完全独立于 /opt）
#
# 资源包内容（官方 speech_agent_asr_v1.2.0.tar.gz 解压后）：
#   lib/libasr_sdk.so  resource/engine/...  logs/device_license
set -euo pipefail

PKG_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$PKG_DIR/asr_res"

MODE="link"
if [ "${1:-}" = "--copy" ]; then
  MODE="copy"
  shift
fi

SRC="${1:-}"
if [ -z "$SRC" ]; then
  for cand in \
    "/opt/tros/${TROS_DISTRO:-humble}/lib/speech_agent_asr" \
    "/opt/tros/humble/lib/speech_agent_asr"; do
    if [ -f "$cand/lib/libasr_sdk.so" ] && [ -d "$cand/resource/engine/asr" ]; then
      SRC="$cand"
      break
    fi
  done
fi

if [ -z "$SRC" ]; then
  echo "没找到 ASR 资源包，先下载解压（约 600 MB）：" >&2
  echo "  sudo mkdir -p /opt/speech_agent && cd /opt/speech_agent" >&2
  echo "  sudo wget https://archive.d-robotics.cc/TogetheROS/files/speech_solution/speech_agent_asr/speech_agent_asr_v1.2.0.tar.gz" >&2
  echo "  sudo tar -zxf speech_agent_asr_v1.2.0.tar.gz" >&2
  echo "然后用本脚本指定目录： scripts/setup_asr_res.sh /opt/speech_agent/speech_agent_asr" >&2
  exit 1
fi

if [ ! -f "$SRC/lib/libasr_sdk.so" ] || [ ! -d "$SRC/resource/engine/asr" ]; then
  echo "不是有效的 ASR 资源目录（缺 lib/libasr_sdk.so 或 resource/engine/asr）: $SRC" >&2
  exit 1
fi

if [ "$MODE" = "copy" ]; then
  echo "拷贝 $SRC -> $DEST （约 700MB，请确认磁盘空间）"
  rm -rf "$DEST"
  cp -a "$SRC" "$DEST"
else
  rm -f "$DEST"
  ln -s "$SRC" "$DEST"
  echo "已创建软链: $DEST -> $SRC"
fi

echo "验证: $DEST/lib/libasr_sdk.so 与 $DEST/resource/engine/auth/libauth.so"
ls -ld "$DEST" "$DEST/lib/libasr_sdk.so" "$DEST/resource/engine/auth/libauth.so"
