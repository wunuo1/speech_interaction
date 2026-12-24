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
// 本文件为 ROS 无关版本：只依赖 ALSA + VTN/VAD SDK，不包含任何 rclcpp /
// audio_msg / std_msgs 头文件。原 ROS 版把结果写成话题，这里改成回调。

#ifndef SPEECH_AGENT_AUDIO_AUDIO_ENGINE_H_
#define SPEECH_AGENT_AUDIO_AUDIO_ENGINE_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "speech_agent/audio/alsa_capture.h"
#include "speech_agent/sdk/bootstrap.h"
#include "speech_agent/audio/vad.h"
#include "speech_agent/sdk/vtn_api.h"
#include "speech_agent/sdk/vtn_param.h"

namespace speech_agent_audio {

/** 引擎配置。字段与原 ROS 节点参数一一对应。 */
struct Config {
  std::string micphone_name = "plughw:0,1";  ///< ALSA 采集设备
  std::string mic_type = "4mic";             ///< "4mic" 或 "6mic"
  int rate = 16000;                          ///< 采样率，引擎固定 16k
  int channels = 8;                          ///< 采集通道数，麦克风阵列为 8ch
  int buffer_time = 0;                       ///< us，0 表示由 period/nperiods 决定
  // 采集环形缓冲：period_size × nperiods。设备把 period 钳到 256 帧(16 ms)，
  // 所以 nperiods=64 → 16384 帧 ≈ 1.02 s。VTN 的 proc_interact_ 是同步调用，
  // 偶尔（ASR 解码/TTS 播报时 CPU 抢占）会卡住几百毫秒到两三秒，缓冲太小
  // 就会 overrun 丢音频（日志里 "overrun!!! ... / read failed:-32"）。
  int nperiods = 64;                         ///< 缓冲周期数（256×64 ≈ 1.02 s）
  int period_size = 1024;                    ///< 每周期帧数（会被设备钳到 256）
  int vad_eos_timeout = 500;                 ///< VAD 后端点超时(ms)
  std::string cfg_root_path;                 ///< 资源根目录(结尾带 '/')：其下有 res/ 与 lib/
};

/** 事件类型。对应原 ROS 版的 /wkp_text、/audio_smart、/doa_data、/vad_data。 */
enum class EventType {
  kWakeup,          ///< 主唤醒词命中（原 /wkp_text）
  kCommandWord,     ///< 命令词命中（原 /audio_smart, SMART_AUDIO_TYPE_CMD_WORD）
  kDoa,             ///< 声源角度（原 /doa_data, SMART_AUDIO_TYPE_DOA）
  kVadBegin,        ///< VAD 前端点
  kVadMid,          ///< VAD 语音中
  kVadEnd,          ///< VAD 后端点
  kVadWaitTimeout,  ///< 等待语音超时
  kAsr,             ///< 免唤醒 ASR 中间结果（原 /asr_text 的 partial）
  kAsrFinal,        ///< 免唤醒 ASR 最终结果（原 /asr_text 的 final）
};

const char* EventTypeName(EventType type);

struct Event {
  EventType type = EventType::kWakeup;
  int64_t wake_end_ms = -1;  ///< VTN 音频时钟，非事件到达时间
  std::string text;        ///< 唤醒词 / 命令词文本（UTF-8），其它事件为空
  float angle = 0.0f;      ///< 声源角度，仅 kDoa 有效
  std::string timestamp;   ///< 本地时间 "YYYY-MM-DD HH:MM:SS.mmm"
};

/** 事件回调，在采样线程/VTN 线程中调用，务必短小。 */
using EventCallback = std::function<void(const Event&)>;

/** 音频回调。data 为 16kHz / 单声道 / S16_LE 裸数据，长度 bytes。 */
using AudioCallback = std::function<void(const uint8_t* data, size_t bytes)>;
using LevelCallback = std::function<void(double dbfs)>;

/**
 * 麦克风阵列前端：ALSA 采集 -> VTN(降噪/唤醒/命令词/DOA) -> VAD。
 *
 * 典型用法：
 *   Config cfg;
 *   cfg.cfg_root_path = Engine::ResolveCfgRoot();
 *   Engine engine(cfg);
 *   engine.SetEventCallback([](const Event& e) { ... });
 *   if (engine.Init() != 0) return 1;
 *   engine.Start();
 *   ...  // 主线程做别的事，或 engine.Run() 阻塞
 *   engine.Stop();
 */
class Engine {
 public:
  explicit Engine(Config cfg = Config());
  ~Engine();

  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  /** 打开 ALSA + 初始化 VTN/VAD + 生成命令词资源。0 表示成功。 */
  int Init();

  /** 启动采集线程（非阻塞）。0 表示成功。 */
  int Start();

  /** 停止采集并回收采集线程；可重复调用。 */
  void Stop();

  /** Start() 后阻塞，直到 RequestStop()（或析构）。0 表示正常结束。 */
  int Run();

  /** 请求退出，可在信号处理/其它线程中调用（只置标志 + 丢弃音频）。 */
  void RequestStop();

  /** 释放 ALSA / VTN / VAD。析构会自动调用。 */
  int DeInit();
  /**
   * 板端 VAD 的后端点超时：连续多久没检测到人声就判“说完了”。
   * 这就是网页上「停顿判定」滑块该驱动的东西——让 VAD 用你配置的停顿去判，而不是我们另算一套。
   * @return 0 = 成功
   */
  int SetVadEosTimeout(int ms);
  /** 当前 VAD 的后端点超时（ms）。 */
  int VadEosTimeout() const { return vad_eos_applied_ >= 0 ? vad_eos_applied_ : cfg_.vad_eos_timeout; }
  int vad_eos_applied_ = -1;  ///< 当前 VAD 用的 eos_timeout
  std::mutex vad_mu_;         ///< 保护 vad_handle_（重建时和喂音频互斥）


  void SetEventCallback(EventCallback cb);
  /** 引擎不输出音频时（4mic 唤醒前），用原始麦克风音频算出的电平（dBFS）。 */
  void SetLevelCallback(LevelCallback cb);
  /** 引擎降噪后的识别音频（原 /asr_data），4mic 可由唤醒或主动设置波束启动。 */
  void SetAsrAudioCallback(AudioCallback cb);
  void SetVadAudioCallback(AudioCallback cb);
  // 4mic 连续去回声音频，16 kHz 单声道 S16；不依赖唤醒。
  void SetAecAudioCallback(AudioCallback cb);
  /**
   * 原始麦克风音频（前 4 路混成单声道 16k/S16），每采到一个 ALSA period 回调一次。
   * 与 VTN 引擎的输出无关，因此 4mic 唤醒前也有数据，仅用作无处理流时的兜底。
   */
  void SetRawAudioCallback(AudioCallback cb);

  const Config& config() const { return cfg_; }
  bool running() const { return running_.load(); }

  /**
   * 解析资源根目录（cfg_root_path），按以下顺序取第一个包含 res/vtn/vtn.ini 的：
   *   1. override_root 非空
   *   2. 环境变量 SPEECH_AGENT_AUDIO_RES
   *   3. <可执行文件目录>/../res 的父目录（即 pkg 根）
   *   4. 当前工作目录
   *   5. /opt/tros/<TROS_DISTRO>/lib/speech_agent_audio
   * 返回的路径保证以 '/' 结尾；找不到返回空串。
   */
  static std::string ResolveCfgRoot(const std::string& override_root = "");

  /** 当前可执行文件所在目录（不含结尾 '/'）。 */
  static std::string ExecutableDir();

  /// 切换唤醒模式：一句话结束后切回 "main"，让 VTN 重新上报唤醒事件（声源角度）
  void SwitchWakeMode(const std::string& mode);
  // 请求在采集线程内管理免唤醒波束，不在 UI、VTN 回调线程重入 SDK。
  void PauseRingTracking(bool pause) { pause_ring_.store(pause); }
  void SetContinuousOutput(bool enable) { continuous_output_.store(enable); }

  /** 开机自检结果：8 路输入里有几路真的有信号（-1 = 还没测）。
   *  6mic 模式正常应该是 6（6 麦 + 2 回采里的回采不算在内）。 */

 private:
  int DeviceInit();
  int SpeechEngineInit();
  int VadInit();
  void CmdInit();
  void CaptureLoop();

  void EmitEvent(EventType type, const std::string& text, float angle, int64_t wake_end_ms = -1);
  void EmitAsrAudio(const uint8_t* data, size_t bytes);
  void EmitVadAudio(const uint8_t* data, size_t bytes);
  void EmitRawAudio(const uint8_t* data, size_t bytes);

  std::string TrimSpace(std::string s) const;
  std::string Utf8ToGbk(const std::string& utf8_str) const;
  std::vector<std::string> ParseCmdFile();
  void EvaluateCmdWord(const std::vector<std::string>& cmd_list);
  void GenerateCmdRes(const std::string& cmd_res_file_path,
                      const std::vector<std::string>& cmd_list);
  void AddCmdWordRes(const std::string& cmd_res_file_path);


  // VTN / VAD 的 C 回调
  static void ParseAuthInfo(const char* info);
  static void ParseWakeupEvent(const char* info, void* user_data);
  static void ParseWakeupDetailEvent(const char* info, void* user_data);
  static void FeedAudioToVad(const char* audio, int len, void* user_data);

  /** 是否改用 AUDIO_REC（降噪后识别音频）喂 VAD：SPEECH_AGENT_VAD_FROM_REC=1 */
  static bool VadFromRec();
  /** 引擎没在输出音频时（例如 4mic 唤醒前），用 ALSA 原始音频喂 VAD，
   *  这样 VAD 指示灯在唤醒前也能反映人声。 */
  bool SetRecognitionBeam(int beam);
  std::atomic<bool> pause_ring_{false};
  std::atomic<bool> continuous_output_{false};
  std::atomic<bool> restore_continuous_beam_{false};
  std::atomic<int64_t> rec_seen_ns_{0}, vad_seen_ns_{0};
  void FeedRawToVad(const int16_t* interleaved, int frames);
  static void VadCallback(int status, const char* audio, int a_len, void* user_data);
  static int VtnCallbackHandler(const vtn_callback_data_t* data_p, void* user_data);

 private:
  Config cfg_;
  bool initialized_ = false;

  alsa_device_t* micphone_device_ = nullptr;
  proc_vtn_api_interact proc_interact_ = nullptr;
  speech_agent_vtn_ctx_t vtn_ctx_{};
  VADHandle vad_handle_ = nullptr;

  std::atomic<bool> running_{false};
  std::atomic<bool> vad_segment_open_{false};  // 当前是否处于一段人声里（BOS 后为 true）
  std::atomic<int64_t> last_vtn_vad_ns_{0};    // 引擎最近一次喂 VAD 的时间
  LevelCallback level_cb_;                     // 原始音频电平回调
  std::mutex level_mutex_;
  std::atomic<int64_t> last_level_ns_{0};
  std::vector<int16_t> vad_mono_buf_;          // 原始音频降混用（仅采集线程访问）
  std::thread capture_thread_;
  std::thread cmd_init_thread_;
  std::mutex callback_mutex_;

  std::set<std::string> cmd_words_;
  EventCallback event_cb_;
  AudioCallback asr_audio_cb_;
  AudioCallback vad_audio_cb_;
  AudioCallback raw_audio_cb_;
  AudioCallback aec_audio_cb_;
  std::atomic<int64_t> last_aec_vad_ns_{0};
};

}  // namespace speech_agent_audio

#endif  // SPEECH_AGENT_AUDIO_AUDIO_ENGINE_H_
