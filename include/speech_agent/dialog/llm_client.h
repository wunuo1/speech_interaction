// Copyright (c) 2024, D-Robotics.
//
// OpenAI 兼容的流式对话客户端（libcurl + SSE）。默认指向 RDK 的 AI 网关：
//   https://ai-api.d-robotics.cc/v1 ，模型 deepseek-flash。
//
// 只要服务端兼容 /v1/chat/completions + `data: {...}` 的 SSE 格式，
// 换任何地址/模型都能用（--llm-url / --llm-model / config/llm.json）。

#ifndef SPEECH_AGENT_ALL_LLM_CLIENT_H_
#define SPEECH_AGENT_ALL_LLM_CLIENT_H_

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace speech_agent_all {

struct LlmConfig {
  std::string base_url = "https://ai-api.d-robotics.cc/v1";
  std::string api_key;
  std::string model = "deepseek-flash";
  double temperature = 0.6;
  int max_tokens = 800;
  bool disable_thinking = true;  ///< 传 "thinking":{"type":"disabled"}，省掉思考链的等待
  int connect_timeout_ms = 8000;
  int timeout_ms = 120000;
};

struct ChatMessage {
  std::string role;     ///< system / user / assistant
  std::string content;
};

struct LlmUsage {
  int prompt_tokens = 0;
  int completion_tokens = 0;
  bool has_usage = false;
};

class LlmClient {
 public:
  explicit LlmClient(const LlmConfig& cfg = LlmConfig());

  void SetConfig(const LlmConfig& cfg);
  LlmConfig config() const;

  /**
   * 同步流式请求。每收到一段正文就调用 on_delta（可能为空串）。
   * 返回 false 表示失败；cancel 置 true 时返回 false 且 err="cancelled"。
   * full_text 收集完整回复，usage 可为空。
   */
  bool ChatStream(const std::vector<ChatMessage>& messages,
                  const std::function<void(const std::string&)>& on_delta,
                  std::string* full_text, LlmUsage* usage, std::string* err,
                  const std::atomic<bool>* cancel);

  /** 列出 /models（调试用）。 */
  static bool ListModels(const std::string& base_url, const std::string& api_key,
                         std::vector<std::string>* out, std::string* err);

 private:
  struct SseState;

  mutable std::mutex cfg_mu_;
  LlmConfig cfg_;

  std::mutex req_mu_;  ///< 同一时刻只跑一个请求
};

}  // namespace speech_agent_all

#endif  // SPEECH_AGENT_ALL_LLM_CLIENT_H_
