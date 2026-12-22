#!/usr/bin/env bash
# 麦阵（两颗 ES7210）寄存器体检 + 修复。
#
# ⚠ 重要：这个脚本**故意不重绑驱动**。
#   实测 `echo ... > /sys/bus/platform/drivers/asoc-hobot-card/{unbind,bind}`
#   或重绑 i2c 上的 codec，会把 ES7210 送进"寄存器全对、输出全是直流垃圾"的
#   锁死态，而且之后软复位/warm reboot 都救不回来，只能断电上电。
#
# 它能修的：驱动在每次 snd_pcm_start 时把 PGA 写回 0 dB、第二颗芯片的
#           MODE_CONFIG(0x08) 停成复位默认值 0x10（ch4~ch7 变垃圾）。
# 它修不了的：上面说的锁死态 —— 量出来会告诉你该断电。
#
# 用法：sudo bash scripts/codec_reset.sh
set -u

BUS=5
CHIPS="0x40 0x42"
PGA_REGS="43 44 45 46"
PGA_VALUE=0x1e   # 14 × 3 dB = 42 dB
MODE_REG=08
MODE_VALUE=0xbc  # slave + TDM 8 slot
DEV=plughw:0,1

info() { printf '[codec-fix] %s\n' "$*"; }

# 0) 采集被占用时先按正常信号收程序（不要 kill -9：会留下坏状态）
if pgrep -f "speech_chat_demo" >/dev/null 2>&1; then
  info "停掉正在跑的 demo（SIGTERM）"
  pkill -TERM -f "speech_chat_demo" || true
  sleep 3
fi

# 1) 只改寄存器，不碰驱动
fixed=0
for chip in $CHIPS; do
  cur=$(i2cget -y -f "$BUS" "$chip" "0x$MODE_REG" 2>/dev/null || echo "")
  if [ -n "$cur" ] && [ "$cur" != "$MODE_VALUE" ]; then
    i2cset -y -f "$BUS" "$chip" "0x$MODE_REG" "$MODE_VALUE" 2>/dev/null && fixed=$((fixed + 1))
    info "$chip MODE_CONFIG $cur → $MODE_VALUE"
  fi
  for r in $PGA_REGS; do
    cur=$(i2cget -y -f "$BUS" "$chip" "0x$r" 2>/dev/null || echo "")
    if [ -n "$cur" ] && [ "$cur" != "$PGA_VALUE" ]; then
      i2cset -y -f "$BUS" "$chip" "0x$r" "$PGA_VALUE" 2>/dev/null && fixed=$((fixed + 1))
      info "$chip PGA 0x$r $cur → $PGA_VALUE"
    fi
  done
done
[ "$fixed" -eq 0 ] && info "寄存器都正常，不用修"

# 2) 量 8 路，判定"健康 / 只有几路活 / 锁死"
info "量 8 路电平（1 秒）…"
python3 - "$DEV" <<'PY'
import subprocess, sys, tempfile, wave, struct, math, time

dev = sys.argv[1]
path = tempfile.mktemp(suffix='.wav')
try:
    ok = False
    for _ in range(4):   # 上一次采集被 -9 掉之后，第一次打开偶尔会卡住
        try:
            r = subprocess.run(['arecord', '-D', dev, '-f', 'S16_LE', '-r', '16000',
                                '-c', '8', '-d', '1', path], capture_output=True, timeout=15)
            rc = r.returncode
        except subprocess.TimeoutExpired:
            rc = -1
            subprocess.run(['pkill', '-9', 'arecord'])
        if rc == 0:
            ok = True
            break
        time.sleep(1.5)
    if not ok:
        raise RuntimeError('arecord 连续 4 次失败/超时（设备可能被别的进程占着）')

    w = wave.open(path)
    n, ch = w.getnframes(), w.getnchannels()
    data = w.readframes(n)
    a = struct.unpack('<%dh' % (len(data) // 2), data)
    fr = [a[i * ch:(i + 1) * ch] for i in range(n)]
    db, dc = [], []
    for k in range(ch):
        v = [f[k] for f in fr]
        m = sum(v) / len(v)
        ac = [x - m for x in v]
        dc.append(m)
        db.append(20 * math.log10(math.sqrt(sum(x * x for x in ac) / len(ac)) / 32768 + 1e-12))
    print('[codec-fix] 8ch 电平: ' + ' '.join('ch%d=%.0f' % (k, db[k]) for k in range(ch)) + ' dB')
    print('[codec-fix] 8ch 直流: ' + ' '.join('ch%d=%.0f' % (k, dc[k]) for k in range(ch)))

    n_dc = sum(1 for k in range(6) if abs(dc[k]) > 300)
    live = sum(1 for k in range(6) if db[k] > -70 and abs(dc[k]) <= 300)
    if n_dc >= 6:
        print('[codec-fix] ✗ 锁死态：6 路都是几百上千的直流，ES7210 在吐垃圾。')
        print('[codec-fix]   寄存器/驱动都正常、改 PGA 也没反应 —— 只能断电上电（拔电源等 5 秒再上电）。')
    elif live < 6:
        print('[codec-fix] △ 只有 %d 路是正常声音：查麦阵排线/overlay，或看是不是只有第二颗芯片没进 TDM 模式。' % live)
    else:
        print('[codec-fix] ✓ 采集链路正常（6 路都在正常环境声电平）')
except Exception as e:
    print('[codec-fix] 采集失败：%s' % e)
PY
