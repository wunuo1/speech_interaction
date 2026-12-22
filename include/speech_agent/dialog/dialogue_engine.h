// Copyright (c) 2024, D-Robotics.
//
// 对话编排：用户一句话（ASR final 或网页输入）
//   → 带历史消息请求大模型（SSE 流式）
//   → 正文增量推给网页，同时按标点分句
//   → 每句立刻丢给 TTS 合成/播放（合成与播放流水线重叠）
// 支持随时打断（网页按钮 / 唤醒词）：取消 LLM 请求、清空 TTS 队列。

#ifndef SPEECH_AGENT_ALL_DIALOGUE_ENGINE_H_
#define SPEECH_AGENT_ALL_DIALOGUE_ENGINE_H_

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "speech_agent/dialog/llm_client.h"
#include "speech_agent/tts/tts_engine.h"

namespace speech_agent_all {

struct DialogueEvent {
  enum class Type {
    kUser,       ///< 用户消息（text 为内容，id 为消息 id）
    kAsstStart,  ///< 助手开始回答（id 为新消息 id）
    kAsstDelta,  ///< 助手正文增量（id + text）
    kAsstDone,   ///< 助手回答结束（text = 全文，ms = 耗时）
    kError,      ///< 出错（text = 说明）
    kTts,        ///< TTS 状态（detail = 阶段，text = 正在合成的句子）
    kAsstTiming, ///< 这一轮语音合成耗时出来了（tts_ms），用来刷新气泡里的时间
    kState,      ///< 状态变化（detail = idle/switching/thinking/speaking）
  };
  Type type = Type::kState;
  std::string id;
  std::string text;
  std::string detail;
  long ms = 0;            ///< kAsstDone: 大模型耗时；kTts: 合成耗时
  long asr_ms = -1;       ///< 识别耗时（说完 → 出字），非语音输入为 -1
  long tts_ms = -1;       ///< 整轮语音合成耗时（kAsstDone 时还不知道，用 kAsstTiming 补）
  bool ok = true;
};

/** 一条对话记录（网页 /api/state 与 SSE 都用它）。 */
struct Turn {
  std::string id;
  std::string role;  ///< user / assistant
  std::string text;
  std::string ts;    ///< HH:MM:SS
  bool partial = false;
  long asr_ms = -1;  ///< 识别耗时（说完 → 出字）
  long llm_ms = -1;  ///< 大模型耗时
  long tts_ms = -1;  ///< 语音合成总耗时
};

struct DialogueConfig {
  bool auto_speak = true;
  int history_turns = 8;    ///< 带给大模型的历史轮数
  int max_sentences = 24;   ///< 单次回答最多合成多少句，防止刷屏
  size_t max_turns_ui = 60; ///< 页面保留多少条对话
};

class DialogueEngine {
 public:
  using EventCallback = std::function<void(const DialogueEvent&)>;

  DialogueEngine(LlmClient* llm, speech_agent_tts::TtsEngine* tts,
                 const DialogueConfig& cfg);
  ~DialogueEngine();

  DialogueEngine(const DialogueEngine&) = delete;
  DialogueEngine& operator=(const DialogueEngine&) = delete;

  void SetEventCallback(EventCallback cb);

  void Start();
  void Stop();

  /** 提交一句话（语音识别结果或网页输入）。返回 false 表示当前正忙。 */
  bool Submit(const std::string& text, bool from_voice, std::string* err,
              long asr_ms = -1);

  /** 打断：取消 LLM、停止 TTS。 */
  void Cancel();

  bool Busy() const { return busy_.load(); }
  bool Speaking() const;
  std::string State() const;  ///< listening / thinking / speaking

  void SetAutoSpeak(bool on) { auto_speak_.store(on); emit_state(); }
  bool auto_speak() const { return auto_speak_.load(); }

  void SetSystemPrompt(const std::string& s);
  std::string system_prompt() const;
  void SetHistoryTurns(int n);
  int history_turns() const { return cfg_.history_turns; }

  void SetTtsParams(const speech_agent_tts::TtsParams& p);
  speech_agent_tts::TtsParams tts_params() const;

  std::vector<Turn> Turns() const;
  size_t turn_count() const;
  void ClearHistory();

  uint64_t total_user() const { return total_user_.load(); }
  uint64_t total_replies() const { return total_replies_.load(); }
  uint64_t total_errors() const { return total_errors_.load(); }

 private:
  struct Request {
    std::string text;
    bool from_voice = false;
    long asr_ms = -1;
  };

  void WorkerLoop();
  void RunRequest(const Request& req);
  void Emit(DialogueEvent ev);
  void emit_state();
  void AddTurn(const std::string& role, const std::string& text,
               const std::string& id, bool partial);
  void TrimTurnsLocked();
  std::vector<ChatMessage> BuildMessagesLocked(const std::string& user_text) const;
  void EnqueueTts(const std::string& sentence, uint64_t gen, const std::string& turn_id);
  void OnTtsEvent(const speech_agent_tts::TtsEvent& ev);

  static std::string NowHms();
  static std::string NextId(const char* prefix);

 private:
  LlmClient* llm_;
  speech_agent_tts::TtsEngine* tts_;
  DialogueConfig cfg_;

  mutable std::mutex cb_mu_;
  EventCallback cb_;

  std::atomic<bool> auto_speak_{true};
  std::atomic<bool> running_{false};
  std::atomic<bool> busy_{false};
  std::atomic<uint64_t> generation_{0};

  std::mutex cancel_mu_;
  std::atomic<bool>* active_cancel_ = nullptr;  ///< 指向当前请求的取消标志

  mutable std::mutex prompt_mu_;
  std::string system_prompt_;

  // 一轮回答的合成耗时累计（合成是异步的，done 之后才知道总数）
  std::mutex tts_acc_mu_;
  std::string tts_acc_id_;
  int tts_acc_pending_ = 0;
  long tts_acc_ms_ = 0;
  long tts_acc_asr_ = -1;
  bool tts_acc_llm_done_ = false;

  std::thread worker_;
  std::mutex q_mu_;
  std::condition_variable q_cv_;
  std::deque<Request> queue_;

  mutable std::mutex turns_mu_;
  std::deque<Turn> turns_;

  mutable std::mutex tts_mu_;
  speech_agent_tts::TtsParams tts_params_;

  std::atomic<uint64_t> total_user_{0};
  std::atomic<uint64_t> total_replies_{0};
  std::atomic<uint64_t> total_errors_{0};

  std::mutex tts_cb_mu_;
};

}  // namespace speech_agent_all

#endif  // SPEECH_AGENT_ALL_DIALOGUE_ENGINE_H_
