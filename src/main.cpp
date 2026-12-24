// Copyright (c) 2024, D-Robotics.
//
// speech_chat_demo —— audio_pkg 三个包合体的语音对话助手（无 ROS2）：
//
//   ┌────────── 麦克风阵列 ──────────┐
//   │ VTN: 唤醒词 / 命令词 / DOA / 降噪 │
//   │ VAD + 电平                       │
//   └──────────────┬──────────────────┘
//                  │ 原始降混 / 降噪音频
//                  ▼
//              免唤醒 ASR  ── 文本 ──►  大模型 deepseek-flash（SSE 流式）
//                                        │ 正文增量 → 网页对话框
//                                        │ 按标点分句
//                                        ▼
//                                    TTS 合成 + 播放（音量/音色/语速）
//
// 网页：http://<板子IP>:8080/  对话气泡 + DOA 罗盘 + VAD 灯 + 电平 + TTS 音量

#include <alsa/asoundlib.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <cstring>
#include <dirent.h>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <json/json.h>

#include "speech_agent/dialog/dialogue_engine.h"
#include "speech_agent/dialog/llm_client.h"
#include "speech_agent/core/settings.h"
#include "speech_agent/core/wake_word.h"
#include "speech_agent/web/web_server.h"
#include "speech_agent/asr/asr_engine.h"
#include "speech_agent/app/cli.h"
#include "speech_agent/audio/alsa_capture.h"
#include "speech_agent/common/text_util.h"
#include "speech_agent/audio/audio_engine.h"
#include "speech_agent/audio/alsa_mixer.h"
#include "speech_agent/tts/tts_engine.h"

namespace {

using speech_agent_all::JsonEscape;
using speech_agent_all::kMinUtteranceChars;
using speech_agent_all::ListCaptureDevices;
using speech_agent_all::LoadCommandWords;
using speech_agent_all::NowNs;
using speech_agent_all::NowString;
using speech_agent_all::PrintUsage;
using speech_agent_all::SqueezeSpaces;
using speech_agent_all::StripLeadingWakeWord;
using speech_agent_all::UtteranceChars;

std::atomic<bool> g_stop{false};
bool g_asr_profile = false;   ///< --asr-profile：打印 SDK 每次回调的原始分段（排查串句/修订用）

void OnSignal(int /*sig*/) { g_stop = true; }

bool ReadWavMono16k(const std::string& path, std::vector<int16_t>* out, std::string* err) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    *err = "无法打开文件";
    return false;
  }
  auto fail = [&](const char* why) {
    std::fclose(f);
    *err = why;
    return false;
  };
  char riff[12];
  if (std::fread(riff, 1, 12, f) != 12 || std::memcmp(riff, "RIFF", 4) != 0 ||
      std::memcmp(riff + 8, "WAVE", 4) != 0) {
    return fail("不是 WAV 文件");
  }
  uint16_t channels = 0, bits = 0, fmt = 0;
  uint32_t rate = 0;
  bool have_fmt = false;
  for (;;) {
    char hdr[8];
    if (std::fread(hdr, 1, 8, f) != 8) return fail("缺少 data 块");
    uint32_t size = 0;
    std::memcpy(&size, hdr + 4, 4);
    if (std::memcmp(hdr, "fmt ", 4) == 0) {
      std::vector<char> buf(size);
      if (std::fread(buf.data(), 1, size, f) != size) return fail("fmt 读取失败");
      if (size >= 16) {
        std::memcpy(&fmt, buf.data() + 0, 2);
        std::memcpy(&channels, buf.data() + 2, 2);
        std::memcpy(&rate, buf.data() + 4, 4);
        std::memcpy(&bits, buf.data() + 14, 2);
        have_fmt = true;
      }
    } else if (std::memcmp(hdr, "data", 4) == 0) {
      if (!have_fmt) return fail("data 出现在 fmt 之前");
      if (fmt != 1 || bits != 16) return fail("只支持 PCM 16bit");
      if (channels != 1) return fail("只支持单声道");
      if (rate != 16000) return fail("只支持 16kHz");
      out->resize(size / 2);
      size_t got = std::fread(out->data(), 1, size, f);
      out->resize(got / 2);
      std::fclose(f);
      return true;
    } else {
      std::fseek(f, static_cast<long>(size), SEEK_CUR);
    }
  }
}

/** 按实时节奏把 wav 喂给 ASR（20ms 一帧）。 */
void FeedWavRealtime(speech_agent_asr::AsrEngine* asr, const std::vector<int16_t>& samples) {
  const size_t frame = 320;  // 20ms @16k
  for (size_t off = 0; off + frame <= samples.size() && !g_stop.load(); off += frame) {
    asr->FeedAudio(reinterpret_cast<const uint8_t*>(samples.data() + off),
                   frame * sizeof(int16_t));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

speech_agent_tts::TtsParams TtsParamsFromSettings(const speech_agent_all::Settings& s) {
  speech_agent_tts::TtsParams tp;
  tp.voice = s.voice;
  tp.speed = s.speed;
  tp.pitch = s.pitch;
  tp.volume = s.volume;
  return tp;
}

speech_agent_all::LlmConfig LlmConfigFromSettings(const speech_agent_all::Settings& s) {
  speech_agent_all::LlmConfig lc;
  lc.base_url = s.base_url;
  lc.api_key = s.api_key;
  lc.model = s.model;
  lc.temperature = s.temperature;
  lc.max_tokens = s.max_tokens;
  lc.connect_timeout_ms = s.connect_timeout_ms;
  lc.timeout_ms = s.timeout_ms;
  return lc;
}

/**
 * ASR 吞吐/RTF 测试：把 wav 以“能多快多快”的速度灌进识别引擎，不按实时节奏等待。
 * RTF = 总耗时 / 音频时长（<1 表示比实时快）。句尾补 0.5 s 静音保证能收句。
 */
static int RunAsrBench(const std::vector<std::string>& wavs) {
  std::printf("== ASR 吞吐测试（喂多快算多快，不等实时）==\n");
  speech_agent_asr::AsrConfig acfg;
  acfg.resource_path = speech_agent_asr::AsrEngine::ResolveResourcePath();
  acfg.silence_ms = 500;
  acfg.reuse_session = true;   // 复用会话，避免每句 create/destroy 的固定开销影响 RTF
  if (acfg.resource_path.empty()) {
    std::printf("FAIL: 找不到 ASR 资源\n");
    return 1;
  }
  speech_agent_asr::AsrEngine asr(acfg);
  asr.SetProfile(g_asr_profile);
  std::string text;
  std::atomic<bool> done{false};
  if (asr.Init() != 0) {
    std::printf("FAIL: ASR 初始化失败\n");
    return 1;
  }
  asr.SetResultCallback([&](const std::string& t, bool fin) {
    if (!fin) return;
    text = t;
    done.store(true);
  });

  std::printf("%-22s %8s %10s %10s %10s %8s  %s\n", "文件", "音频(s)", "句尾解码ms",
              "端到端ms", "尾延迟RTF", "端到端RTF", "识别结果");
  double sum_audio = 0, sum_total = 0;
  for (const auto& path : wavs) {
    std::vector<int16_t> samples;
    std::string err;
    if (!ReadWavMono16k(path, &samples, &err) || samples.empty()) {
      std::printf("%-22s 读失败：%s\n", path.c_str(), err.c_str());
      continue;
    }
    samples.insert(samples.end(), 16000, 0);  // 补 1 s 静音收句
    done.store(false);
    text.clear();
    const auto t0 = std::chrono::steady_clock::now();
    const size_t frame = 320;                 // 20 ms
    // 按实时节奏喂（和真实使用一致）。灌太快会让引擎把整段缓冲一次性解码，
    // 得到的耗时反而比实时更难看，不能代表实际性能。
    for (size_t off = 0; off + frame <= samples.size(); off += frame) {
      asr.FeedAudio(reinterpret_cast<const uint8_t*>(samples.data() + off),
                    frame * sizeof(int16_t));
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const auto t1 = std::chrono::steady_clock::now();
    asr.Finish();
    for (int i = 0; i < 1500 && !done.load(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!done.load()) {
      std::printf("%-22s %8.2f  -- 超时 15 s 无 final，本句作废 --\n", path.c_str(),
                  static_cast<double>(samples.size() - 16000) / 16000.0);
      continue;
    }
    const auto t2 = std::chrono::steady_clock::now();
    const double audio_s = static_cast<double>(samples.size() - 16000) / 16000.0;
    const double fed_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double fin_ms =
        std::chrono::duration<double, std::milli>(t2 - t1).count();
    const double tot_ms = fed_ms + fin_ms;
    std::printf("%-22s %8.2f %10.0f %10.0f %10.3f %8.3f  %s\n", path.c_str(), audio_s,
                fin_ms, tot_ms, fin_ms / (audio_s * 1000.0), tot_ms / (audio_s * 1000.0),
                text.c_str());
    sum_audio += audio_s;
    sum_total += fin_ms;
    std::this_thread::sleep_for(std::chrono::milliseconds(600));  // 会话收尾
  }
  if (sum_audio > 0) {
    std::printf("\n合计：音频 %.2f s，句尾解码合计 %.0f ms，平均尾延迟 RTF = %.3f\n",
                sum_audio, sum_total, sum_total / (sum_audio * 1000.0));
  }
  asr.DeInit();
  return 0;
}

static int g_asr_loop = 0;   ///< --selftest 里重复识别几次（测线程/会话开销）

int RunSelfTest(const speech_agent_all::Settings& settings) {
  int failures = 0;
  std::printf("== 自检 ==\n");

  // 1) TTS 合成一段 wav
  const std::string wav = "/tmp/speech_interaction_selftest.wav";
  std::printf("[1/3] TTS 合成 ...\n");
  speech_agent_tts::TtsEngine::Config tcfg;
  tcfg.playback = false;
  speech_agent_tts::TtsEngine tts(tcfg);
  if (tts.Init() != 0) {
    std::printf("  FAIL: TTS 初始化失败（%s）\n", tts.GetStatus().last_error.c_str());
    ++failures;
  } else {
    const int rc = tts.SynthToWav("今天天气怎么样？我想出去走走。",
                                  TtsParamsFromSettings(settings), wav);
    std::printf("  %s: synth rc=%d\n", rc == 0 ? "OK  " : "FAIL", rc);
    if (rc != 0) ++failures;
    tts.DeInit();
  }

  // 2) ASR 识别刚才那段 wav
  std::printf("[2/3] ASR 识别 ...\n");
  std::string asr_text;
  std::atomic<bool> final_seen{false};
  speech_agent_asr::AsrConfig acfg;
  acfg.resource_path = speech_agent_asr::AsrEngine::ResolveResourcePath();
  acfg.silence_ms = 500;
  speech_agent_asr::AsrEngine asr(acfg);
  asr.SetProfile(g_asr_profile);
  if (acfg.resource_path.empty()) {
    std::printf("  FAIL: 找不到 ASR 资源\n");
    ++failures;
  } else if (asr.Init() != 0) {
    std::printf("  FAIL: ASR 初始化失败\n");
    ++failures;
  } else {
    asr.SetResultCallback([&](const std::string& text, bool fin) {
      if (!fin) return;
      asr_text = text;
      final_seen = true;
    });
    std::vector<int16_t> samples;
    std::string err;
    if (!ReadWavMono16k(wav, &samples, &err)) {
      std::printf("  FAIL: 读 wav 失败（%s）\n", err.c_str());
      ++failures;
    } else {
      const int loops = g_asr_loop > 0 ? g_asr_loop : 1;
      for (int n = 0; n < loops; ++n) {
        asr_text.clear();
        final_seen.store(false);
        FeedWavRealtime(&asr, samples);
        asr.Finish();
        for (int i = 0; i < 80 && !final_seen.load(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        // 等 worker 把这一句收干净（destroy 是异步的）
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        int threads = 0;
        if (DIR* d = ::opendir("/proc/self/task")) {
          while (struct dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.') ++threads;
          }
          ::closedir(d);
        }
        std::printf("  [loop %d/%d] 线程数 %d | 会话 %llu | %s\n", n + 1, loops, threads,
                    static_cast<unsigned long long>(asr.sessions()),
                    asr_text.empty() ? "(无结果)" : asr_text.c_str());
        std::fflush(stdout);
        if (asr_text.empty() && loops == 1) {
          std::printf("  FAIL: 没有识别结果\n");
          ++failures;
        }
      }
    }
    asr.DeInit();
  }

  // 3) 大模型
  std::printf("[3/3] 大模型（%s）...\n", settings.model.c_str());
  {
    speech_agent_all::LlmClient llm(LlmConfigFromSettings(settings));
    std::string full, err;
    const auto t0 = std::chrono::steady_clock::now();
    std::string first;
    const bool ok = llm.ChatStream(
        {{"system", "回答要非常简短。"}, {"user", "用一句话介绍你自己"}},
        [&](const std::string& d) { first += d; }, &full, nullptr, &err, nullptr);
    const long ms = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - t0)
                                          .count());
    if (!ok) {
      std::printf("  FAIL: %s\n", err.c_str());
      ++failures;
    } else {
      std::printf("  OK  (%ld ms): %s\n", ms, full.c_str());
    }
  }

  std::printf("== 自检结果：%s（%d 项失败）==\n", failures == 0 ? "PASS" : "FAIL", failures);
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  // ---------------- 参数 ----------------
  std::string micphone_name = "plughw:0,1";
  std::string mic_type = "6mic";
  std::string res_root;
  std::string asr_res;
  std::string tts_res;
  std::string asr_source = "auto";
  std::string wav_path;
  std::string llm_url, llm_key, llm_model, system_prompt;
  int vad_eos = 500;
  bool vad_eos_given = false;
  bool vad_endpoint = true;   // 实时麦克风默认用板端 VAD 判起止，离线 WAV 仍按能量
  int asr_silence = 500;
  bool asr_silence_given = false;  ///< 命令行显式给了 --asr-silence（优先于配置文件）
  int asr_preroll = 240;
  int asr_min = 300;
  int asr_max = 10000;
  int asr_threshold = 9;
  int asr_final_timeout = 300;
  int hold_sec = 0;   ///< --wav 跑完后继续供网页的秒数
  std::vector<std::string> g_asr_bench;   ///< --asr-bench：wav 列表
  std::string say_text;          ///< --say：离线合成一句话到 wav
  std::string say_out = "/tmp/say.wav";
  bool asr_reuse = true;   ///< 复用同一个 ASR 会话（新 SDK 每句 create 约 26s，默认开）
  int duration = 0;
  int web_port = 8080;
  std::string web_addr = "0.0.0.0";
  int volume = -1;
  int dac_volume = -999;
  int auto_speak = -1;
  std::string wake_word;
  int wake_gate = -1;
  int wake_window = -1;
  std::string tts_voice;
  bool quiet = false;
  double asr_gain_db = 0.0;   // --asr-gain-db：喂给 ASR 的软件增益（麦阵电平偏低时用）
  bool web_debug = false;
  bool debug_aec = false;   ///< 打印“原始麦克风 vs VTN 回声消除后”的电平，验证 AEC
  /* --barge-mute-ms：打断（BARGE）之后先把收音关多久，等喇叭残响散掉。
     0 = 立刻收音（残响会拼到用户句首），150 = 覆盖残响又不切掉连说的字。 */
  int barge_mute_ms = 150;
  bool doa_radians = false;
  bool no_asr = false;
  bool no_tts = false;
  bool selftest = false;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto next = [&](const char* name) -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s 需要一个参数\n", name);
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "-h" || arg == "--help") {
      PrintUsage(argv[0]);
      return 0;
    } else if (arg == "--mic" || arg == "--micphone-name") {
      micphone_name = next("--mic");
    } else if (arg == "--mic-type") {
      mic_type = next("--mic-type");
    } else if (arg == "--res") {
      res_root = next("--res");
    } else if (arg == "--asr-res") {
      asr_res = next("--asr-res");
    } else if (arg == "--tts-res") {
      tts_res = next("--tts-res");
    } else if (arg == "--debug-aec") {
      debug_aec = true;
    } else if (arg == "--asr-source") {
      asr_source = next("--asr-source");
    } else if (arg == "--vad-eos") {
      vad_eos = std::stoi(next("--vad-eos"));
      vad_eos_given = true;
    } else if (arg == "--vad-endpoint") {
      vad_endpoint = true;
    } else if (arg == "--energy-endpoint") {
      vad_endpoint = false;
    } else if (arg == "--asr-silence") {
      asr_silence = std::stoi(next("--asr-silence"));
      asr_silence_given = true;
    } else if (arg == "--asr-gain-db") {
      asr_gain_db = std::stod(next("--asr-gain-db"));
    } else if (arg == "--barge-mute-ms") {
      barge_mute_ms = std::stoi(next("--barge-mute-ms"));
    } else if (arg == "--asr-preroll") {
      asr_preroll = std::stoi(next("--asr-preroll"));
    } else if (arg == "--asr-min") {
      asr_min = std::stoi(next("--asr-min"));
    } else if (arg == "--asr-max") {
      asr_max = std::stoi(next("--asr-max"));
    } else if (arg == "--asr-threshold") {
      asr_threshold = std::stoi(next("--asr-threshold"));
    } else if (arg == "--hold") {
      hold_sec = std::stoi(next("--hold"));
    } else if (arg == "--asr-bench") {
      // 逗号分隔多个 wav
      std::string list = next("--asr-bench");
      size_t p = 0;
      while (p <= list.size()) {
        const size_t q = list.find(',', p);
        const std::string one = list.substr(p, q == std::string::npos ? std::string::npos : q - p);
        if (!one.empty()) g_asr_bench.push_back(one);
        if (q == std::string::npos) break;
        p = q + 1;
      }
    } else if (arg == "--say") {
      say_text = next("--say");
    } else if (arg == "--say-out") {
      say_out = next("--say-out");
    } else if (arg == "--asr-loop") {
      g_asr_loop = std::stoi(next("--asr-loop"));
    } else if (arg == "--asr-reuse") {
      asr_reuse = true;
    } else if (arg == "--asr-profile") {
      g_asr_profile = true;
    } else if (arg == "--no-asr-reuse") {
      asr_reuse = false;
    } else if (arg == "--asr-final-timeout") {
      asr_final_timeout = std::stoi(next("--asr-final-timeout"));
    } else if (arg == "--no-asr") {
      no_asr = true;
    } else if (arg == "--no-tts") {
      no_tts = true;
    } else if (arg == "--wav") {
      wav_path = next("--wav");
    } else if (arg == "--selftest") {
      selftest = true;
    } else if (arg == "--duration") {
      duration = std::stoi(next("--duration"));
    } else if (arg == "--quiet") {
      quiet = true;
    } else if (arg == "--web-port") {
      web_port = std::stoi(next("--web-port"));
    } else if (arg == "--web-addr") {
      web_addr = next("--web-addr");
    } else if (arg == "--no-web") {
      web_port = 0;
    } else if (arg == "--web-debug") {
      web_debug = true;
    } else if (arg == "--doa-radians") {
      doa_radians = true;
    } else if (arg == "--tts-voice") {
      tts_voice = next("--tts-voice");
    } else if (arg == "--volume") {
      volume = std::stoi(next("--volume"));
    } else if (arg == "--dac-volume") {
      dac_volume = std::stoi(next("--dac-volume"));
    } else if (arg == "--auto-speak") {
      auto_speak = std::stoi(next("--auto-speak")) != 0 ? 1 : 0;
    } else if (arg == "--wake-gate") {
      wake_gate = std::stoi(next("--wake-gate")) != 0 ? 1 : 0;
    } else if (arg == "--wake-word") {
      wake_word = next("--wake-word");
    } else if (arg == "--wake-window") {
      wake_window = std::stoi(next("--wake-window"));
    } else if (arg == "--llm-url") {
      llm_url = next("--llm-url");
    } else if (arg == "--llm-key") {
      llm_key = next("--llm-key");
    } else if (arg == "--llm-model") {
      llm_model = next("--llm-model");
    } else if (arg == "--system-prompt") {
      system_prompt = next("--system-prompt");
    } else if (arg == "--list-devices") {
      ListCaptureDevices();
      return 0;
    } else if (arg == "--list-voices") {
      const std::string root = speech_agent_tts::TtsEngine::ResolveResourcePath();
      const auto voices = speech_agent_tts::TtsEngine::ListVoices(root);
      std::printf("TTS 资源: %s\n", root.empty() ? "(未找到)" : root.c_str());
      if (voices.empty()) {
        std::printf("没有找到音色（检查 tts_res/resource/engine/tts/*.bin）\n");
        return 1;
      }
      for (const auto& v : voices) {
        if (v.rfind("x3_EnGam", 0) == 0) continue;   // 英文音色不在网页/CLI 里展示
        std::printf("  %s\n", v.c_str());
      }
      return 0;
    } else {
      std::fprintf(stderr, "未知参数: %s（用 -h 查看帮助）\n", arg.c_str());
      return 2;
    }
  }

  if (mic_type != "6mic" && mic_type != "4mic") {
    std::fprintf(stderr, "--mic-type 只能是 6mic | 4mic\n");
    return 1;
  }
  if (asr_source != "auto" && asr_source != "raw" && asr_source != "engine" &&
      asr_source != "vad") {
    std::fprintf(stderr, "--asr-source 只能是 auto | raw | engine | vad\n");
    return 2;
  }

  speech_agent_all::Settings settings;
  const std::string load_msg = speech_agent_all::LoadSettings(&settings);
  if (!load_msg.empty() && !quiet) std::fprintf(stderr, "[cfg] %s\n", load_msg.c_str());
  if (!llm_url.empty()) settings.base_url = llm_url;
  if (!llm_key.empty()) settings.api_key = llm_key;
  if (!llm_model.empty()) settings.model = llm_model;
  if (!system_prompt.empty()) settings.system_prompt = system_prompt;
  if (!tts_voice.empty()) settings.voice = tts_voice;
  if (volume >= 0) settings.volume = volume;
  if (dac_volume != -999) settings.dac_volume = dac_volume;
  if (auto_speak >= 0) settings.auto_speak = auto_speak != 0;
  if (!wake_word.empty()) settings.wake_word = wake_word;
  if (wake_gate >= 0) settings.wake_gate = wake_gate != 0;
  if (wake_window > 0) {
    settings.wake_window_sec = wake_window < 5 ? 5 : (wake_window > 600 ? 600 : wake_window);
  }

  std::signal(SIGINT, OnSignal);
  std::signal(SIGTERM, OnSignal);

  if (!say_text.empty()) {
    // 离线合成到 wav（不打开声卡），用来造 ASR 测试音
    speech_agent_tts::TtsEngine::Config scfg;
    scfg.resource_path = speech_agent_tts::TtsEngine::ResolveResourcePath(tts_res);
    scfg.playback = false;
    speech_agent_tts::TtsEngine stts(scfg);
    if (stts.Init() != 0) {
      std::fprintf(stderr, "--say: TTS 初始化失败（%s）\n", stts.GetStatus().last_error.c_str());
      return 1;
    }
    // 合成耗时：只算 SynthToWav（不含模型加载），用于对外给性能数字
    const auto t_say0 = std::chrono::steady_clock::now();
    const int rc = stts.SynthToWav(say_text, TtsParamsFromSettings(settings), say_out);
    const auto t_say1 = std::chrono::steady_clock::now();
    const double say_ms = std::chrono::duration<double, std::milli>(t_say1 - t_say0).count();
    stts.DeInit();
    std::printf("--say: %s -> %s (rc=%d, 合成耗时 %.0f ms)\n", say_text.c_str(),
                say_out.c_str(), rc, say_ms);
    return rc == 0 ? 0 : 1;
  }

  if (selftest) {
    return RunSelfTest(settings);
  }
  if (!g_asr_bench.empty()) {
    return RunAsrBench(g_asr_bench);
  }

  // ---------------- 组件 ----------------
  speech_agent_all::SettingsStore store(settings);
  if (asr_silence_given) {           // 命令行显式指定：以命令行为准，并同步给页面滑块
    speech_agent_all::Settings s0 = store.Get();
    s0.asr_silence_ms = asr_silence;
    store.Set(s0);
  }
  speech_agent_all::LlmClient llm(LlmConfigFromSettings(settings));

  const std::string tts_root = speech_agent_tts::TtsEngine::ResolveResourcePath(tts_res);
  speech_agent_tts::TtsEngine::Config tcfg;
  tcfg.resource_path = tts_root;
  tcfg.playback = !no_tts;
  speech_agent_tts::TtsEngine tts(tcfg);
  tts.SetDefaultParams(TtsParamsFromSettings(settings));

  speech_agent_all::DialogueConfig dcfg;
  dcfg.auto_speak = settings.auto_speak;
  dcfg.history_turns = settings.history_turns;
  speech_agent_all::DialogueEngine dialogue(&llm, &tts, dcfg);
  dialogue.SetSystemPrompt(settings.system_prompt);
  dialogue.SetTtsParams(TtsParamsFromSettings(settings));

  // 音频资源根目录（网页「唤醒词」接口和引擎共用），并切好唤醒词软链
  const std::string audio_cfg_root =
      res_root.empty() ? speech_agent_audio::Engine::ResolveCfgRoot()
                       : speech_agent_audio::Engine::ResolveCfgRoot(res_root);
  std::string active_wake_word;
  {
    std::string werr;
    const speech_agent_all::Settings st0 = store.Get();
    if (speech_agent_all::ApplyWakeWordLink(audio_cfg_root + "res/", st0.wake_word,
                                            &active_wake_word, &werr)) {
      if (!quiet) {
        std::printf("[wake] 唤醒词：%s（%s，重启后生效）\n",
                    speech_agent_all::WakeWordText(active_wake_word).c_str(),
                    active_wake_word.c_str());
      }
    } else {
      std::fprintf(stderr, "[wake] 唤醒词切换失败：%s（继续使用当前资源）\n", werr.c_str());
    }
  }

  speech_agent_all::WebConfig wcfg;
  wcfg.addr = web_addr;
  wcfg.port = web_port;
  wcfg.mic_type = mic_type;
  wcfg.web_dir = speech_agent_all::WebDir();
  wcfg.tts_res_root = tts_root;
  wcfg.tts_card = speech_agent_tts::AlsaCardFromDevice(tcfg.device);
  wcfg.allow_debug = web_debug;
  wcfg.res_root = audio_cfg_root.empty() ? std::string() : audio_cfg_root + "res/";
  wcfg.cmd_word_path =
      audio_cfg_root.empty() ? std::string("res/cmd_word/cmd_word.json")
                             : audio_cfg_root + "res/cmd_word/cmd_word.json";
  wcfg.endpoint_mode = vad_endpoint && wav_path.empty() ? "vad" : "energy";
  if (wcfg.endpoint_mode == "vad" && vad_eos_given) wcfg.vad_eos_override_ms = vad_eos;
  speech_agent_all::WebServer web(wcfg);
  web.Attach(&dialogue, &tts, &llm, &store);
  web.SetMicType(mic_type);

  dialogue.SetEventCallback([&](const speech_agent_all::DialogueEvent& ev) {
    web.PublishDialogue(ev);
    if (quiet) return;
    switch (ev.type) {
      case speech_agent_all::DialogueEvent::Type::kUser:
        std::printf("[%s] USER  %s\n", NowString().c_str(), ev.text.c_str());
        break;
      case speech_agent_all::DialogueEvent::Type::kAsstDone:
        std::printf("[%s] ASST  %s\n", NowString().c_str(), ev.text.c_str());
        break;
      case speech_agent_all::DialogueEvent::Type::kError:
        std::printf("[%s] ERROR %s\n", NowString().c_str(), ev.text.c_str());
        break;
      default:
        break;
    }
    std::fflush(stdout);
  });

  if (web.Start() != 0) {
    std::fprintf(stderr, "网页服务启动失败（端口 %d 可能被占用）；其它功能照常\n", web_port);
  } else if (web.running() && !quiet) {
    for (const auto& ip : speech_agent_all::WebServer::LocalIps()) {
      std::printf("  web      : http://%s:%d/\n", ip.c_str(), web.bound_port());
    }
  }

  dialogue.Start();

  if (!no_tts) {
    if (tts.Init() != 0) {
      std::fprintf(stderr, "TTS 初始化失败：%s（继续以文字模式运行）\n",
                   tts.GetStatus().last_error.c_str());
    } else {
      web.SetTtsReady(true);
      if (settings.dac_volume >= 0) {
        speech_agent_tts::WriteDacVolume(wcfg.tts_card, settings.dac_volume);
      }
      if (!quiet) {
        std::printf("  tts      : %s，音色 %s，软件音量 %d\n", tts_root.c_str(),
                    settings.voice.c_str(), settings.volume);
      }
    }
  }

  std::atomic<int64_t> last_engine_audio_ns{0};
  std::atomic<int64_t> last_aec_audio_ns{0};
  std::atomic<uint64_t> aec_audio_bytes{0};
  // 真正喂进 ASR 的时间（engine / vad / raw 哪一路都算），网页用它判断“有没有音频”
  std::atomic<int64_t> last_asr_feed_ns{0};
  std::atomic<int64_t> last_vad_audio_ns{0};
  std::atomic<double> raw_level_db{-96.0};   ///< 原始麦克风电平（含正在播放的声音）
  /* 原始电平的自适应底噪 + “刚才有人在说话”的保持窗口。
     6mic 走的是 VTN 处理后的流，那一路被 AGC/NR 处理过：没人说话时也会被抬到
     -55 dB 上下，正好贴着 ASR 的绝对门限，时不时冒一下就把 VAD 打开，识别出
     “谢谢”“嗯”这种东西。未处理的麦克风电平没这个问题（静音 -45、说话 -25），
     所以用它做一道前置闸：麦克风没动静，就不把引擎流当成人在说话。 */
  std::atomic<double> raw_floor_db{-96.0};   // -96 = 还没测过，第一帧直接当底噪
  std::atomic<int64_t> raw_open_until_ns{0};
  static constexpr double kRawGateDb = 4.0;         ///< 比底噪高多少 dB 算“有动静”（远场说话也就 5~10 dB，别开太高）
  /* 明确是说话（高出底噪 12 dB）时，第一帧就开门：正常开门要连续两帧电平事件，
     最坏要等 400 ms，句首第一个字就压在门口。这一条把等待压到 ≤200 ms，
     加上预录环补喂，句首不再依赖运气。 */
  static constexpr double kRawFastDb = 12.0;
  std::atomic<int> raw_hot_frames{0};
  static constexpr int64_t kRawHoldNs = 2000000000LL;  ///< 抬起来之后保持多久（> 程序自己的 1.2 s 强制收句，别把句中停顿切掉）
  /* 本句里“原始电平确实像人声”的累计时长：高出底噪 kRawSpeechDb 才算（电平事件约
     200 ms 一次，所以按 200 ms 累加）。AGC 会把引擎流顶在门限之上，VAD 收不住句，
     最后只能靠上面那道“麦克风安静 2 s”的闸收口；收口前先用这个数确认这半句里
     到底有没有人说过话——纯噪声（风扇/桌响）不该被当成一句推到对话框里。 */
  static constexpr double kRawSpeechDb = 4.0;   ///< 和开门门限一致：能把闸顶开的声音，就算“像人声”
  static constexpr int kLevelEventMs = 200;
  std::atomic<int> raw_speech_ms{0};
  std::atomic<double> raw_peak_db{-96.0};   ///< 本句里原始电平的最高值（收口日志用）
  /* 闸关着的时候引擎流不喂 ASR，可人往往在闸打开之前就已经开口了：电平事件
     200 ms 一次、还要连续两帧才开门，开头那 200~400 ms 恰好是第一个字。
     这里留一份“闸关期间”的引擎流（最多 500 ms），闸一开先补喂进去，
     句首一两个字就不会被吃掉。 */
  struct PreBlock { int64_t ns; std::vector<uint8_t> pcm; };
  std::deque<PreBlock> pre_ring;   // 每块带时间戳：用来判断这段音频“还算不算刚出炉”
  size_t pre_ring_bytes = 0;
  static constexpr size_t kPreRingMax = 19200;   ///< 16 kHz × 2 B × 600 ms（要盖住最多 400 ms 的开门延迟）
  /* 预录缓存还有个坑：闸可能关很久（等唤醒词、朗读、收口之后），这段音频
     攒在 ring 里，闸一开就被“补喂”回去——可它已经是几秒甚至上一轮的声音了，
     补喂等于把上一句话的尾巴当成新的一句再送一次（网页上就是同一个问题
     回答两遍）。所以两件事：记下 ring 里最老一帧的时间，超过 kPreRingFreshNs
     的整段作废；每句收口/提交之后的一小段（kAsrMuteNs）音频一律丢弃。
     ring 会同时被音频线程（写）和识别结果线程（提交后清空）碰到，加锁。 */
  std::mutex pre_mu;
  static constexpr int64_t kPreRingFreshNs = 900000000LL;  ///< 预录最老一帧超过 900 ms 就不补喂了（环本身只有 600 ms，这条是安全网）
  std::atomic<int64_t> asr_mute_until_ns{0};   ///< 静音期：一句已经送走了，残留音频不许再进 ASR
  static constexpr int64_t kAsrMuteNs = 1500000000LL;      ///< 提交后 1.5 s 内不收音频（含 TTS 尾音/回声）
  static constexpr int64_t kCmdQuietNs = 400000000LL;      ///< 命令词中止期：安静这么久就恢复收音
  static constexpr int64_t kCmdHoldMaxNs = 4000000000LL;   ///< 命令词中止期硬上限（一直在吵就放开）
  static constexpr int64_t kCmdLateDropNs = 800000000LL;   ///< 恢复后这么久内到的 final 仍按命令词丢弃
  std::atomic<bool> drop_pre_req{false};   ///< 请求音频线程清预录（识别结果线程只置位）
  std::atomic<bool> reply_active{false};   ///< 上一轮回答是不是还在进行（边沿检测：回答结束＝一轮的边界）
  /* 一轮回答刚结束：下一句必须“从安静开始”。用户往往在机器还在回答时已经说了半句，
     那半句被闸挡掉了，回答一结束就只认出后半截——表现就是“把我上次对话的后半段
     又给进去了”。所以回答结束后先 deaf 一小会儿，等房间真的安静再收。
     这里看的是 last_loud_ns（最近一次真实有声）而不是 raw_open_until_ns：后者是
     2 s 的音频闸保持期，误拿它当“安静”会让用户紧接着开口时一直等到 3 s 上限，
     正好把“推荐一下北京的美食”的前半段饿掉。 */
  std::atomic<bool> wait_next_utterance{false};
  std::atomic<int64_t> wait_since_ns{0};
  static constexpr int64_t kWaitQuietNs = 300000000LL;       ///< 真正安静 300 ms 就算“从安静开始”
  static constexpr int64_t kWaitQuietMaxNs = 3000000000LL;   ///< 最多等 3 s，别把麦克风永久关死
  std::atomic<int64_t> last_pre_empty_log_ns{0};   ///< “预录环为空”这条诊断的限流
  /* 把预录缓存整段扔掉（这里不做“补喂”，因为这段音频已经不属于当前这句话了） */
  auto drop_pre_ring = [&](const char* why, bool log = true) {
    size_t dropped = 0;
    {
      std::lock_guard<std::mutex> lk(pre_mu);
      dropped = pre_ring_bytes;
      pre_ring.clear();
      pre_ring_bytes = 0;
    }
    if (log && dropped > 0 && !quiet) {
      std::printf("[%s] ASR   清掉预录残留 %zu ms（%s，不回放）\n",
                  NowString().c_str(), dropped * 1000 / 32000, why);
    }
  };
  std::atomic<double> aec_level_db{-96.0};   ///< VTN 处理后（AEC/降噪）电平
  std::atomic<int64_t> last_vad_log_ns{0};
  std::atomic<int64_t> last_busy_ns{0};
  std::atomic<uint64_t> raw_audio_bytes{0};
  std::atomic<uint64_t> engine_audio_bytes{0};
  std::atomic<uint64_t> vad_audio_bytes{0};

  /* 朗读/思考结束后还要静一会儿：TTS 最后一个字从喇叭出来之后，AEC 消不掉的
     残响能在麦克风上再挂 200~500 ms，立刻开闸就会把“刚才自己说的话”当成
     用户的新一句（实测：回答刚播完，ASR 把回复里的“去北京旅行”听成用户提问，
     又答了一遍）。 */
  static constexpr int64_t kListenGuardNs = 800000000LL;
  // 仅当前帧来自连续 REC 或 AEC0 时缩短保护；断流回退 raw 后仍执行 800 ms。
  static constexpr int64_t kAecGuardNs = 160000000LL;
  const bool track_ring = mic_type == "6mic" && vad_endpoint &&
                          (asr_source == "engine" || asr_source == "auto");
  // 只在明确禁用扬声器的六麦 REC 路径跳过播报残响等待。
  // 否则紧接无声回复的下一句会被当成回声，直到用户停止说话才开闸。
  const bool silent_ring = track_ring && no_tts;
  auto gated = [&](bool aec_frame) -> bool {
    const int64_t now = NowNs();
    if (dialogue.Busy() || dialogue.Speaking()) {
      last_busy_ns.store(now);
      return true;    /* 打断只靠唤醒词：朗读/思考期间不喂 ASR，避免回声被识别 */
    }
    return !silent_ring && now - last_busy_ns.load() < (aec_frame ? kAecGuardNs : kListenGuardNs);
  };

  // ---------------- ASR ----------------
  speech_agent_asr::AsrConfig asr_cfg;
  asr_cfg.resource_path = asr_res.empty()
                              ? speech_agent_asr::AsrEngine::ResolveResourcePath()
                              : speech_agent_asr::AsrEngine::ResolveResourcePath(asr_res);
  asr_cfg.silence_ms = asr_silence;
  asr_cfg.preroll_ms = asr_preroll;
  asr_cfg.min_speech_ms = asr_min;
  asr_cfg.max_speech_ms = asr_max;
  asr_cfg.threshold_db = static_cast<double>(asr_threshold);
  asr_cfg.final_timeout_ms = asr_final_timeout;
  asr_cfg.reuse_session = asr_reuse;

  const bool use_asr = !no_asr;
  speech_agent_asr::AsrEngine asr(asr_cfg);
  asr.SetProfile(g_asr_profile);

  // 唤醒窗口：wake_gate 打开时，只有唤醒后的窗口期内才把识别结果交给对话
  std::atomic<int64_t> wake_until_ns{0};
  /* 命令词中止（cmd_hold）：引擎报告命令词比 ASR 出结果早 1~3 秒（实测 16:29：00.586
     报“向前走”、03.665 才有识别结果）。既然这一句注定不进对话，就干脆别让它跑识别：
     事件一到立刻把会话作废、停喂音频，等安静 400 ms 再恢复。好处是识别面板和日志里
     不会再冒出“第八地瓜”这类乱码，也省掉 1.2~4.8 秒解码。 */
  std::atomic<bool> cmd_hold{false};
  std::atomic<int64_t> cmd_hold_deadline_ns{0};  ///< 硬兜底：最多挂 4 s（一直在吵就放开）
  std::atomic<int64_t> cmd_drop_until_ns{0};     ///< 恢复后这段时间内到的 final 仍算命令词那句
  std::atomic<bool> cmd_abort_pending{false};    ///< 需要作废一次识别会话（由喂音频的线程执行）
  std::atomic<int64_t> last_loud_ns{0};          ///< 最近一次“够响”的时刻，判安静用
  /* 最近一次“唤醒词打断”（BARGE）的时刻。打断会让 dialogue 的 busy 从 true 掉到
     false，和“回答自然说完”长得一模一样；但这时候用户已经在说新的一句了，
     不能走那套 ResetAll + 等安静的收尾流程。 */
  std::atomic<int64_t> barge_ns{0};
  // --web-debug 注入 wake 事件时也把窗口打开（便于联调/自测，wav 模式下同样生效）
  web.SetDebugWake([&] {
    wake_until_ns.store(NowNs() +
                        static_cast<int64_t>(store.Get().wake_window_sec) * 1000000000LL);
  });
  // 命令词文本表：ASR 就算把命令词听出来了，也只当命令，不送对话
  std::vector<std::string> cmd_words =
      LoadCommandWords(audio_cfg_root.empty() ? std::string() : audio_cfg_root + "res/");
  if (!quiet && !cmd_words.empty()) {
    std::printf("[cmd] 命令词 %zu 个：ASR 命中只当命令，不送对话\n", cmd_words.size());
  }
  /* 命令词过滤：整句都是命令词才拦（可以连说好几个、可以带语气词、容忍一个同音字）。
     以前只比“整句 == 某个命令词”，于是「向后退向右转向前走」这种连说、
     「地方地瓜啊」这种同音字全都漏进聊天框，变成一条用户消息 + 一轮回答。 */
  auto is_cmd_utterance = [&](const std::string& t) {
    return speech_agent_all::MatchCommandWords(t, cmd_words);
  };
  /** 把一句话里命中的命令词依次推到页面（让命令词条亮一下），返回命中个数 */
  auto publish_cmd_hits = [&](const std::string& t) {
    std::vector<std::string> hits;
    speech_agent_all::MatchCommandWords(t, cmd_words, &hits);
    for (const auto& h : hits) {
      web.PublishKeyword("cmd", speech_agent_all::PrettyWakeKeyword(h));
    }
    return hits.size();
  };

  if (use_asr) {
    if (asr_cfg.resource_path.empty()) {
      std::fprintf(stderr, "找不到 ASR 资源目录（--asr-res / asr_res 软链）\n");
      if (wav_path.empty()) return 1;
    } else {
      asr.SetResultCallback([&](const std::string& text, bool is_final) {
        if (text.empty()) return;
        const speech_agent_all::Settings st = store.Get();
        const int64_t now = NowNs();
        const int64_t window_ns =
            static_cast<int64_t>(st.wake_window_sec) * 1000000000LL;
        if (now < cmd_drop_until_ns.load()) {
          /* 命令词那一句：音频在事件到达时就中止了，这里只可能是“已经在路上”的结果。
             正常情况下不会有（那句没喂完），出现就是引擎报词晚了一个块，同样只丢不送。 */
          if (is_final) {
            web.PublishAsr(text, true, "命令词，不进入对话");
            if (!quiet) {
              std::printf("[%s] CMD   %s（命令词那一句，丢弃）\n", NowString().c_str(),
                          text.c_str());
            }
          }
          return;
        }
        if (!is_final) {
          /* 少于 kMinUtteranceChars（单个词/纯标点）：当噪声，不显示也不送 */
          if (UtteranceChars(text) < kMinUtteranceChars) return;
          // 唤醒门控关着窗口时，界面不刷新识别中间结果，避免“看起来还在收音”
          if (!st.wake_gate || now < wake_until_ns.load()) {
            web.PublishAsr(text, false);
          }
          return;
        }
        // 唤醒词：不管门控开不开，句首的唤醒词都要剥掉，并且当作一次“唤醒”处理。
        // 只用于未收到 VTN 事件的文本兜底。
        const std::string wake_txt = speech_agent_all::WakeWordText(st.wake_word);
        std::string spoken = StripLeadingWakeWord(text, wake_txt);
        const bool saw_wake_word = (spoken != text);
        if (saw_wake_word) {
          const std::string kw = speech_agent_all::PrettyWakeKeyword(wake_txt);
          web.PublishKeyword("wake", kw);
          wake_until_ns.store(now + window_ns);
          if (!quiet) {
            std::printf("[%s] WAKE  %s（ASR 识别，开唤醒窗口）\n", NowString().c_str(),
                        kw.c_str());
          }
        }
        if (spoken.empty()) return;  // 只说了唤醒词
        /* 文本兜底：ASR 把命令词/唤醒词听错、引擎那边又没报事件时（实测“地瓜地瓜”
           被听成“第八地瓜”，命令词条亮了但文字照样进了对话框），
           凡是“整句长得像某个命令词”的一律只算命令，不进对话。 */
        if (speech_agent_all::LooksLikeAnyCommandWord(spoken, cmd_words)) {
          web.PublishAsr(spoken, true, "命令词，不进入对话");
          if (!quiet) {
            std::printf("[%s] CMD   %s（像命令词，丢弃，不送对话）\n", NowString().c_str(),
                        spoken.c_str());
          }
          asr_mute_until_ns.store(now + kAsrMuteNs);
          drop_pre_req.store(true);
          raw_open_until_ns.store(0);
          raw_hot_frames.store(0);
          asr.ResetAll();
          return;
        }
        /* 这一句是真的要送进去了（或者要按“太短/未唤醒”丢掉）：残留到此为止。
           final 回来 = 已收口，后面挂着的声音都是上一句的尾巴，清预录、关闸、静音一段。
           注意放在“只说了唤醒词”之后：只说唤醒词不算收句，不能把紧跟着说的话掐掉。 */
        if (UtteranceChars(spoken) < kMinUtteranceChars) {
          /* 单个词（“嗯”“谢谢”“北京”这种）直接丢，不进对话；3 字以上才算一句话 */
          if (!quiet) {
            std::printf("[%s] DROP  %s（%d 字，不足 %d 字，按单个词丢弃）\n",
                        NowString().c_str(), spoken.c_str(), UtteranceChars(spoken),
                        kMinUtteranceChars);
          }
          web.PublishAsr(spoken, true, "太短，已忽略");
          return;
        }
        /* 到这儿才算是“一句真的说完了”：才清预录、关闸、静音一段。
           碎片（1~2 字）如果也走这套，连着说话时后半句会被 1.5 s 静音整段吃掉，
           表现就是“几乎识别不到内容”。 */
        asr_mute_until_ns.store(now + kAsrMuteNs);
        drop_pre_req.store(true);   // 预录由音频线程清（同一个 deque 只让一个线程动）
        raw_open_until_ns.store(0);
        raw_hot_frames.store(0);
        if (is_cmd_utterance(spoken)) {
          const size_t cmd_n = publish_cmd_hits(spoken);
          web.PublishAsr(spoken, true, "命令词，不进入对话");
          if (!quiet) {
            std::printf("[%s] CMD   %s（命令词 %zu 个，不送对话）\n", NowString().c_str(),
                        spoken.c_str(), cmd_n);
          }
          return;
        }
        if (st.wake_gate && now >= wake_until_ns.load()) {
          web.PublishAsr(spoken, true, "未唤醒，已忽略");
          if (!quiet) {
            std::printf("[%s] DROP  %s（未唤醒，已忽略；先说唤醒词）\n",
                        NowString().c_str(), spoken.c_str());
          }
          return;
        }
        /* 注意：这几条“丢弃”分支必须在页面上留下原因，
           否则会出现“实时识别有字、对话里什么都没有”的错觉 */
        if (dialogue.Busy() || dialogue.Speaking()) {
          if (!quiet) {
            std::printf("[%s] DROP  %s（正在回答，已忽略）\n", NowString().c_str(),
                        spoken.c_str());
          }
          web.PublishAsr(spoken, true, "正在回答，已忽略（想插话先喊唤醒词）");
          return;
        }
        std::string err;
        if (!dialogue.Submit(spoken, true, &err, asr.last_final_ms())) {
          std::fprintf(stderr, "[%s] DROP  提交失败：%s（%s）\n", NowString().c_str(),
                       err.c_str(), spoken.c_str());
          web.PublishAsr(spoken, true, "提交失败：" + err);
          return;
        }
        web.PublishAsr(spoken, true);
        /* 这句已经交给对话了：把 ASR 里挂着的一切当场作废（排队音频、半句话、
           分段结果、当前会话）。否则「说完 → 回答开始」这一秒多里新起的那半句
           会一直挂到回答结束，回答一完就接着吃麦克风，识别出来的正是
           上一句的尾巴——用户看到的就是“把我上次对话的后半段又给进去了”。 */
        asr.ResetAll();
        if (st.wake_gate) wake_until_ns.store(now + window_ns);  // 连续对话续期
        // 这里原本调 asr.Abort() 丢尾巴，但喂音频前 gated() 已经因为 busy 关了，
        // 尾巴根本进不了 ASR；反而多一次“会话销毁”，SDK 这边容易把线程攒住
        // （跑到后面线程数越堆越多、识别彻底没结果）。去掉。
      });
    }
  }


  /* 诊断开关：SPEECH_AGENT_DUMP_ASR=/tmp/asr_in.pcm 把真正喂进 ASR 的音频原样存下来。
     "识别不到内容"到底是音频被闸/静音切碎，还是引擎认不出，靠这份录音一锤定音。 */
  FILE* asr_dump = nullptr;
  if (const char* dp = std::getenv("SPEECH_AGENT_DUMP_ASR")) {
    asr_dump = std::fopen(dp, "wb");
    if (asr_dump && !quiet) std::printf("[diag] ASR 输入录音 → %s\n", dp);
  }
  auto dump_asr_audio = [&](const uint8_t* p, size_t n) {
    if (asr_dump != nullptr) {
      std::fwrite(p, 1, n, asr_dump);
      std::fflush(asr_dump);
    }
  };

  std::atomic<bool> gate_aborted{false};
  std::atomic<bool> raw_gate_open{false};   ///< 原始电平闸当前是不是开着（用来做边沿检测）
  std::atomic<bool> vad_input_open{false}, restore_wake_mode{false};
  // BOS 可能比 ASR 初始化或首个 REC 回调先到。只保留当前语段的起句请求，
  // 不回放已结束的语音，也不把播报/静音保护期间的声音留给下一句。
  std::mutex wake_feed_mu;  // 唤醒切段与所有输入源（含能量模式）互斥
  // 只保留通过静音/播报保护的连续 REC，按 VTN 时间切出回调前已说的问题。
  // 16 kHz mono S16，每毫秒 32 字节。流中断或时钟不可信时不猜测边界。
  std::vector<uint8_t> rec_tail;
  // 仅无声思考时保留连续 REC；不直接送识别，必须等正式唤醒边界。
  std::vector<uint8_t> thinking_tail;  // wake_feed_mu
  int64_t last_speaking_ns = 0;
  int64_t rec_clock_ms = 0;
  // 断流后清空旧窗口，不重写累计 REC 时钟。只允许本段连续采满 480 ms
  // 且绝对时钟仍与 VTN 端点吻合的音频参与回补。
  size_t clean_rec_bytes = 0;
  bool rec_continuous = false;
  int64_t wake_resume_ns = 0;  // 由 vad_start_mu 保护
  // 已切出唤醒后 REC 时按实际采样量确认接续，不依赖回调调度延迟。
  int wake_rec_ms = -1;  // 由 vad_start_mu 保护，-1 表示没有可信切点
  std::mutex vad_start_mu;
  bool vad_start_pending = false;
  bool vad_resume_after_mute = false;  // 仅静音保护内开始、结束后仍在说的语段
  auto block_vad = [&]() {
    std::lock_guard<std::mutex> lk(vad_start_mu);
    rec_tail.clear();
    wake_rec_ms = -1;
    vad_start_pending = false;
    if (cmd_hold.load() || dialogue.Busy() || dialogue.Speaking()) vad_resume_after_mute = false;
    if (vad_endpoint && vad_input_open.exchange(false)) asr.ClearVadInput();
  };
  auto feed_asr = [&](const uint8_t* data, size_t bytes, bool aec_frame = false, bool rec = false) {
    std::lock_guard<std::mutex> input(wake_feed_mu);
    if (rec) {
      const auto now = NowNs();
      const auto prev = last_engine_audio_ns.exchange(now);
      if ((prev && now - prev > 400000000LL) || !aec_frame) {
        clean_rec_bytes = 0;
        thinking_tail.clear();
        std::lock_guard<std::mutex> lk(vad_start_mu);
        rec_tail.clear();
        wake_rec_ms = -1;
      }
      if (aec_frame) clean_rec_bytes = std::min<size_t>(480 * 32, clean_rec_bytes + bytes);
      rec_continuous = clean_rec_bytes >= 480 * 32;
      rec_clock_ms = (engine_audio_bytes.fetch_add(bytes) + bytes) / 32;
    }
    if (!asr.inited() || g_stop.load()) return;

    const auto frame_now = NowNs();
    if (dialogue.Speaking()) last_speaking_ns = frame_now;
    if (rec && aec_frame && rec_continuous && vad_endpoint && dialogue.Busy() &&
        frame_now - last_speaking_ns >= kAecGuardNs && !cmd_hold.load() &&
        frame_now >= asr_mute_until_ns.load() && store.Get().barge_in) {
      thinking_tail.insert(thinking_tail.end(), data, data + bytes);
      if (thinking_tail.size() > 320 * 32) thinking_tail.erase(thinking_tail.begin(), thinking_tail.end() - 320 * 32);
    } else thinking_tail.clear();
    if (drop_pre_req.exchange(false)) drop_pre_ring("这句已收口");
    /* 命令词中止：把这一句“就地收口”，不再往里喂音频。
       注意这里**不能**用 ResetAll()/Abort() —— 实测在解码中途销毁会话会把厂商 SDK
       卡死（17:25:20 起 SDK 日志停在 “session created successfully”，此后再无识别）。
       Finish() 是正常收句路径（“麦克风安静 2s 收口”用的就是它），只让这一句结束，
       会话由引擎自己销毁。 */
    if (cmd_abort_pending.exchange(false)) {
      asr.Finish();
      if (!quiet) {
        std::printf("[%s] CMD   ASR 因命令词就地收口这一句（不继续喂音频）\n",
                    NowString().c_str());
      }
    }
    /* 中止期：这一句是命令词，音频整段不喂。安静 400 ms（或 4 s 兜底）后放开。
       放开后再留 800 ms 的“丢弃窗”，兜住中止前已经在解码机上跑着的那一条结果。 */
    if (cmd_hold.load()) {
      const int64_t now = NowNs();
      if (now - last_loud_ns.load() < kCmdQuietNs && now < cmd_hold_deadline_ns.load()) {
        block_vad();
        drop_pre_ring("命令词中止期", /*log=*/false);
        return;
      }
      cmd_hold.store(false);
      cmd_drop_until_ns.store(now + kCmdLateDropNs);
      if (!quiet) {
        std::printf("[%s] CMD   中止结束（安静 %lld ms），恢复收下一句\n", NowString().c_str(),
                    static_cast<long long>((now - last_loud_ns.load()) / 1000000));
      }
    }
    /* 一句话已经交给大模型（或被判定丢弃）之后的静音期：麦克风上这会儿挂着的
       全是上一句的尾巴、扬声器残响、AEC 漏过去的回声。整段丢掉，别让它和
       下一句拼在一起（“我说完了、没再说话，却把前面的话又答了一遍”）。 */
    if (NowNs() < asr_mute_until_ns.load()) {
      block_vad();
      drop_pre_ring("刚交完一句，静音期", /*log=*/false);
      return;
    }
    if (gated(aec_frame)) {
      // 朗读/思考期间的音频不能留：那是机器自己的声音，补喂回去就成了自激
      block_vad();
      drop_pre_ring("朗读/思考期间", /*log=*/false);
      return;
    }
    const speech_agent_all::Settings st = store.Get();
    if (st.wake_gate && NowNs() >= wake_until_ns.load()) {
      // 唤醒窗口已过期：整段音频都不送进 ASR（也就不可能出现“待唤醒”却还在识别）
      block_vad();
      drop_pre_ring("未唤醒", /*log=*/false);
      if (!gate_aborted.exchange(true)) asr.Abort();
      return;
    }
    gate_aborted.store(false);
    /* 免唤醒模式下必须再加一道“麦克风真的响了”的闸：
       6mic 的引擎流被 AGC 处理过，静音时电平贴着 ASR 门限，单靠 asr_energy_db
       判不住（实测空闲 45 秒能自己识别出“谢谢”）。原始电平只看现场声音，
       人一开口就抬 10 dB 以上，拿它做前置门控最稳。
       引擎流喂进来的时候用这个闸；raw 源本身就是原始音频，不用再闸一次。 */
    /* 回答刚结束：下一句必须从“安静”开始（见 wait_next_utterance 的说明）。
       用 last_loud_ns 判真实静音：raw_open_until_ns 是 2 s 的闸保持期，不能代表
       “房间已经静了”。否则回答结束后的闸保持期会把紧接着开口的用户一直挡到
       3 s 上限，只留下句尾。最多等 3 s。 */
    if (wait_next_utterance.load()) {
      const int64_t now = NowNs();
      const int64_t waited = now - wait_since_ns.load();
      const int64_t quiet_for = now - last_loud_ns.load();
      if (aec_frame) {
        // 已消回声的连续输入不用等用户先停顿，否则紧接回答开口会丢句首。
        wait_next_utterance.store(false);
      } else if (quiet_for > kWaitQuietNs || waited > kWaitQuietMaxNs) {
        wait_next_utterance.store(false);
        if (!quiet) {
          std::printf("[%s] RESET 链路已安静（等了 %lld ms，末次有声 %lld ms 前），开始收下一句\n",
                      NowString().c_str(), static_cast<long long>(waited / 1000000LL),
                      static_cast<long long>(quiet_for / 1000000LL));
          std::fflush(stdout);
        }
      } else {
        block_vad();
        drop_pre_ring("回答刚结束，等安静", /*log=*/false);
        return;
      }
    }
    if (vad_endpoint) {
      std::lock_guard<std::mutex> lk(vad_start_mu);
      if (rec && aec_frame && !st.wake_gate) {
        if (wake_rec_ms >= 0) wake_rec_ms = std::min(1000, wake_rec_ms + int(bytes / 32));
        constexpr size_t cap = 480 * 32;
        rec_tail.insert(rec_tail.end(), data, data + bytes);
        if (rec_tail.size() > cap) rec_tail.erase(rec_tail.begin(), rec_tail.end() - cap);
      } else rec_tail.clear();
      vad_input_open.store(true);
      if (vad_start_pending) {
        vad_start_pending = false;
        if (!quiet) std::fprintf(stderr, "[ASR] 已收到可用音频，接续当前 VAD 语段\n");
        asr.OnVadBegin();
      }
      last_asr_feed_ns.store(NowNs());
      dump_asr_audio(data, bytes);
      asr.FeedAudio(data, bytes);
      return;
    }
    if (asr_source != "raw" && NowNs() > raw_open_until_ns.load()) {
      /* 只在“开→关”的那一下收口。以前这里每 32 ms 的音频块都会走一遍，
         安静时日志会被「清掉预录残留 32 ms」刷屏（实测 50 秒 1161 条）。 */
      const bool was_open = raw_gate_open.exchange(false);
      /* 闸关着：这段音频不进 ASR，但必须留进预录环——这道闸是 200 ms 一次的电平
         事件开的，还要连续两帧（最多 400 ms）才开门，句首那一两个字正好落在闸关的
         这段时间里。以前这里每块都 drop_pre_ring 清一次环（日志里
         「清掉预录残留 32 ms」刷屏就是它），环里永远只有刚推入的这一块，闸一开
         “补喂句首 0 ms”，等于没有补喂 → 句首吞字。 */
      {
        std::lock_guard<std::mutex> lk(pre_mu);
        pre_ring.push_back(PreBlock{NowNs(), std::vector<uint8_t>(data, data + bytes)});
        pre_ring_bytes += bytes;
        while (pre_ring_bytes > kPreRingMax && !pre_ring.empty()) {
          pre_ring_bytes -= pre_ring.front().pcm.size();
          pre_ring.pop_front();
        }
      }
      if (!was_open) {
        return;   // 闸一直关着：只攒预录，不碰 ASR
      }
      if (!gate_aborted.exchange(true)) {
        /* 麦克风已经安静 2 秒：这时若还挂着半句话，要“收口”而不是“丢弃”。
           6mic 的引擎流被 AGC 抬着，人一停嘴，AGC 会把电平顶在断句门限之上，
           VAD 收不住句；等这道闸一关，Abort 会把已经识别出文字的半句整段扔掉——
           网页上只剩一行“实时识别”的残影，对话框永远等不到这句。
           但反过来，噪声（风扇/桌响）也能把闸顶开、被 VAD 拖成一句，这时收口就会
           每隔十几秒往对话框里推一句“几个要是”。所以先看原始电平这半句里累计
           有多少“像人声”的时间，够长才收口，纯噪声照旧丢弃。 */
        const int speech_ms = raw_speech_ms.load();
        const double peak = raw_peak_db.load();
        const double floor_db = raw_floor_db.load();
        if (asr.in_speech()) {
          /* 只要 ASR 这边已经开口，就交给它定稿——这句话算不算一句话，由识别
             出来的字数和内容决定（单个词在后面按 kMinUtteranceChars 丢掉），
             这里不再拿原始电平去猜。以前这里 Abort 会把已经识别出文字的半句
             整段扔掉，网页上只剩一行实时识别的残影。
             （像人声/峰值/底噪只是留个现场记录，方便以后调阈值。） */
          if (!quiet) {
            std::printf("[%s] ASR   麦克风安静 2s，收口送识别（像人声 %d ms，峰值 %.0f dB，底噪 %.0f dB）\n",
                        NowString().c_str(), speech_ms, peak, floor_db);
          }
          asr.Finish();
        } else {
          asr.Abort();
        }
      }
      // 闸已经关了：这句到这里就结束，ring 里的东西是“收口之后”的音频，不许补喂
      drop_pre_ring("麦克风安静，已收口");
      return;
    }
    raw_gate_open.store(true);
    /* 闸刚打开：先把闸关期间攒下的引擎流补喂进去，句首的一两个字才不会被吃掉。
       补喂完再喂当前帧，顺序和实时一致。但只补“刚刚”的：ring 里最老一帧要是
       已经超过 kPreRingFreshNs，那说明这中间闸关了不止一瞬（等唤醒词/收口/停播），
       里头的音频是上一句话的残响，补回去就是“同一句话答两遍”。 */
    if (!pre_ring.empty()) {
      std::lock_guard<std::mutex> lk(pre_mu);
      const int64_t age = NowNs() - pre_ring.front().ns;
      if (age > kPreRingFreshNs) {
        const size_t dropped = pre_ring_bytes;
        pre_ring.clear();
        pre_ring_bytes = 0;
        if (!quiet) {
          std::printf("[%s] ASR   丢弃过期预录 %zu ms（%.1f 秒前的声音，不回放）\n",
                      NowString().c_str(), dropped * 1000 / 32000,
                      static_cast<double>(age) / 1e9);
        }
      } else {
        const size_t flushed = pre_ring_bytes;
        for (const auto& blk : pre_ring) {
          dump_asr_audio(blk.pcm.data(), blk.pcm.size());
          asr.FeedAudio(blk.pcm.data(), blk.pcm.size());
        }
        if (!quiet) {
          std::printf("[%s] ASR   补喂句首 %zu ms（闸打开之前的那段）\n",
                      NowString().c_str(), flushed * 1000 / 32000);
        }
        pre_ring.clear();
        pre_ring_bytes = 0;
      }
    } else if (!quiet && NowNs() - last_pre_empty_log_ns.load() > 1000000000LL) {
      // 限流：闸开着时每个音频块都会走到这里，不限制会把日志刷爆
      last_pre_empty_log_ns.store(NowNs());
      std::printf("[%s] ASR   闸打开，预录环为空（没有可补的句首）\n", NowString().c_str());
    }
    last_asr_feed_ns.store(NowNs());
    dump_asr_audio(data, bytes);
    asr.FeedAudio(data, bytes);
  };

  // ---------------- 离线 wav 模式 ----------------
  if (!wav_path.empty()) {
    if (!use_asr) {
      std::fprintf(stderr, "--wav 需要启用 ASR\n");
      return 2;
    }
    if (asr.Init() != 0) {
      std::fprintf(stderr, "ASR 初始化失败\n");
      return 1;
    }
    asr.SetSilenceMs(store.Get().asr_silence_ms);
    asr.SetThresholdDb(store.Get().asr_energy_db);
    asr.SetInputGainDb(asr_gain_db);
    web.SetAsrReady(true);
    std::vector<int16_t> samples;
    std::string err;
    if (!ReadWavMono16k(wav_path, &samples, &err)) {
      std::fprintf(stderr, "--wav %s: %s（需要 16kHz/单声道/PCM16）\n", wav_path.c_str(),
                   err.c_str());
      return 1;
    }
    if (!quiet) {
      std::printf("== 离线对话 ==\n  wav: %s (%.2f s)\n", wav_path.c_str(),
                  static_cast<double>(samples.size()) / 16000.0);
    }
    FeedWavRealtime(&asr, samples);
    asr.Finish();

    const auto t0 = std::chrono::steady_clock::now();
    while (!g_stop.load()) {
      const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      if (el > 90.0) break;
      if (dialogue.total_replies() > 0 && !dialogue.Busy() && !dialogue.Speaking()) break;
      if (dialogue.total_errors() > 0 && !dialogue.Busy()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    for (const auto& t : dialogue.Turns()) {
      std::printf("  %-9s %s\n", t.role.c_str(), t.text.c_str());
    }
    if (hold_sec > 0) {
      // 离线跑完后继续供网页一段时间（方便截图/看气泡里的三段耗时）
      if (!quiet) std::printf("  hold     : 继续服务 %d 秒\n", hold_sec);
      for (int i = 0; i < hold_sec * 10 && !g_stop.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
    dialogue.Stop();
    tts.DeInit();
    asr.DeInit();
    web.Stop();
    return 0;
  }

  // ---------------- 音频前端 ----------------
  speech_agent_audio::Config cfg;
  cfg.micphone_name = micphone_name;
  cfg.mic_type = mic_type;
  // VAD 的后端点超时 = 网页「停顿判定」：VAD 连续这么久没检测到人声就断句。
  // --vad-eos 仍可显式覆盖（离线调试用）。
  cfg.vad_eos_timeout = vad_eos_given ? vad_eos : store.Get().asr_silence_ms;
  cfg.cfg_root_path = audio_cfg_root;
  if (cfg.cfg_root_path.empty()) {
    std::fprintf(stderr, "找不到音频资源目录（需要 res/vtn/vtn.ini）\n");
    return 1;
  }
  speech_agent_audio::Engine engine(cfg);

  bool unit_decided = false;
  bool auto_radians = false;
  auto to_degrees = [&](float raw) -> double {
    if (!unit_decided) {
      unit_decided = true;
      if (!doa_radians && std::fabs(raw) <= 6.2833 &&
          std::fabs(raw - std::nearbyint(raw)) > 1e-4) {
        auto_radians = true;
      }
    }
    double deg = (doa_radians || auto_radians) ? raw * 180.0 / M_PI : raw;
    if (mic_type == "4mic") {
      deg = std::fmod(deg, 360.0);
      if (deg < 0) deg += 360.0;
      if (deg > 180.0) deg = 360.0 - deg;
    } else {
      deg = std::fmod(deg, 360.0);
      if (deg < 0) deg += 360.0;
    }
    return deg;
  };


  // VTN 唤醒资源里存的是拼音，给界面显示成中文
  auto pretty_keyword = [](const std::string& s) -> std::string {
    return speech_agent_all::PrettyWakeKeyword(s);
  };

  // 离线 WAV 已在上方返回。这里是实时采集路径，必须在启动回调前配置。
  asr.SetExternalVad(true);
  asr.SetVadEndpoint(vad_endpoint);
  engine.SetEventCallback([&](const speech_agent_audio::Event& ev) {
    using ET = speech_agent_audio::EventType;
    switch (ev.type) {
      case ET::kDoa: {
        const double deg = to_degrees(ev.angle);
        web.PublishDoa(deg);
        if (!quiet) std::printf("[%s] DOA   %.1f°\n", ev.timestamp.c_str(), deg);
        break;
      }
      case ET::kVadBegin: {
        if (vad_endpoint && use_asr) {
          std::lock_guard<std::mutex> lk(vad_start_mu);
          const char* reason = nullptr;
          const auto now = NowNs();
          vad_start_pending = false;
          vad_resume_after_mute = false;
          wake_resume_ns = 0;
          wake_rec_ms = -1;
          if (cmd_hold.load()) reason = "命令词保护";
          else if (dialogue.Busy() || dialogue.Speaking()) reason = "正在回答或播报";
          else if (store.Get().wake_gate && now >= wake_until_ns.load()) reason = "未唤醒（免唤醒请用 --wake-gate 0）";
          else if (now < asr_mute_until_ns.load()) {
            vad_resume_after_mute = true;
            reason = "静音保护期";
          } else if (!asr.inited() || !vad_input_open.load()) {
            vad_start_pending = true;
            reason = !asr.inited() ? "ASR 尚未就绪，已结束的语句不会回放" : "等待第一帧可用音频";
          } else {
            asr.OnVadBegin();
          }
          if (reason && !quiet) std::fprintf(stderr, "[ASR] VAD BOS 未立即起句：%s\n", reason);
        }
        web.PublishVad(true);
        break;
      }
      case ET::kVadMid:
        if (vad_endpoint && ev.text != "pause") {
          std::lock_guard<std::mutex> lk(vad_start_mu);
          // 只用持续人声确认同段连说。REC 领先 VAD 收尾，过早启动会把下一句的
          // 开头划给旧 FINISH。新 BOS 不等此窗口，直接从保留的 REC 起句。
          constexpr int kWakeContinuationMs = 560;
          const bool confirmed = wake_rec_ms >= 0 ? wake_rec_ms >= kWakeContinuationMs
                                                  : NowNs() >= wake_resume_ns;
          if (vad_resume_after_mute && confirmed && vad_input_open.load() && NowNs() >= asr_mute_until_ns.load() &&
              !cmd_hold.load() && !dialogue.Busy() && !dialogue.Speaking() &&
              (!store.Get().wake_gate || NowNs() < wake_until_ns.load())) {
            vad_resume_after_mute = false;
            wake_rec_ms = -1;
            if (!quiet) std::fprintf(stderr, "[ASR] 静音保护结束，VAD 仍有人声，接续本句\n");
            asr.OnVadBegin();
          }
        }
        web.PublishVad(true);
        break;
      case ET::kVadEnd:
        {
          std::lock_guard<std::mutex> lk(vad_start_mu);
          if (vad_start_pending && !quiet) std::fprintf(stderr, "[ASR] 语段结束前未收到可用输入，请在 ASR 就绪后重说\n");
          vad_start_pending = false;
          vad_resume_after_mute = false;
          wake_resume_ns = 0;
          wake_rec_ms = -1;
          asr.OnVadEnd();
        }
        web.PublishVad(false);
        restore_wake_mode.store(true);  // 不在 VAD 回调内重入 VTN
        break;
      case ET::kVadWaitTimeout:
        block_vad();
        web.PublishVad(false);
        break;
      case ET::kWakeup: {
        // 不依赖门控开关或 ASR 猜出的文字。在通知 UI 前切掉旧句和两层预录。
        if (g_stop.load()) break;
        std::lock_guard<std::mutex> input(wake_feed_mu);
        const bool thinking_only = !thinking_tail.empty() && dialogue.Busy() && !dialogue.Speaking() &&
            store.Get().barge_in && NowNs() - last_speaking_ns >= kAecGuardNs;
        {
          std::lock_guard<std::mutex> lk(vad_start_mu);
          if (use_asr && asr.inited()) asr.CancelForWake();
          drop_pre_ring("唤醒切段", false);
          raw_open_until_ns.store(0);
          raw_hot_frames.store(0);
          vad_input_open.store(false);
          vad_start_pending = false;
          // 连说时可能不再发 BOS。只允许后续真实 MID 接续，pause/FINISH 不起句。
          // 这期间仍收集唤醒后的预录；新的 BOS 不需要等待。
          vad_resume_after_mute = vad_endpoint && use_asr;
          const int64_t lag = ev.wake_end_ms > 0 ? rec_clock_ms - ev.wake_end_ms : -1;
          if (thinking_only) rec_tail.swap(thinking_tail);
          thinking_tail.clear();
          const bool aligned = rec_continuous && vad_resume_after_mute && asr.inited() && !store.Get().wake_gate &&
              !cmd_hold.load() && (thinking_only || !gated(true)) && NowNs() >= asr_mute_until_ns.load() &&
              NowNs() - last_engine_audio_ns.load() < 320000000LL && lag >= 80 && lag <= 320 &&
              rec_tail.size() >= static_cast<size_t>(lag * 32);
          size_t n = 0;
          if (aligned) {
            // 4mic: VTN end_ms 比 REC 中紧接的音节起点可晚约一帧回调。
            // 在等待 MID 确认期间保留边界上下文；旧 FINISH 先到则裁去此边界。
            static const uint8_t silence[200 * 32] = {};
            asr.FeedAudio(silence, sizeof(silence));
            n = std::min(rec_tail.size(), static_cast<size_t>((lag + 60) * 32));
            dump_asr_audio(rec_tail.data() + rec_tail.size() - n, n);
            asr.FeedAudio(rec_tail.data() + rec_tail.size() - n, n);
          }
          rec_tail.clear();
          // 已按音频边界切段时只需等待一次持续人声确认；否则沿用保守保护时间。
          wake_rec_ms = aligned ? static_cast<int>(lag) : -1;
          wake_resume_ns = NowNs() + 480000000LL;
          if (!quiet) std::fprintf(stderr, "[ASR] wake cut: REC-end=%lld ms, retained=%lld ms\n",
                                  (long long)lag, (long long)(n / 32));
        }
        const std::string kw = pretty_keyword(ev.text);
        web.PublishKeyword("wake", kw);
        if (!quiet) std::printf("[%s] WAKE  %s\n", ev.timestamp.c_str(), kw.c_str());
        const speech_agent_all::Settings st = store.Get();
        if (st.wake_gate) {
          wake_until_ns.store(NowNs() +
                              static_cast<int64_t>(st.wake_window_sec) * 1000000000LL);
        }
        if (st.barge_in && (dialogue.Busy() || dialogue.Speaking())) {
          const int guard_ms = thinking_only && !dialogue.Speaking() ? 0 : barge_mute_ms;
          dialogue.Cancel();
          /* 打断之后喇叭缓冲里还剩一截没播完的语音，AEC 又拿不到 TTS 的参考，
             这几百毫秒会原样回到麦克风里。以前就这么被识别成“用户新的一句话”
             （日志：BARGE 之后 0.8 s 出现 voice begin，识别出的是回复里的半句）。
             这里把音频链路清干净再重新收音。 */
          /* 但不能按 1.2 s 挡：用户喊完唤醒词就已经在说问题了。
             「1.2 s 静音 + 朗读守卫 800 ms」= 两秒耳朵是关着的，现象就是
             “有 TTS 时土豆土豆+问题识别不到内容，没 TTS 时正常”。
             TtsEngine::Stop() 是 snd_pcm_drop + prepare，喇叭已经当场断掉，
             剩下的只是空中残响，挡 400 ms 足够；朗读守卫的计时直接推到过去。 */
          const int64_t t = NowNs();
          barge_ns.store(t);
          last_busy_ns.store(t - kListenGuardNs - 1);   // 立刻解除朗读后的 800 ms 静默
          asr_mute_until_ns.store(t + static_cast<int64_t>(guard_ms) * 1000000LL);
          drop_pre_req.store(false);  // 唤醒前的预录已清理
          raw_open_until_ns.store(0);
          raw_hot_frames.store(0);
          if (!quiet) {
            std::printf(
                "[%s] BARGE 唤醒词打断（停朗读，%d ms 后继续收音；此刻 raw %.0f dB / aec %.0f "
                "dB）\n",
                ev.timestamp.c_str(), guard_ms, raw_level_db.load(),
                aec_level_db.load());
          }
        }
        break;
      }
      case ET::kCommandWord: {
        const std::string kw = pretty_keyword(ev.text);
        /* 命令词这一句不做识别：事件一到就中止会话、停喂音频（实测引擎报词比 ASR 出
           结果早 1~3 秒，中止的是还没跑完的那句）。以前是“让它跑完再把结果丢掉”，
           白烧 1.2~4.8 秒解码，乱码还会先在识别面板里闪一下。 */
        const int64_t now = NowNs();
        last_loud_ns.store(now);            // 从“现在还在说”开始数安静时长
        cmd_hold.store(true);
        cmd_hold_deadline_ns.store(now + kCmdHoldMaxNs);
        cmd_drop_until_ns.store(now + kCmdHoldMaxNs);
        cmd_abort_pending.store(true);
        drop_pre_req.store(true);
        web.PublishKeyword("cmd", kw);
        if (!quiet) {
          std::printf("[%s] CMD   %s（这一句不跑识别）\n", ev.timestamp.c_str(), kw.c_str());
        }
        break;
      }
      default:
        break;
    }
    std::fflush(stdout);
  });
  engine.SetLevelCallback([&](double db) {
    // 音量条现在画的是“降噪后识别音频”的电平，必须和电平事件同频刷新，
    // 否则 asr_db 还停在上一秒（1Hz），网页上就是一顿一顿的。
    if (asr.inited()) {
      // 唤醒词门控/超时的时候音频根本不进 ASR，last_db() 会一直停在最后一帧上，
      // 网页上就成了“没声音却始终显示 +19 dB”。300ms 没喂数据就按“无信号”上报。
      const bool fed = NowNs() - last_asr_feed_ns.load() < 300000000LL;
      web.SetAsrMeter(fed ? asr.last_db() : -96.0, asr.floor_db(),
                      fed && asr.vad_ready());
    }
    web.PublishLevel(db);
    raw_level_db.store(db);
    /* 命令词中止期靠“够响”判断人还没停：只要电平还在闸门限之上就刷新 */
    if (db > raw_floor_db.load() + kRawGateDb) last_loud_ns.store(NowNs());
    /* 朗读/思考期间的声音是这台机器自己发出来的：既不能拿来当底噪（会把底噪抬上去，
       人说话反而顶不开闸），也不能拿来开门（放完音还留 2 s 回声尾巴）。
       所以这段时间只报电平，不更新底噪、不累积“像人声”。 */
    const bool self_noisy = dialogue.Speaking() || dialogue.Busy();
    // 底噪跟踪：往下走得快（安静下来才算底噪），往上爬得极慢（别把持续说话当底噪）
    double f = raw_floor_db.load();
    if (!self_noisy) {
      if (f <= -95.0) {
        f = db;   // 第一帧：把当前电平当底噪起点，别从 -96 慢慢爬
      } else if (db < f) {
        f += (db - f) * 0.5;   // 静下来：快速跟到底（别让底噪虚高把闸一直开着）
      } else {
        f += (db - f) * 0.02;  // 环境变吵：~10 s 跟上，不然房间一吵闸就常开
      }
      if (f < -95.0) f = -95.0;
      if (f > -20.0) f = -20.0;
      raw_floor_db.store(f);
      /* 抬起来要连续两帧（约 200 ms）都在门限之上才开门：
         单个脉冲（开关电源、风扇启动、TTS 残余）不该把 ASR 放进来。 */
      if (!vad_endpoint && db > f + kRawGateDb) {
        if (raw_hot_frames.load() < 10) raw_hot_frames.fetch_add(1);
        if (db > f + kRawFastDb) raw_hot_frames.store(2);   // 明显在说话：别等第二帧
        if (raw_hot_frames.load() >= 2) {
          const bool was_open = NowNs() <= raw_open_until_ns.load();
          raw_open_until_ns.store(NowNs() + kRawHoldNs);
          if (!was_open && !quiet) {
            std::printf("[%s] RAW  闸打开（电平 %.1f dB，底噪 %.1f dB）\n",
                        NowString().c_str(), db, f);
          }
        }
      } else {
        raw_hot_frames.store(0);
      }
    } else {
      raw_hot_frames.store(0);
    }
    /* 这一句里“像人声”的时间累计（电平事件 200 ms 一次）：收口时用来区分
       “真的是人说了半句”和“噪声把闸顶开、又被 AGC 拖成一句”。 */
    if (asr.inited() && asr.in_speech()) {
      if (db > raw_peak_db.load()) raw_peak_db.store(db);
      if (db > f + kRawSpeechDb) raw_speech_ms.store(raw_speech_ms.load() + kLevelEventMs);
    } else {
      raw_speech_ms.store(0);
      raw_peak_db.store(-96.0);
    }
  });

  const bool enable_dual = mic_type == "4mic" && asr_source != "raw";
  auto update_dual = [&]() {
    if (use_asr && track_ring) {
      engine.SetContinuousOutput(!store.Get().wake_gate);
      engine.PauseRingTracking(dialogue.Busy() || dialogue.Speaking() || cmd_hold.load());
    }
    if (enable_dual) engine.SetContinuousOutput(!store.Get().wake_gate);
  };
  update_dual();
  if (use_asr) {
    if (asr_source == "engine" || asr_source == "auto") {
      engine.SetAsrAudioCallback([&](const uint8_t* data, size_t bytes) {
        feed_asr(data, bytes, enable_dual && !store.Get().wake_gate, true);
      });
    }
    if (asr_source == "vad" || asr_source == "auto") {
      engine.SetVadAudioCallback([&](const uint8_t* data, size_t bytes) {
        const int64_t vnow = NowNs();
        last_vad_audio_ns.store(vnow);
        vad_audio_bytes.fetch_add(bytes);
        /* AEC 诊断：把 VTN 处理后的 VAD 音频算个电平，和原始麦克风对比。
           播放时两者差得越多，说明回声消除越有效 */
        if (debug_aec && bytes >= sizeof(int16_t)) {
          const int16_t* pcm = reinterpret_cast<const int16_t*>(data);
          const size_t n = bytes / sizeof(int16_t);
          double acc = 0.0;
          for (size_t i = 0; i < n; ++i) {
            const double v = static_cast<double>(pcm[i]) / 32768.0;
            acc += v * v;
          }
          const double rms = std::sqrt(acc / static_cast<double>(n));
          double db = 20.0 * std::log10(rms + 1e-9);
          if (db < -96.0) db = -96.0;
          aec_level_db.store(db);
          if (vnow - last_vad_log_ns.load() > 1000000000LL) {
            last_vad_log_ns.store(vnow);
            std::printf("[aec] raw %6.1f dB | vtn %6.1f dB | 差 %5.1f dB | speaking=%d\n",
                        raw_level_db.load(), aec_level_db.load(),
                        raw_level_db.load() - aec_level_db.load(),
                        dialogue.Speaking() ? 1 : 0);
            std::fflush(stdout);
          }
        }
        if (asr_source != "vad") {
          // 免唤醒 4mic：VAD 仅用于断句，REC 缺席时由 AEC0 接管 ASR。
          if (enable_dual && !store.Get().wake_gate) return;
          if (NowNs() - last_engine_audio_ns.load() < 500000000LL) return;
        }
        feed_asr(data, bytes);
      });
    }
    if (mic_type == "4mic" && asr_source == "auto") {
      engine.SetAecAudioCallback([&](const uint8_t* data, size_t bytes) {
        const auto n = NowNs();
        last_aec_audio_ns.store(n);
        if (n - last_engine_audio_ns.load() < 500000000LL ||
            (store.Get().wake_gate && n - last_vad_audio_ns.load() < 500000000LL)) return;
        if (aec_audio_bytes.fetch_add(bytes) == 0 && !quiet)
          std::printf("[aec] 4mic AUDIO_AEC0 连续音频已接入，保护期 160 ms\n");
        feed_asr(data, bytes, true);
      });
    }
    if (asr_source == "raw" || asr_source == "auto") {
      engine.SetRawAudioCallback([&](const uint8_t* data, size_t bytes) {
        if (asr_source == "auto") {
          const int64_t n = NowNs();
          if (n - last_engine_audio_ns.load() < 500000000LL) return;
          if ((!enable_dual || store.Get().wake_gate) && n - last_vad_audio_ns.load() < 500000000LL) return;
          if (n - last_aec_audio_ns.load() < 300000000LL) return;
        }
        raw_audio_bytes.fetch_add(bytes);
        feed_asr(data, bytes);
      });
    }
  }

  if (engine.Init() != 0) {
    std::fprintf(stderr, "音频引擎初始化失败（麦克风 %s）\n", micphone_name.c_str());
    dialogue.Stop();
    tts.DeInit();
    web.Stop();
    return 1;
  }
  if (engine.Start() != 0) {
    std::fprintf(stderr, "启动采集失败\n");
    engine.DeInit();
    return 1;
  }

  if (!quiet) {
    std::printf("  device   : %s (%s)\n", micphone_name.c_str(), mic_type.c_str());
    std::printf("  llm      : %s / %s\n", settings.base_url.c_str(), settings.model.c_str());
  }

  // ASR 初始化要约 30 秒（新模型：加载 + 创建会话 27 s）：放后台线程，网页/采集先跑起来
  std::thread asr_thread;
  if (use_asr && !asr_cfg.resource_path.empty()) {
    asr_thread = std::thread([&] {
      if (!quiet) std::printf("  asr      : 初始化中（约 30 秒：模型加载 + 会话预创建）...\n");
      std::fflush(stdout);
      if (asr.Init() == 0) {
        asr.SetSilenceMs(store.Get().asr_silence_ms);
        asr.SetThresholdDb(store.Get().asr_energy_db);
        asr.SetInputGainDb(asr_gain_db);
        web.SetAsrReady(true);
        if (!quiet) {
          std::printf("  asr      : 就绪（%s 断句，停顿 %dms）\n",
                      vad_endpoint ? "VAD BOS/SPEECH_FINISH" : "能量", vad_endpoint ? cfg.vad_eos_timeout : asr.silence_ms());
          std::printf("  ready    : %s；Ctrl-C 退出\n", store.Get().wake_gate ? "请先说唤醒词" : "免唤醒，可以说话了");
          std::fflush(stdout);
        }
      } else {
        std::fprintf(stderr, "ASR 初始化失败（网页/前端继续运行）\n");
      }
    });
  }

  if (!quiet) {
    if (!use_asr) std::printf("  audio    : 仅音频前端，未启用 ASR\n");
    else if (asr_cfg.resource_path.empty()) std::fprintf(stderr, "[ASR] 找不到识别资源，请检查 --asr-res\n");
    else std::printf("  audio    : 采集已启动，VAD 可先亮起；请等 ASR 就绪后再说话\n");
    std::fflush(stdout);
  }

  /* 音源诊断：每秒把三条流的字节数推给页面（/api/state → stats.asr_*），
     用来判断 ASR 现在吃的是“原始流(没 AEC)”还是“VTN 处理后的流” */
  auto active_source = [&]() -> std::string {
    if (asr_source != "auto") return asr_source;
    const int64_t now = NowNs();
    if (now - last_engine_audio_ns.load() < 500000000LL) return "engine";
    if ((!enable_dual || store.Get().wake_gate) && now - last_vad_audio_ns.load() < 500000000LL) return "vad";
    if (now - last_aec_audio_ns.load() < 300000000LL) return "aec";
    return "raw";
  };

  auto want_snapshot = [&]() -> int { return store.Get().asr_silence_ms; };

  const auto start_ts = std::chrono::steady_clock::now();
  int64_t last_stat_ns = 0;
  while (!g_stop.load()) {
    if (duration > 0) {
      const auto el = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now() - start_ts).count();
      if (el >= duration) break;
    }
    const int64_t now_ns = NowNs();
    update_dual();
    if (restore_wake_mode.exchange(false)) engine.SwitchWakeMode("main");
    if (now_ns - last_stat_ns > 1000000000LL) {
      last_stat_ns = now_ns;
      {
        // 网页滑块改了「停顿判定」：每秒对一次，改了立刻生效（不用重启）
        const int want = store.Get().asr_silence_ms;
        if (vad_endpoint && !vad_eos_given && want != engine.VadEosTimeout() && !asr.in_speech()) {
          if (engine.SetVadEosTimeout(want) < 0)
            std::fprintf(stderr, "VAD 停顿设置失败，保留原值 %dms\n", engine.VadEosTimeout());
        }
        if (asr.inited() && want != asr.silence_ms()) asr.SetSilenceMs(want);
        // 网页滑块改了「断句能量」：同样每秒对一次
        const double want_db = store.Get().asr_energy_db;
        if (asr.inited() && std::abs(want_db - asr.threshold_db()) > 1e-3) {
          asr.SetThresholdDb(want_db);
          std::fprintf(stderr, "[%s] ASR   断句能量 -> %.1f dB（网页滑块，立即生效）\n",
                       NowString().c_str(), want_db);
          std::fflush(stderr);
        }
      }
      if (::getenv("SPEECH_AGENT_DEBUG_SYNC") != nullptr) {
        std::fprintf(stderr, "[sync] want=%d vad_eos=%d asr=%d inited=%d\n",
                     want_snapshot(), engine.VadEosTimeout(),
                     asr.silence_ms(), asr.inited() ? 1 : 0);
      }
      web.SetAsrSourceStats(raw_audio_bytes.load(), engine_audio_bytes.load(),
                            vad_audio_bytes.load(), active_source());
      web.SetAsrMeter(asr.last_db(), asr.floor_db(), asr.vad_ready());
      {
        // 线程数诊断：SDK 的线程池只涨不降时，迟早把进程拖死
        int threads = 0;
        if (DIR* d = ::opendir("/proc/self/task")) {
          while (struct dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.') ++threads;
          }
          ::closedir(d);
        }
        static int last_threads = 0;
        if (last_threads == 0 || threads >= last_threads + 40 ||
            threads + 40 <= last_threads) {
          last_threads = threads;
          std::printf("[diag] 线程数 %d（ASR 会话 %llu 次）\n", threads,
                      static_cast<unsigned long long>(asr.sessions()));
          std::fflush(stdout);
        }
      }
    }
    /* —— 一轮对话的边界 ——
       回答说完的那一下，把链路里所有“上一句的残留”清干净：预录环、ASR 排队音频、
       正在解的那半句、分段结果、当前识别会话。清完之后麦克风上只剩实时声音，
       也就是“只能等用户下一句话”，不会把上一句的后半段再送进来。
       检测方式：dialogue 的 busy/speaking 由 true 变 false（下降沿）。 */
    {
      const bool active_now = dialogue.Busy() || dialogue.Speaking();
      if (reply_active.load() && !active_now) {
        const int64_t since_barge = NowNs() - barge_ns.load();
        if (since_barge < 2000000000LL) {
          /* 这次 busy→idle 是“唤醒词打断”造成的，不是回答说完。用户已经在说
             新的一句了，这时候 ResetAll + wait_next_utterance 等于把耳朵关掉，
             一直到链路安静或者 3 s 超时才开（实测日志：WAKE/BARGE 42.517 →
             RESET 回复结束 42.564 → RESET 链路已安静（等了 3008 ms）45.572，
             用户那句话早说完了，结果就是“打断后说的内容识别不到”）。 */
          if (!quiet) {
            std::printf("[%s] RESET 跳过（打断后直接说，继续收音）\n",
                        NowString().c_str());
            std::fflush(stdout);
          }
        } else {
          asr.ResetAll();                                        // 队列 + 会话 + 分段结果
          drop_pre_req.store(true);                              // 预录环（音频线程清）
          raw_open_until_ns.store(0);                            // 闸复位，下一句重新判
          raw_hot_frames.store(0);
          const bool aec_live = NowNs() - last_aec_audio_ns.load() < 300000000LL ||
              (enable_dual && !store.Get().wake_gate && NowNs() - last_engine_audio_ns.load() < 300000000LL);
          if (!silent_ring) asr_mute_until_ns.store(NowNs() + (aec_live ? kAecGuardNs : 300000000LL));
          wait_next_utterance.store(!silent_ring);                       // 非 AEC 流仍等安静
          wait_since_ns.store(NowNs());
          if (!quiet) {
            std::printf("[%s] RESET 回复结束：清空语音/识别缓存，等下一句\n",
                        NowString().c_str());
            std::fflush(stdout);
          }
        }
      }
      reply_active.store(active_now);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  // ---------------- 收尾 ----------------
  // 驱动/SDK 里有线程卡住时 join 会永远不返回（Ctrl-C 之后一直卡住）。
  // 这里每步打一行日志，并挂一个 5 秒看门狗：收尾超时就强制退出。
  std::atomic<bool> shutdown_done{false};
  std::thread watchdog([&] {
    for (int i = 0; i < 30; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (shutdown_done.load()) return;
    }
    std::printf("\n[exit] 收尾超时（有线程卡在驱动/SDK 里），强制退出\n");
    std::fflush(stdout);
    std::_Exit(0);
  });
  watchdog.detach();

  auto stage = [&](const char* what) {
    if (!quiet) {
      std::printf("[exit] %s\n", what);
      std::fflush(stdout);
    }
  };
  stage("1/6 停采集");
  engine.Stop();
  stage("2/6 停对话");
  dialogue.Stop();
  stage("3/6 等 ASR 初始化线程");
  if (asr_thread.joinable()) asr_thread.join();
  stage("4/6 ASR 收尾 + TTS 释放");
  if (use_asr) asr.Finish();
  tts.DeInit();
  stage("5/6 停网页");
  web.Stop();
  stage("6/6 释放音频引擎");
  engine.DeInit();
  // 注意：这里**故意不调** asr.DeInit()/析构。ASR SDK 的全局销毁（sa_destroy）
  // 在这块板子上会卡几十秒甚至永不返回（Ctrl-C 后一直卡住就是这么来的）。
  // 采集已经停了、网页已经关了，ASR 的线程随进程一起回收即可。
  shutdown_done.store(true);

  if (!quiet) {
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start_ts).count();
    std::printf("\n== 统计（运行 %.1fs）==\n", secs);
    std::printf("  aec_audio      %.2f MB\n", aec_audio_bytes.load() / 1048576.0);
    std::printf("  raw_audio      %.2f MB\n", raw_audio_bytes.load() / 1048576.0);
    std::printf("  engine_audio   %.2f MB\n", engine_audio_bytes.load() / 1048576.0);
    std::printf("  vad_audio      %.2f MB\n", vad_audio_bytes.load() / 1048576.0);
    std::printf("  用户消息       %llu\n", static_cast<unsigned long long>(dialogue.total_user()));
    std::printf("  助手回复       %llu\n", static_cast<unsigned long long>(dialogue.total_replies()));
    std::printf("  错误           %llu\n", static_cast<unsigned long long>(dialogue.total_errors()));
  }
  std::printf("[exit] 完成\n");
  std::fflush(stdout);
  std::_Exit(0);   // 跳过 static/局部对象析构（SDK 析构可能再卡住）
}
