#!/usr/bin/env bash
# 查看 / 设置板载 ES8156（card0）DAC 音量。
#
#   scripts/audio_volume.sh            # 查看当前值
#   scripts/audio_volume.sh 192        # 0 dB（推荐上限，出厂状态是 152 = -20 dB）
#   scripts/audio_volume.sh max        # 192（同 0 dB）
#   scripts/audio_volume.sh 200        # +4 dB，可能开始失真
#   scripts/audio_volume.sh 255        # +31.5 dB，基本必失真，仅应急
#
# 说明：DAC 的 TLV 是 -96 dB 起步、0.5 dB 步进，所以 0 dB 对应 192。
# 设置后会执行 alsactl store，重启仍然生效。
set -euo pipefail

CARD="${CARD:-0}"
VALUE="${1:-}"

get_value() {
  amixer -c "$CARD" cget numid=8 2>/dev/null | awk -F= '/: values=/{print $2; exit}'
}

show() {
  local v db
  v="$(get_value)"
  if [ -z "$v" ]; then
    echo "card${CARD} 没有 DAC Playback Volume（声卡不存在？aplay -l 看一下）" >&2
    exit 1
  fi
  db="$(awk -v v="$v" 'BEGIN{printf "%.1f", -96 + v*0.5}')"
  echo "card${CARD} DAC Playback Volume = ${v} (${db} dB)；0 dB = 192，出厂默认 152 (-20 dB)"
}

case "$VALUE" in
  "")
    show
    ;;
  max)
    amixer -c "$CARD" cset numid=8 192 >/dev/null
    alsactl store >/dev/null 2>&1 || echo "警告：alsactl store 失败，重启后会恢复旧值" >&2
    show
    ;;
  ''|*[!0-9]*)
    echo "用法: $0 [0-255|max]" >&2
    exit 2
    ;;
  *)
    if [ "$VALUE" -gt 255 ]; then
      echo "取值范围 0~255（192 = 0 dB）" >&2
      exit 2
    fi
    amixer -c "$CARD" cset numid=8 "$VALUE" >/dev/null
    alsactl store >/dev/null 2>&1 || echo "警告：alsactl store 失败，重启后会恢复旧值" >&2
    show
    ;;
esac
