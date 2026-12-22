#!/usr/bin/env bash
# 只查设备占用，不打开 PCM、不写 I2C。其它 ALSA 别名由正式打开时判断。
set -u
dev=plughw:0,1
while (($#)); do
  case "$1" in
    --mic) dev=${2:-}; shift ;;
    --help|--say|--wav|--selftest|--asr-bench) exit 0 ;;
  esac
  shift
done
if [[ $dev =~ ^(plug)?hw:([0-9]+),([0-9]+)$ ]] && command -v fuser >/dev/null; then
  pcm="/dev/snd/pcmC${BASH_REMATCH[2]}D${BASH_REMATCH[3]}c"
  if fuser -s "$pcm"; then
    echo "[guard] $dev 正被占用，请等待上一实例完全退出。" >&2
    exit 1
  fi
fi
exit 0
