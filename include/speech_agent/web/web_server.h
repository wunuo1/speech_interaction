// Copyright (c) 2024, D-Robotics.
//
// 内置 HTTP 服务：托管 web/ 下的单页（对话界面 + 声源定位 + VAD + TTS 音量），
// 同时提供 REST/SSE 接口给页面和命令行调试用。

#ifndef SPEECH_AGENT_ALL_WEB_SERVER_H_
#define SPEECH_AGENT_ALL_WEB_SERVER_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <json/json.h>

#include "speech_agent/dialog/dialogue_engine.h"
#include "speech_agent/dialog/llm_client.h"
#include "speech_agent/core/settings.h"
#include "speech_agent/tts/tts_engine.h"

namespace speech_agent_all {

struct WebConfig {
  std::string addr = "0.0.0.0";
  int port = 8080;
  std::string mic_type = "4mic";
  std::string web_dir;       ///< 单页所在目录（以 / 结尾）
  std::string tts_res_root;  ///< 用于扫描音色
  int tts_card = 0;          ///< DAC 音量所在声卡
  std::string endpoint_mode = "vad";
  int vad_eos_override_ms = 0;
  bool allow_debug = false;  ///< POST /api/event 注入假事件
  std::string res_root;      ///< <包根>/res/：扫描可用唤醒词
  std::string cmd_word_path; ///< 命令词文件绝对路径，页面用来告诉用户去哪加词
};

class WebServer {
 public:
  explicit WebServer(WebConfig cfg);
  ~WebServer();

  WebServer(const WebServer&) = delete;
  WebServer& operator=(const WebServer&) = delete;

  void Attach(DialogueEngine* dialogue, speech_agent_tts::TtsEngine* tts,
              LlmClient* llm, SettingsStore* settings);

  int Start();
  void Stop();
  bool running() const { return running_.load(); }
  int bound_port() const { return bound_port_; }

  void SetMicType(const std::string& mic_type);
  /** --web-debug 下注入 wake 事件时回调（用来打开唤醒窗口，便于联调）。 */
  void SetDebugWake(std::function<void()> fn) { debug_wake_ = std::move(fn); }
  void SetAsrReady(bool ready);

  /** 诊断用：各音频源的累计字节数（raw/engine/vad）+ 当前实际喂给 ASR 的那条 */
  void SetAsrSourceStats(uint64_t raw_bytes, uint64_t engine_bytes,
                         uint64_t vad_bytes, const std::string& active);
  /** 诊断用：ASR 实际吃到的电平 / 底噪 / 是否已建好底噪（判断“有没有声音喂进来”） */
  void SetAsrMeter(double feed_db, double floor_db, bool ready);
  void SetTtsReady(bool ready);
  void PublishLevel(double dbfs);
  void PublishDoa(double angle_deg);
  void PublishVad(bool on);
  void PublishKeyword(const std::string& kind, const std::string& text);
  void PublishAsr(const std::string& text, bool is_final,
                  const std::string& note = std::string());
  void PublishDialogue(const DialogueEvent& ev);
  void NotifySettings(const std::string& source);

  static std::vector<std::string> LocalIps();

 private:
  struct SseClient;
  struct ClientGuard;

  void AcceptLoop();
  void HandleConnection(int fd);
  std::string ReadRequest(int fd, std::string* method, std::string* path,
                          std::string* body);
  void ServeStatic(int fd, const std::string& route);
  void ServeState(int fd);
  void ServeSse(int fd);
  void ServeChat(int fd, const std::string& body);
  void ServeSpeak(int fd, const std::string& body);
  void ServeStop(int fd);
  void ServeClear(int fd);
  void ServeVolume(int fd, const std::string& method, const std::string& body);
  void ServeSettings(int fd, const std::string& body);
  /** 「大模型」卡片里的“测试连接”：拿表单里的地址/模型/Key 真发一次请求。 */
  void ServeLlmTest(int fd, const std::string& body);
  void ServeVoices(int fd);
  void ServeWakeWords(int fd);
  void ServeCmdWords(int fd);
  Json::Value CmdWordsJson() const;
  void ServeInject(int fd, const std::string& body);
  bool SendAll(int fd, const std::string& data);  // false = 对端已断开
  void SendJson(int fd, int code, const std::string& json);
  void SendFile(int fd, const std::string& path, const std::string& type);
  void Broadcast(const std::string& frame);
  void BroadcastKind(const std::string& kind, const Json::Value& body);

  Json::Value StateJsonLocked();
  std::string StateJson();
  std::string HelloJson();
  Json::Value SettingsJson() const;

  static std::string ExecutableDir();

 private:
  WebConfig cfg_;
  int listen_fd_ = -1;
  int bound_port_ = 0;
  std::atomic<bool> running_{false};
  std::thread accept_thread_;

  DialogueEngine* dialogue_ = nullptr;
  speech_agent_tts::TtsEngine* tts_ = nullptr;
  LlmClient* llm_ = nullptr;
  SettingsStore* settings_ = nullptr;

  std::mutex clients_mu_;
  std::vector<std::shared_ptr<SseClient>> clients_;
  std::atomic<int> sse_clients_{0};

  mutable std::mutex state_mu_;
  bool asr_ready_ = false;
  std::mutex asr_src_mu_;
  uint64_t asr_src_raw_ = 0;
  uint64_t asr_src_engine_ = 0;
  uint64_t asr_src_vad_ = 0;
  std::string asr_src_active_ = "none";
  mutable std::mutex asr_meter_mu_;
  double asr_feed_db_ = -96.0;
  double asr_floor_db_ = -96.0;
  bool asr_vad_ready_ = false;
  bool tts_ready_ = false;
  bool vad_on_ = false;
  bool has_angle_ = false;
  double angle_deg_ = 0.0;
  double level_db_ = -96.0;
  std::string asr_live_;
  std::string last_wake_;
  std::string last_cmd_;
  std::string mic_type_;
  std::vector<std::string> voices_;
  std::chrono::steady_clock::time_point start_ts_;

  std::function<void()> debug_wake_;

  std::mutex conn_mu_;
  std::condition_variable conn_cv_;
  int active_conns_ = 0;
};

}  // namespace speech_agent_all

#endif  // SPEECH_AGENT_ALL_WEB_SERVER_H_
