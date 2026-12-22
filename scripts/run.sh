#!/usr/bin/env bash
# 启动语音对话助手（自动定位包内资源；可带任意参数，例如 --mic-type 6mic）
set -e
PKG="$(cd "$(dirname "$0")/.." && pwd)"
cd "$PKG"

export SPEECH_AGENT_AUDIO_RES="$PKG/"
export SPEECH_AGENT_ASR_RES="$PKG/asr_res"
export SPEECH_AGENT_TTS_RES="$PKG/tts_res"

if [ ! -x "$PKG/build/speech_chat_demo" ]; then
  echo "还没编译：bash scripts/build.sh" >&2
  exit 1
fi

# 只检查设备占用；不采样、不写寄存器。
if [ "${MIC_GUARD:-1}" != "0" ]; then
  bash "$PKG/scripts/mic_guard.sh" "$@" || exit 1
fi

exec "$PKG/build/speech_chat_demo" "$@"
