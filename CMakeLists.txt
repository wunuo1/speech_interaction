# Copyright (c) 2024, D-Robotics.
#
# speech_interaction：把 audio_pkg 下三个包（audio 音频前端 / audio_asr 免唤醒识别 /
# audio_tts 离线合成）合成一个不依赖 ROS2 的语音对话程序：
#
#   麦克风 ─┬─ VTN（唤醒词 / 命令词 / DOA / 降噪）─ VAD ─┐
#           └─ 原始降混音频 ─ 能量 VAD ─ ASR ── 文本 ────┤
#                                                       ├─ 大模型（deepseek-flash，SSE 流式）
#                                                       └─ 分句 ─ TTS（合成 + 播放 + 音量）
#
# 产物只落在 build/：speech_chat_demo + libspeech_agent_all.so。
# 网页内嵌在 web/ 下（index.html / style.css / app.js），由内置 HTTP 服务托管。

cmake_minimum_required(VERSION 3.13)
project(speech_agent_all VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-implicit-fallthrough)

find_package(Threads REQUIRED)
find_package(OpenMP QUIET)

# ---------------- 运行时目录（DT_RPATH） ----------------
# ASR：libasr_sdk.so 运行时 dlopen srec.so / libIflyRspp.so，它们依赖 rspp/thirdparty
# TTS：libtts_sdk.so 运行时 dlopen libaikitwrapper.so → libaikit.so
# 全部写进 RPATH（--disable-new-dtags 保证是 RPATH 而非 RUNPATH），无需 LD_LIBRARY_PATH。
set(SA_RPATH
  "${CMAKE_CURRENT_SOURCE_DIR}/asr_res/resource/engine/asr/rspp/bin"
  "${CMAKE_CURRENT_SOURCE_DIR}/asr_res/resource/engine/asr/rspp/thirdparty"
  "${CMAKE_CURRENT_SOURCE_DIR}/asr_res/resource/engine/asr"
  "${CMAKE_CURRENT_SOURCE_DIR}/asr_res/lib"
  "${CMAKE_CURRENT_SOURCE_DIR}/tts_res/resource/engine/tts"
  "${CMAKE_CURRENT_SOURCE_DIR}/tts_res/lib"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib"
  "/opt/tros/humble/lib/speech_agent_asr/resource/engine/asr/rspp/bin"
  "/opt/tros/humble/lib/speech_agent_asr/resource/engine/asr/rspp/thirdparty"
  "/opt/tros/humble/lib/speech_agent_asr/resource/engine/asr"
  "/opt/tros/humble/lib/speech_agent_asr/lib"
  "/opt/tros/humble/lib/speech_agent_tts/resource/engine/tts"
  "/opt/tros/humble/lib/speech_agent_tts/lib"
  "\$ORIGIN"
  "\$ORIGIN/../lib"
)
string(REPLACE ";" ":" SA_RPATH_STR "${SA_RPATH}")

# ---------------- ALSA ----------------
find_path(ALSA_INCLUDE_DIR alsa/asoundlib.h REQUIRED)
find_library(ALSA_LIBRARY asound REQUIRED)

# ---------------- jsoncpp ----------------
find_package(jsoncpp QUIET)
if(TARGET jsoncpp_lib)
  set(JSONCPP_TARGET jsoncpp_lib)
elseif(TARGET JsonCpp::JsonCpp)
  set(JSONCPP_TARGET JsonCpp::JsonCpp)
else()
  find_path(JSONCPP_INCLUDE_DIR json/json.h PATH_SUFFIXES jsoncpp REQUIRED)
  find_library(JSONCPP_LIBRARY jsoncpp REQUIRED)
  add_library(sa_jsoncpp INTERFACE)
  target_include_directories(sa_jsoncpp INTERFACE ${JSONCPP_INCLUDE_DIR})
  target_link_libraries(sa_jsoncpp INTERFACE ${JSONCPP_LIBRARY})
  set(JSONCPP_TARGET sa_jsoncpp)
endif()

# ---------------- libcurl（大模型 SSE 流式请求） ----------------
find_package(CURL REQUIRED)

# ---------------- 预编译 SDK ----------------
set(SA_SDK_LIB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/lib)
foreach(libname speech_agent_audio_bootstrap speech_agent_asr_bootstrap speech_agent_tts_bootstrap evad)
  if(NOT EXISTS ${SA_SDK_LIB_DIR}/lib${libname}.so)
    message(FATAL_ERROR "缺少预编译库: ${SA_SDK_LIB_DIR}/lib${libname}.so")
  endif()
endforeach()
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/res/vtn/vtn.ini)
  message(FATAL_ERROR "缺少音频资源目录: ${CMAKE_CURRENT_SOURCE_DIR}/res/vtn/vtn.ini")
endif()

# ---------------- 库 ----------------
add_library(speech_agent_all SHARED
  # 音频设备层（ALSA 采集 / 播放 / 混音 + 开机麦阵自检）
  src/audio/alsa_capture.cpp
  src/audio/mic_probe.cpp
  src/audio/alsa_playback.cpp
  src/audio/alsa_mixer.cpp
  # 算法引擎层（VTN 前端 / ASR / TTS）
  src/audio/audio_engine.cpp
  src/asr/asr_engine.cpp
  src/tts/tts_engine.cpp
  # 业务层（对话状态机 / 大模型 / 设置 / 唤醒词资源）
  src/dialog/dialogue_engine.cpp
  src/dialog/llm_client.cpp
  src/core/settings.cpp
  src/core/wake_word.cpp
  src/common/text_util.cpp
  src/app/cli.cpp
  # 内置 HTTP + SSE + 网页
  src/web/web_server.cpp
)
# 只有一个头文件根：include/，所有 include 都写成 "speech_agent/<层>/<文件>.h"
target_include_directories(speech_agent_all
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${ALSA_INCLUDE_DIR}
)
target_link_directories(speech_agent_all PRIVATE ${SA_SDK_LIB_DIR})
target_link_libraries(speech_agent_all
  PUBLIC
    ${ALSA_LIBRARY}
    Threads::Threads
    ${JSONCPP_TARGET}
    CURL::libcurl
  PRIVATE
    speech_agent_audio_bootstrap
    speech_agent_asr_bootstrap
    speech_agent_tts_bootstrap
    evad
    dl
)
if(OpenMP_CXX_FOUND)
  target_link_libraries(speech_agent_all PUBLIC OpenMP::OpenMP_CXX)
endif()
target_link_options(speech_agent_all PRIVATE
  "LINKER:--disable-new-dtags"
  "LINKER:-rpath,${SA_RPATH_STR}"
)
set_target_properties(speech_agent_all PROPERTIES
  BUILD_RPATH "${CMAKE_CURRENT_BINARY_DIR};${SA_SDK_LIB_DIR}"
  VERSION ${PROJECT_VERSION}
  SOVERSION 1
)

# ---------------- 示例程序 ----------------
add_executable(speech_chat_demo src/main.cpp)
target_link_libraries(speech_chat_demo PRIVATE speech_agent_all)
target_link_options(speech_chat_demo PRIVATE
  "LINKER:--disable-new-dtags"
  "LINKER:-rpath,${SA_RPATH_STR}"
)
set_target_properties(speech_chat_demo PROPERTIES
  BUILD_RPATH "${CMAKE_CURRENT_BINARY_DIR};${SA_SDK_LIB_DIR}"
)

# ---------------- 调试小工具 ----------------
# mic_levels：逐通道电平可视化（排查麦阵哪几路有信号），只依赖 ALSA
add_executable(mic_levels tools/mic_levels.cpp)
target_include_directories(mic_levels PRIVATE ${ALSA_INCLUDE_DIR})
target_link_libraries(mic_levels PRIVATE ${ALSA_LIBRARY})


message(STATUS "speech_agent_all: ALSA=${ALSA_LIBRARY} jsoncpp=${JSONCPP_TARGET} curl=${CURL_LIBRARIES}")
