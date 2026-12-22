#!/usr/bin/env bash
# 打交付包：dist/speech_interaction-<版本>.tar.gz
# 用法：bash scripts/package.sh [输出目录]
set -euo pipefail
PKG="$(cd "$(dirname "$0")/.." && pwd)"
NAME="$(basename "$PKG")"
VER="$(cat "$PKG/VERSION" 2>/dev/null || echo 0.0.0)"
OUT="${1:-$PKG/dist}"
mkdir -p "$OUT"
TARBALL="$OUT/${NAME}-${VER}.tar.gz"

cd "$(dirname "$PKG")"
tar czf "$TARBALL" \
  --exclude="${NAME}/build" \
  --exclude="${NAME}/dist" \
  --exclude="${NAME}/config/llm.json" \
  --exclude="${NAME}/bin/output/frontend_runtime.ini" \
  --exclude="*.log" \
  --exclude="*.o" \
  --exclude="*.tmp" \
  --exclude="*~" \
  "$NAME"

echo "打包完成：$TARBALL"
echo "大小：$(du -h "$TARBALL" | cut -f1)"
echo
echo "包含："
tar tzf "$TARBALL" | sed -n '1,12p'
echo "  …（共 $(tar tzf "$TARBALL" | wc -l) 项）"
echo
echo "注意：config/llm.json（含 API Key）未打进包，随包提供 config/llm.example.json"
echo "      bin/output/frontend_runtime.ini 也不进包，首次启动时由 VTN 按当前目录自动生成"
