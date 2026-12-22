#!/usr/bin/env bash
# 麦阵（两颗 ES7210）的 MIC PGA 看门狗。
#
# 为什么需要它：
#   驱动每次 snd_pcm_start 都会重写初始化表，第二颗 ES7210（i2c-5 上 0x42）的
#   MIC PGA 被留在 0x10（6 dB），第一颗是 0x1e（42 dB）→ ch4~ch7 比 ch0~ch3
#   小 36 dB，看着像"这两路没信号"。实测把 0x42 的 0x43~0x46 改成 0x1e 后
#   ch4/ch5 立刻从 -70 dB 回到 -41 dB。
#   所以必须 0.1 s 轮询、先读后比，只有不一致才写。
#
# 【重要】绝对不要动 MODE_CONFIG(0x08)：
#   驱动 probe 写的是 0x10，这是对的。之前本脚本把它"纠正"成 0xbc，结果 0x08
#   高半字节是分频/帧长，0xbc(=11) 会让采集流变成"每 11 帧才有 1 帧有效数据"
#   （有效采样率 1454 Hz），8 路音频全变成垃圾，ASR 几乎识别不出任何东西，
#   而且断电重启也会因为本服务开机就把它改回错值而复现。
#   现场数据：0x08 高半字节 3/5/7/8/9/11/13 → 数据周期 3/5/7/8/9/11/13 帧。
#
# 另外：芯片被写进大直流（8 路恒定大偏移、rms 掉到 -20 dB 那一档）时，
#   软复位可以救回来、不必断电：
#     i2cset -y -f 5 0x40 0x00 0x3f; i2cset -y -f 5 0x40 0x00 0x41   # 0x42 同理
#
# 用法（需要 root）：
#   sudo bash scripts/es7210_gain.sh install    # 装成开机自启的 systemd 服务
#   sudo bash scripts/es7210_gain.sh status     # 看服务和当前寄存器
#   sudo bash scripts/es7210_gain.sh uninstall  # 卸载
set -e

SERVICE_NAME=es7210-gain
SERVICE_FILE=/etc/systemd/system/${SERVICE_NAME}.service
SCRIPT_FILE=/usr/local/sbin/es7210-gain
I2C_BUS=5
CHIPS="0x40 0x42"
PGA_REGS="43 44 45 46"
PGA_VALUE=0x1e      # 低 4 位 = 14 → PIC PGA 14 × 3 dB = 42 dB（两颗一致）

usage() {
  sed -n '2,28p' "$0" | sed 's/^# \{0,1\}//'
  exit 1
}

install_service() {
  cat > "${SCRIPT_FILE}" <<'EOS'
#!/bin/sh
# 由 scripts/es7210_gain.sh 安装：只校验两颗 ES7210 的 MIC PGA（0x43~0x46 = 0x1e）。
# 不动 MODE_CONFIG(0x08)——那个值必须是驱动写的 0x10。
BUS=5
CHIPS="0x40 0x42"
PGA_REGS="43 44 45 46"
PGA_VALUE=0x1e
while :; do
  for chip in $CHIPS; do
    for r in $PGA_REGS; do
      cur=$(i2cget -f -y "$BUS" "$chip" "0x$r" 2>/dev/null || echo "")
      if [ -n "$cur" ] && [ "$cur" != "$PGA_VALUE" ]; then
        if i2cset -f -y "$BUS" "$chip" "0x$r" "$PGA_VALUE" 2>/dev/null; then
          echo "es7210-gain: $chip PGA 0x$r $cur → $PGA_VALUE（42 dB）"
        fi
      fi
    done
  done
  sleep 0.1
done
EOS
  chmod 755 "${SCRIPT_FILE}"

  cat > "${SERVICE_FILE}" <<EOS
[Unit]
Description=ES7210 mic PGA watchdog (0x43-0x46 = 42 dB on both chips)
After=sound.target
StartLimitIntervalSec=0

[Service]
Type=simple
ExecStart=${SCRIPT_FILE}
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOS

  systemctl daemon-reload
  systemctl enable --now "${SERVICE_NAME}.service"
  sleep 1
  systemctl --no-pager --lines=5 status "${SERVICE_NAME}.service" || true
  echo
  echo "已安装：${SERVICE_FILE}"
  echo "运行脚本：${SCRIPT_FILE}"
}

uninstall_service() {
  systemctl disable --now "${SERVICE_NAME}.service" 2>/dev/null || true
  rm -f "${SERVICE_FILE}" "${SCRIPT_FILE}"
  systemctl daemon-reload
  echo "已卸载 ${SERVICE_NAME}"
}

show_status() {
  systemctl --no-pager --lines=3 status "${SERVICE_NAME}.service" 2>/dev/null || echo "服务未安装"
  echo
  for chip in ${CHIPS}; do
    printf "ES7210 %s: mode(0x08)=%s " "$chip" "$(i2cget -f -y ${I2C_BUS} $chip 0x08 2>/dev/null)"
    for r in ${PGA_REGS}; do printf "pga(0x%s)=%s " "$r" "$(i2cget -f -y ${I2C_BUS} $chip 0x$r 2>/dev/null)"; done
    echo
  done
}

case "${1:-}" in
  install) install_service ;;
  uninstall) uninstall_service ;;
  status) show_status ;;
  *) usage ;;
esac
