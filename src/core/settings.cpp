// Copyright (c) 2024, D-Robotics.

#include "speech_agent/core/settings.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#include <json/json.h>

namespace speech_agent_all {
namespace {

bool ReadFile(const std::string& path, std::string* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  *out = ss.str();
  return true;
}

bool ParseJson(const std::string& text, Json::Value* root, std::string* err) {
  Json::CharReaderBuilder b;
  b["collectComments"] = false;
  std::unique_ptr<Json::CharReader> reader(b.newCharReader());
  std::string errs;
  if (!reader->parse(text.data(), text.data() + text.size(), root, &errs)) {
    if (err) *err = errs;
    return false;
  }
  return true;
}

std::string Str(const Json::Value& v, const char* key, const std::string& def) {
  if (v.isMember(key) && v[key].isString()) return v[key].asString();
  return def;
}

int Int(const Json::Value& v, const char* key, int def) {
  if (v.isMember(key) && v[key].isInt()) return v[key].asInt();
  return def;
}

double Num(const Json::Value& v, const char* key, double def) {
  if (v.isMember(key) && v[key].isNumeric()) return v[key].asDouble();
  return def;
}

bool Bool(const Json::Value& v, const char* key, bool def) {
  if (v.isMember(key) && v[key].isBool()) return v[key].asBool();
  return def;
}

int WriteFile0600(const std::string& path, const std::string& body) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f) return -errno;
  f << body;
  f.close();
  if (!f) return -EIO;
  ::chmod(path.c_str(), 0600);
  return 0;
}

std::string Rooted(const std::string& dir) {
  if (dir.empty()) return dir;
  return dir.back() == '/' ? dir : dir + "/";
}

}  // namespace

std::string PackageRoot() {
  char buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return std::string();
  buf[n] = '\0';
  std::string path(buf);
  size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) return std::string();
  std::string dir = path.substr(0, slash);  // .../build
  size_t slash2 = dir.find_last_of('/');
  if (slash2 == std::string::npos) return std::string();
  return dir.substr(0, slash2) + "/";       // 包根
}

std::string ConfigDir() {
  const char* env = std::getenv("SPEECH_AGENT_ALL_CONFIG");
  if (env != nullptr && env[0] != '\0') return Rooted(env);
  std::string root = PackageRoot();
  if (root.empty()) return std::string("./config/");
  return root + "config/";
}

std::string WebDir() {
  std::string root = PackageRoot();
  if (root.empty()) return std::string("./web/");
  return root + "web/";
}

std::string LoadSettings(Settings* out) {
  if (out == nullptr) return "internal error";
  Settings s;
  std::string msg;

  // 环境变量优先于文件（方便临时换 key / 换模型）
  const char* env_key = std::getenv("SPEECH_AGENT_LLM_KEY");
  if (env_key == nullptr || env_key[0] == '\0') env_key = std::getenv("DEEPSEEK_API_KEY");
  if (env_key != nullptr && env_key[0] != '\0') s.api_key = env_key;

  std::string text, err;
  if (ReadFile(ConfigDir() + "llm.json", &text)) {
    Json::Value v;
    if (ParseJson(text, &v, &err) && v.isObject()) {
      s.base_url = Str(v, "base_url", s.base_url);
      if (s.api_key.empty()) s.api_key = Str(v, "api_key", "");
      s.model = Str(v, "model", s.model);
      s.system_prompt = Str(v, "system_prompt", s.system_prompt);
      s.temperature = Num(v, "temperature", s.temperature);
      s.max_tokens = Int(v, "max_tokens", s.max_tokens);
      s.history_turns = Int(v, "history_turns", s.history_turns);
      s.connect_timeout_ms = Int(v, "connect_timeout_ms", s.connect_timeout_ms);
      s.timeout_ms = Int(v, "timeout_ms", s.timeout_ms);
    } else {
      msg += "config/llm.json 解析失败：" + err + "；";
    }
  } else {
    msg += "未找到 config/llm.json；";
  }

  if (ReadFile(ConfigDir() + "settings.json", &text)) {
    Json::Value v;
    if (ParseJson(text, &v, &err) && v.isObject()) {
      s.voice = Str(v, "voice", s.voice);
      s.speed = Int(v, "speed", s.speed);
      s.pitch = Int(v, "pitch", s.pitch);
      s.volume = Int(v, "volume", s.volume);
      s.dac_volume = Int(v, "dac_volume", s.dac_volume);
      s.auto_speak = Bool(v, "auto_speak", s.auto_speak);
      /* 旧配置里叫 wake_interrupt（只支持唤醒词打断），新名字 barge_in，兼容读旧的 */
      s.barge_in = Bool(v, "barge_in", Bool(v, "wake_interrupt", s.barge_in));
  s.asr_silence_ms = Int(v, "asr_silence_ms", s.asr_silence_ms);
  if (s.asr_silence_ms < 200) s.asr_silence_ms = 200;
  if (s.asr_silence_ms > 3000) s.asr_silence_ms = 3000;
  s.asr_energy_db = Num(v, "asr_energy_db", s.asr_energy_db);
  if (s.asr_energy_db < 3.0) s.asr_energy_db = 3.0;
  if (s.asr_energy_db > 20.0) s.asr_energy_db = 20.0;
      s.show_events = Bool(v, "show_events", s.show_events);
      s.wake_word = Str(v, "wake_word", s.wake_word);
      s.wake_gate = Bool(v, "wake_gate", s.wake_gate);
      s.wake_window_sec = Int(v, "wake_window_sec", s.wake_window_sec);
      s.model = Str(v, "model", s.model);
      s.system_prompt = Str(v, "system_prompt", s.system_prompt);
    } else {
      msg += "config/settings.json 解析失败：" + err + "；";
    }
  }

  if (s.wake_word.empty() || s.wake_word.size() > 40) s.wake_word = "tdtd";
  if (s.wake_window_sec < 5) s.wake_window_sec = 5;
  if (s.wake_window_sec > 600) s.wake_window_sec = 600;

  if (s.api_key.empty()) msg += "未配置 API Key（config/llm.json 的 api_key 或 $DEEPSEEK_API_KEY）；";
  *out = s;
  return msg;
}

int SaveRuntimeSettings(const Settings& s, std::string* err) {
  Json::Value v(Json::objectValue);
  v["voice"] = s.voice;
  v["speed"] = s.speed;
  v["pitch"] = s.pitch;
  v["volume"] = s.volume;
  v["dac_volume"] = s.dac_volume;
  v["auto_speak"] = s.auto_speak;
  v["barge_in"] = s.barge_in;
  v["asr_silence_ms"] = s.asr_silence_ms;
  v["asr_energy_db"] = s.asr_energy_db;
  v["show_events"] = s.show_events;
  v["wake_word"] = s.wake_word;
  v["wake_gate"] = s.wake_gate;
  v["wake_window_sec"] = s.wake_window_sec;
  v["model"] = s.model;
  v["system_prompt"] = s.system_prompt;

  Json::StreamWriterBuilder b;
  b["indentation"] = "  ";
  const std::string body = Json::writeString(b, v);

  const std::string dir = ConfigDir();
  ::mkdir(dir.c_str(), 0700);
  int rc = WriteFile0600(dir + "settings.json", body + "\n");
  if (rc != 0 && err != nullptr) *err = std::strerror(-rc);
  return rc;
}

int SaveLlmSettings(const Settings& s, std::string* err) {
  Json::Value old(Json::objectValue);
  std::string text, perr;
  if (ReadFile(ConfigDir() + "llm.json", &text)) ParseJson(text, &old, &perr);
  if (!old.isObject()) old = Json::Value(Json::objectValue);

  old["base_url"] = s.base_url;
  if (!s.api_key.empty()) old["api_key"] = s.api_key;
  old["model"] = s.model;
  old["system_prompt"] = s.system_prompt;
  old["temperature"] = s.temperature;
  old["max_tokens"] = s.max_tokens;
  old["history_turns"] = s.history_turns;
  old["connect_timeout_ms"] = s.connect_timeout_ms;
  old["timeout_ms"] = s.timeout_ms;

  Json::StreamWriterBuilder b;
  b["indentation"] = "  ";
  const std::string body = Json::writeString(b, old);
  const std::string dir = ConfigDir();
  ::mkdir(dir.c_str(), 0700);
  int rc = WriteFile0600(dir + "llm.json", body + "\n");
  if (rc != 0 && err != nullptr) *err = std::strerror(-rc);
  return rc;
}

}  // namespace speech_agent_all
