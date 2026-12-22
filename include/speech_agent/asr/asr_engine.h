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
// 免唤醒 ASR 引擎（无 ROS 版本）。
//
// 与 ROS 版 speech_agent_asr 的区别：
//   * 不订阅 /vad_data、/asr_data 话题，直接由调用方把 16k/mono/S16 音频喂进来；
//   * **不需要唤醒词**：内置一个轻量能量 VAD 做断句，检测到说话就开一路
//     ASR 会话，说完（静音超过 silence_ms）就 finish 并给出结果，可无限循环；
//   * 结果走回调（partial / final），由调用方打印或转发到任意地方。
//
// 语音后端用的还是官方 libasr_sdk.so（通过 speech_agent_asr_bootstrap 加载），
// 与 ROS 版的识别效果一致。

#ifndef SPEECH_AGENT_ASR_ASR_ENGINE_H_
#define SPEECH_AGENT_ASR_ASR_ENGINE_H_

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "speech_agent/asr/asr_sdk.h"
#include "speech_agent/sdk/dynamic_lib_loader.h"
#include "speech_agent/sdk/bootstrap.h"

namespace speech_agent_asr {

/** ASR 配置。 */
struct AsrConfig {
  /**
   * ASR 资源根目录（下面必须有 lib/libasr_sdk.so、resource/engine/asr、logs/）。
   * 空表示自动探测（见 ResolveResourcePath）。
   *   /opt/tros/<distro>/lib/speech_agent_asr 或本包旁边的 asr_res/
   */
  std::string resource_path;

  int sample_rate = 16000;   ///< 固定 16k（SDK 要求）
  int silence_ms = 500;      ///< 连续静音多久判定一句话说完（0.5s 断句）
  int min_speech_ms = 300;   ///< 最短语音，太短的（咳嗽/敲击）不送识别
  int max_speech_ms = 10000; ///< 一句话最长，超过强制断句（从 15s 降到 10s：噪声拖长句时少收垃圾）
  int preroll_ms = 300;      ///< 句首回溯，避免吞掉开头
  double threshold_db = 9.0; ///< 高于自适应噪声底多少 dB 算人声
  double abs_min_db = -55.0; ///< 绝对门限，低于它一律不算人声
  int final_timeout_ms = 300;  ///< finish 后等 final 的礼貌等待；引擎常不给 final，太长会白等
  /**
   * 复用同一个识别会话。
   * 新 SDK（speech_agent_asr v1.2.0 / tros_1.3.0）的 sa_asr_create 开销很大
   * （官方文档实测约 26 秒），官方流程是启动时 create 一次，每句结束
   * sa_asr_finish + sa_asr_reset 复用句柄。默认开启；加载不到 sa_asr_reset
   * 符号时自动回退为每句 destroy/重建。
   */
  bool reuse_session = true;
};

/**
 * 免唤醒 ASR：连续喂音频，自动断句、自动开/停会话。
 *
 * 典型用法：
 *   AsrConfig cfg;
 *   cfg.resource_path = AsrEngine::ResolveResourcePath();
 *   AsrEngine asr(cfg);
 *   asr.SetResultCallback([](const std::string& t, bool fin) { ... });
 *   if (asr.Init() != 0) return 1;
 *   engine.SetRawAudioCallback([&](const uint8_t* d, size_t n) { asr.FeedAudio(d, n); });
 *   ...
 *   asr.Finish();   // 退出前把最后一句收尾
 */
class AsrEngine {
 public:
  /** 识别结果回调（partial: is_final=false；最终结果: is_final=true）。 */
  using ResultCallback = std::function<void(const std::string& text, bool is_final)>;

  explicit AsrEngine(AsrConfig cfg = AsrConfig());
  ~AsrEngine();

  AsrEngine(const AsrEngine&) = delete;
  AsrEngine& operator=(const AsrEngine&) = delete;

  /** 加载 libasr_sdk.so + 网络授权（首次会写 device_license）；0 表示成功。 */
  int Init();
  /** finish 当前句并卸载；析构也会调用。 */
  void DeInit();
  bool inited() const { return inited_.load(); }

  void SetResultCallback(ResultCallback cb);

  /** 打开每一句的耗时统计（create/write/finish/final/destroy），排查“慢”用。 */
  void SetProfile(bool on) { profile_.store(on); }

  /** 运行时改“停顿多久算一句结束”（毫秒，200~3000）。网页滑块实时调整。 */
  void SetSilenceMs(int ms) {
    if (ms < 200) ms = 200;
    if (ms > 3000) ms = 3000;
    silence_ms_rt_.store(ms);
  }
  int silence_ms() const { return silence_ms_rt_.load(); }

  /** 运行时改“断句能量”：比底噪高多少 dB 算人声（3~20）。网页滑块实时调整。 */
  void SetThresholdDb(double db) {
    if (db < 3.0) db = 3.0;
    if (db > 20.0) db = 20.0;
    threshold_db_rt_.store(db);
  }
  double threshold_db() const { return threshold_db_rt_.load(); }

  /** 输入软件增益（dB）：板子上的麦阵电平偏低时把喂给识别的信号放大（6~30 dB）。
      仅作用在送进 ASR 的副本上，不动采集链路和网页电平。 */
  void SetInputGainDb(double db) {
    if (db < 0.0) db = 0.0;
    if (db > 30.0) db = 30.0;
    input_gain_db_.store(db);
    input_gain_ = std::pow(10.0, db / 20.0);
    input_gain_on_.store(db > 0.05);
  }
  double input_gain_db() const { return input_gain_db_.load(); }

  /** 喂 16k/mono/S16_LE 音频，长度任意（内部按 20ms 组帧）。线程安全。 */
  void FeedAudio(const uint8_t* data, size_t bytes);

  /** 结束当前这句话（退出前调用，内部会等最终结果）。 */
  void Finish();

  // 实时 VAD：BOS 开句，重复 BOS 幂等；仅 SPEECH_FINISH 正常收句。
  void OnVadBegin();
  void OnVadEnd();
  void ClearVadInput();  // 进入闭麦时丢弃缓存和未完成的语音

  /** 标记是否接有板端 VAD；断句策略由 SetVadEndpoint 控制。 */
  void SetExternalVad(bool on) { ext_vad_.store(on); }

  /** 是否使用板端 VAD BOS / SPEECH_FINISH（实时应用默认开启，离线关闭）。 */
  void SetVadEndpoint(bool on) { vad_endpoint_.store(on); }

  /**
   * 丢弃当前这句话（含已排队的音频/已累积的 partial），立刻回到“等下一句”的状态。
   * 用于：这句话已经提交给对话后，把同一段话的尾巴清掉，避免回复结束后又冒出一条。
   * 新 SDK（asr v1.2.0）用 finish+reset 复用会话；旧 SDK 仍销毁会话。
   */
  void Abort();

  /**
   * 硬复位（一轮对话的边界用）：丢掉排队中的所有音频 + 复位/销毁当前识别会话，
   * 回到“等下一句”的干净状态。比 Abort() 多一步清队列——排队里剩下的往往是
   * 上一句的尾巴，不清掉它就会在回复结束后被当成新的一句话送进对话。
   */
  void ResetAll();
  // VTN 确认命中：隔离旧句，含已出队、尚在 finish 的结果。
  void CancelForWake();

  /** 当前是否在一句话里面（调试用）。 */
  bool in_speech() const { return in_speech_.load(); }

  /** 最近一帧输入电平（dBFS）：判断“到底有没有声音喂进来”用。 */
  double last_db() const { return last_db_.load(); }
  /** 自适应底噪（dBFS）。 */
  double floor_db() const { return floor_db_.load(); }
  /** 底噪是否已经建好（没建好时不会判人声）。 */
  bool vad_ready() const { return vad_ready_.load(); }
  /** 上一句的识别耗时：从“说完”（Finish）到拿到整句结果，毫秒；没结果时为 -1。 */
  long last_final_ms() const { return last_final_ms_.load(); }
  /** 累计创建了多少个识别会话（启用复用后应保持 1，用来观察是否在反复重建）。 */
  uint64_t sessions() const { return sessions_.load(); }
  /** 当前门限（底噪 + threshold_db，且不低于 abs_min_db）。 */
  double gate_db() const {
    const double f = floor_db_.load() + cfg_.threshold_db;
    return f > cfg_.abs_min_db ? f : cfg_.abs_min_db;
  }

  /**
   * 解析 ASR 资源根，按顺序取第一个“可用”的（含 lib/libasr_sdk.so 与
   * resource/engine/asr）：
   *   1. override_path
   *   2. 环境变量 SPEECH_AGENT_ASR_RES
   *   3. <可执行文件目录>/../asr_res   （本包自带的资源，可做软链）
   *   4. /opt/tros/<TROS_DISTRO>/lib/speech_agent_asr
   *   5. /opt/tros/humble/lib/speech_agent_asr
   * 找不到返回空串（不带结尾 '/'）。
   */
  static std::string ResolveResourcePath(const std::string& override_path = "");

  /** 当前可执行文件所在目录（不含结尾 '/'）。 */
  static std::string ExecutableDir();

 private:
  enum class CmdType { kStart, kAudio, kEnd, kAbort, kQuit };
  struct Command {
    CmdType type;
    std::vector<uint8_t> data;
    uint64_t seq = 0;  ///< 这句的序号（kStart/kEnd 带），用来把 final 认回自己那句
  };
  enum class VadState { kIdle, kSpeech };

  void WorkerLoop();
  void HandleResult(const std::string& text, bool is_final);
  /** 记一次“说完 → 出整句”的耗时（引擎给 final 和用分段结果兜底都要走）。 */
  void MarkFinalTiming();
  static void ResultThunk(const char* text, int is_final, void* user_data);

  void PushCommand(CmdType type, uint64_t seq = 0);
  void PushAudio(const int16_t* samples, size_t count);
  void ProcessFrame(const int16_t* frame, size_t count);
  void StartUtterance();
  void EndUtterance(bool forced);
  void FlushPendingFinal();
  void ResetUtterance();

  // ASR SDK 动态符号
  using sa_asr_create_t = int (*)(sa_asr_handle*, sa_asr_callback_t, void*);
  using sa_asr_write_t = int (*)(sa_asr_handle, const void*, size_t);
  using sa_asr_finish_t = int (*)(sa_asr_handle);
  using sa_asr_destroy_t = void (*)(sa_asr_handle);
  using sa_asr_reset_t = int (*)(sa_asr_handle);

  AsrConfig cfg_;
  std::atomic<bool> inited_{false};
  LIB_HANDLE lib_handle_ = nullptr;
  sa_asr_create_t p_create_ = nullptr;
  sa_asr_write_t p_write_ = nullptr;
  sa_asr_finish_t p_finish_ = nullptr;
  sa_asr_destroy_t p_destroy_ = nullptr;
  sa_asr_reset_t p_reset_ = nullptr;   ///< 新版 SDK 的会话复位（缺失则回退 destroy）
  sa_asr_handle handle_ = nullptr;     ///< 只在 Init 预创建 + worker 线程里使用
  bool session_dirty_ = false;         ///< 本会话是否已经喂过音频（退出/中止时判断要不要 finish）

  ResultCallback result_cb_;
  std::mutex result_mutex_;

  // 同一句话的分段结果拼接（SDK 的每次回调是一段文本，不是累计全文）
  std::mutex text_mutex_;
  std::string utterance_text_;

  // 采集线程 -> 工作线程
  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<Command> queue_;
  std::thread worker_;
  std::atomic<bool> quit_{false};

  // 工作线程 -> finish 等待最终结果
  std::mutex final_mutex_;
  std::condition_variable final_cv_;
  bool final_seen_ = false;
  // 丢弃期（Abort）：SDK 在 finish/reset 过程中吐出的 partial/final 一律不上报，
  // 直到下一句 kStart 才恢复正常。避免被丢弃的半句（太短/命令词/打断）混进对话。
  std::atomic<bool> discard_results_{false};

  // 能量 VAD（只在 FeedAudio 调用线程里改）
  std::mutex feed_mutex_;
  std::vector<int16_t> pending_;                 // 不足一帧的残余
  std::vector<int16_t> gain_buf_;                // 放大后的临时缓冲
  std::atomic<double> input_gain_db_{0.0};
  std::atomic<bool> input_gain_on_{false};
  double input_gain_ = 1.0;
  std::deque<std::vector<int16_t>> preroll_;     // 句首回溯缓冲
  VadState vad_state_ = VadState::kIdle;
  std::deque<double> db_hist_;                   // 最近 3 秒的帧能量（dB）
  double noise_floor_db_ = -60.0;                // 20 分位噪声底
  bool floor_valid_ = false;
  int voiced_run_ = 0;        ///< 空闲态：连续有声帧（判断开口）
  int voiced_run_body_ = 0;   ///< 说话态：连续有声帧（判断“还在说”）
  std::atomic<bool> ext_vad_{false};  ///< 板端 VAD 是否在喂
  std::atomic<bool> vad_endpoint_{false};  // 离线 WAV 默认使用能量
  int silent_run_ms_ = 0;     // 语音段内连续静音毫秒
  int strong_ms_ = 0;         // 语音段内超过“起句门限”的累计毫秒（区分人声/噪声）
  int no_strong_ms_ = 0;      // 距离上一次超过起句门限多少毫秒（兜底收句）
  int speech_ms_ = 0;         // 当前语音段长度
  int cooldown_ms_ = 0;       // 断句后短暂冷却，防止同一口气被切成两段
  int zero_run_ms_ = 0;       // 连续“全 0 音频”时长（判断采集是否根本没数据）
  bool zero_warned_ = false;
  std::atomic<bool> profile_{false};
  // 打点：每句的 create/write/finish/final/destroy
  std::atomic<int> silence_ms_rt_{500};   ///< 运行时停顿判定（毫秒），网页滑块可改
  std::atomic<double> threshold_db_rt_{9.0};  ///< 运行时断句能量（比底噪高多少 dB），网页滑块可改
  size_t written_bytes_ = 0;          // 本句已写进引擎的字节数
  long write_wall_ms_ = 0;            // 本句 sa_asr_write 累计耗时
  long long prof_start_ns_ = 0;       // 本句开口时刻（打点用）
  long cpu_t0_ = 0;                   // 本句开始时的线程 CPU 毫秒
  long cpu_p0_ = 0;                   // 本句开始时的进程 CPU 毫秒
  std::atomic<bool> in_speech_{false};
  std::atomic<double> last_db_{-96.0};
  std::atomic<double> floor_db_{-96.0};
  std::atomic<bool> vad_ready_{false};
  std::atomic<uint64_t> sessions_{0};
  std::atomic<long> last_final_ms_{-1};
  std::atomic<long long> finish_ns_{0};
  std::atomic<long long> dequeued_ns_{0};   ///< kEnd 被 worker 取出的时刻（打点用）

  /** 一句的“说完时刻”，按序号存；引擎的 final 回来时按当时活动的序号认领。 */
  struct FinishMark {
    long long ns = 0;
    int speech_ms = 0;
  };
  std::mutex marks_mu_;
  std::map<uint64_t, FinishMark> marks_;
  uint64_t seq_counter_ = 0;       ///< 句子序号计数器（喂音频线程递增）
  uint64_t utter_seq_ = 0;         ///< 当前这句的序号（喂音频线程递增）
  std::mutex delivery_mu_;  // 回调交付与唤醒取消线性化；不跨 SDK 调用
  uint64_t wake_cut_seq_ = 0;
  int wake_preroll_ms_ = 0;  // feed_mutex_：仅临时保留唤醒后连说的句首
  std::atomic<uint64_t> active_seq_{0};        ///< worker 当前正在处理哪一句
  int last_speech_ms_ = 0;                  ///< 上一句的语音时长（打点用）
  int last_strong_ms_ = 0;                  ///< 上一句里“够响”的累计毫秒
  uint64_t dropped_frames_ = 0;             ///< 排队积压时丢掉的音频帧数
  long long last_drop_log_ns_ = 0;
};

}  // namespace speech_agent_asr

#endif  // SPEECH_AGENT_ASR_ASR_ENGINE_H_
