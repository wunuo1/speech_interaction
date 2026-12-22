// Copyright (c) 2024, D-Robotics.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// speech_agent_tts 的无 ROS 封装：
//   文本 -> 官方 libtts_sdk.so（动态加载）-> 16k/mono/S16 PCM 回调
//        -> 播放线程重采样成 N 通道 -> ALSA 播放
//
// 用法：
//   TtsEngine engine(cfg);
//   engine.Init();
//   engine.Speak("你好", params);
//   ...
//   engine.DeInit();

#ifndef SPEECH_AGENT_TTS_TTS_ENGINE_H_
#define SPEECH_AGENT_TTS_TTS_ENGINE_H_

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "speech_agent/audio/alsa_playback.h"
#include "speech_agent/sdk/dynamic_lib_loader.h"
#include "speech_agent/tts/tts_sdk.h"

namespace speech_agent_tts {

// 与 tts_sdk.h 的签名一一对应（SDK 头里没有 typedef，这里补上）
typedef int (*sa_tts_create_t)(sa_tts_handle*, sa_tts_callback_t, void*);
typedef int (*sa_tts_synthesize_t)(sa_tts_handle, const char*, const sa_tts_params*);
typedef void (*sa_tts_destroy_t)(sa_tts_handle);

/** 合成参数，对应 ROS 版节点的 voice_name / speed / pitch / volume。 */
struct TtsParams {
  std::string voice = "x_yezi_cpu5_10";
  int speed = 75;
  int pitch = 80;
  int volume = 90;
};

enum class TtsEventType {
  kQueued,      ///< 文本已入队
  kSynthStart,  ///< 开始合成
  kSynthDone,   ///< 合成结束（PCM 已全部交给播放队列）
  kPlayDone,    ///< 播放队列清空
  kStopped,     ///< 被 Stop() 打断
  kError,       ///< 合成失败
};

struct TtsEvent {
  TtsEventType type = TtsEventType::kError;
  std::string text;
  std::string message;
  int synth_ms = 0;        ///< 本次合成耗时
  size_t samples = 0;      ///< 本次合成的采样点数（16k mono）
  std::string ts;          ///< HH:MM:SS
};

/** 供网页 /api/state 展示的运行状态。 */
struct TtsStatus {
  bool ready = false;
  bool synthesizing = false;
  bool playing = false;
  size_t text_queue = 0;
  size_t pcm_queue = 0;
  uint64_t synth_count = 0;
  uint64_t played_samples = 0;
  double last_synth_ms = 0.0;
  int sample_rate = 16000;
  std::string last_text;
  std::string last_error;
};

class TtsEngine {
 public:
  struct Config {
    std::string resource_path;      ///< .../speech_agent_tts（含 lib/、resource/、logs/）
    std::string device = "plughw:0,0";
    int channels = 8;               ///< 播放通道数（RDK 音频板 TDM 为 8）
    int rate = 16000;               ///< 与 TTS 引擎输出一致
    int period_frames = 1024;       ///< 请求值，实际由硬件上限决定
    int nperiods = 8;
    bool playback = true;           ///< false = 只合成不打开声卡（--wav 模式）
    size_t max_text_queue = 8;      ///< 待合成文本上限
    size_t max_pcm_chunks = 2000;   ///< PCM 分片上限（约几十秒音频）
  };

  explicit TtsEngine(Config cfg);
  ~TtsEngine();

  TtsEngine(const TtsEngine&) = delete;
  TtsEngine& operator=(const TtsEngine&) = delete;

  /** 初始化 SDK、会话、ALSA，并启动合成/播放线程。0 = 成功。 */
  int Init();
  /** 停止线程、销毁会话、关闭声卡；可重复调用。 */
  void DeInit();

  /** 文本入队（异步）。队列满或 text 为空返回 false。 */
  bool Speak(const std::string& text, const TtsParams& params);

  /** 立即停止：丢弃待合成文本、清空 PCM、snd_pcm_drop。正在合成的那句无法取消。 */
  void Stop();

  void SetDefaultParams(const TtsParams& p);
  TtsParams DefaultParams() const;

  TtsStatus GetStatus() const;

  void SetEventCallback(std::function<void(const TtsEvent&)> cb);

  /** 离线合成到 16k/mono/S16_LE wav，不打开声卡。0 = 成功。 */
  int SynthToWav(const std::string& text, const TtsParams& params,
                 const std::string& wav_path);

  /** 找资源根：hint > $SPEECH_AGENT_TTS_RES > ./tts_res > /opt/tros/{humble,jazzy}/lib/speech_agent_tts */
  static std::string ResolveResourcePath(const std::string& hint = std::string());

  /** 扫 resource/engine/tts/xtts30 下的 .dat/.irf 音色对，返回 vcn 列表。 */
  static std::vector<std::string> ListVoices(const std::string& res_root);

  static std::string NowHms();

 private:
  struct PcmChunk {
    std::unique_ptr<int16_t[]> data;
    size_t samples = 0;
    uint64_t gen = 0;
  };
  struct Request {
    std::string text;
    TtsParams params;
  };

  void SynthLoop();
  void PlayLoop();
  bool WritePcm(const int16_t* mono, size_t samples);
  void Emit(TtsEvent ev);
  void SetLastError(const std::string& msg);
  bool QueuesEmpty();
  void ClearPcmQueue();

  static void OnPcmData(const void* pcm, size_t bytes, int is_end,
                        void* user_data);

 private:
  Config cfg_;
  std::string res_root_;

  // ---- SDK ----
  LIB_HANDLE lib_handle_{nullptr};
  sa_tts_handle tts_handle_{nullptr};
  sa_tts_synthesize_t p_sa_tts_synthesize_{nullptr};
  sa_tts_destroy_t p_sa_tts_destroy_{nullptr};

  // ---- ALSA ----
  tts_alsa_device_t* speaker_{nullptr};
  std::mutex alsa_mu_;
  std::atomic<bool> pcm_prepared_{false};

  // ---- 线程/队列 ----
  std::atomic<bool> running_{false};
  std::atomic<bool> ready_{false};
  std::atomic<bool> synthesizing_{false};
  std::atomic<bool> playing_{false};
  std::atomic<uint64_t> generation_{0};  ///< Stop() 自增，用于丢弃旧 PCM
  std::atomic<uint64_t> synth_gen_{0};   ///< 当前正在合成的 generation

  std::thread synth_thread_;
  std::thread play_thread_;

  mutable std::mutex text_mu_;
  std::condition_variable text_cv_;
  std::deque<Request> text_q_;

  mutable std::mutex pcm_mu_;
  std::condition_variable pcm_cv_;
  std::deque<PcmChunk> pcm_q_;

  // ---- 统计/参数 ----
  mutable std::mutex info_mu_;
  TtsParams defaults_;
  std::string last_text_;
  std::string last_error_;
  std::atomic<uint64_t> synth_count_{0};
  std::atomic<uint64_t> played_samples_{0};
  std::atomic<size_t> synth_samples_{0};
  std::atomic<double> last_synth_ms_{0.0};

  // ---- 事件回调 ----
  std::mutex cb_mu_;
  std::function<void(const TtsEvent&)> event_cb_;

  // ---- 离线收集（SynthToWav）----
  std::mutex collect_mu_;
  bool collecting_ = false;
  std::vector<int16_t> collected_;
};

}  // namespace speech_agent_tts

#endif  // SPEECH_AGENT_TTS_TTS_ENGINE_H_
