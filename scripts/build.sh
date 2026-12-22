#!/usr/bin/env bash
# 编译 speech_interaction（纯 CMake，不需要 source /opt/tros，也不需要 colcon）
set -e
cd "$(dirname "$0")/.."

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
echo
echo "构建完成：$(pwd)/build/speech_chat_demo"
