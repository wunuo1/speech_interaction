// Copyright (c) 2024, D-Robotics.
//
// speech_interaction 运行时设置：大模型 / TTS / 对话行为。
// 配置文件放在 <包根>/config/：
//   llm.json       —— 接口地址、密钥、模型（默认 deepseek-flash）
//   settings.json  —— 页面可改的运行时设置（音色、语速、音量、自动播报…）

#ifndef SPEECH_AGENT_ALL_SETTINGS_H_
#define SPEECH_AGENT_ALL_SETTINGS_H_

#include <mutex>
#include <string>

namespace speech_agent_all {

struct Settings {
  // ---- 大模型 ----
  std::string base_url = "https://ai-api.d-robotics.cc/v1";
  std::string api_key;
  std::string model = "deepseek-flash";
  std::string system_prompt =
      "你是一台 RDK 语音交互机器人的助手，名字叫“小地瓜”。"
      "回答要口语化、简短（一般不超过三句），适合直接朗读出来；"
      "不要使用 Markdown、表格、代码块或表情符号；遇到不确定的事就直说。";
  double temperature = 0.6;
  int max_tokens = 800;
  int history_turns = 8;   ///< 带多少轮历史（1 轮 = 用户 + 助手）

  // ---- TTS ----
  std::string voice = "x_yezi_cpu5_10";
  int speed = 75;
  int pitch = 80;
  int volume = 90;         ///< 软件音量（SDK），0~100
  int dac_volume = -1;     ///< 硬件 DAC 音量，-1 = 启动时不改
  bool auto_speak = true;  ///< 助手回复自动朗读

  // ---- 交互 ----
  bool barge_in = true;        ///< 唤醒词打断：朗读中喊唤醒词即停止朗读
  bool show_events = true;     ///< 页面显示唤醒/命令词事件
  std::string wake_word = "tdtd";  ///< 唤醒词资源 id（res/ivw_3.17.12/<id>，重启生效）
  bool wake_gate = false;      ///< 对话必须先唤醒（唤醒后 wake_window_sec 秒内免唤醒）
  int wake_window_sec = 10;    ///< 唤醒后的连续对话窗口，5~600 秒

  // ---- ASR ----
  int asr_silence_ms = 500;    ///< 停顿多久算一句说完（毫秒，200~3000），网页滑块实时可调
  double asr_energy_db = 9.0;  ///< 断句能量：比底噪高多少 dB 算人声（3~20），网页滑块实时可调

  // ---- 网络 ----
  int connect_timeout_ms = 8000;
  int timeout_ms = 120000;
};

/** 包根目录（以 / 结尾）：<可执行文件目录>/../ */
std::string PackageRoot();
/** 配置目录（以 / 结尾）：$SPEECH_AGENT_ALL_CONFIG > <包根>/config */
std::string ConfigDir();
/** web 目录（以 / 结尾）：<包根>/web */
std::string WebDir();

/** 从 config/llm.json + config/settings.json 读设置；返回值是提示信息（可为空）。 */
std::string LoadSettings(Settings* out);
/** 保存页面可改的运行时设置到 config/settings.json。0 = 成功。 */
int SaveRuntimeSettings(const Settings& s, std::string* err);
/** 保存大模型设置（只在用户显式改模型时用）。0 = 成功。 */
int SaveLlmSettings(const Settings& s, std::string* err);

/** 线程安全的设置容器：读多写少。 */
class SettingsStore {
 public:
  explicit SettingsStore(const Settings& s) : s_(s) {}
  Settings Get() const {
    std::lock_guard<std::mutex> lk(mu_);
    return s_;
  }
  void Set(const Settings& s) {
    std::lock_guard<std::mutex> lk(mu_);
    s_ = s;
  }
  void SetApiKey(const std::string& k) {
    std::lock_guard<std::mutex> lk(mu_);
    s_.api_key = k;
  }
  std::string ApiKey() const {
    std::lock_guard<std::mutex> lk(mu_);
    return s_.api_key;
  }

 private:
  mutable std::mutex mu_;
  Settings s_;
};

}  // namespace speech_agent_all

#endif  // SPEECH_AGENT_ALL_SETTINGS_H_
