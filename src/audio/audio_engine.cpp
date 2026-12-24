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

#include "speech_agent/audio/audio_engine.h"
#include "speech_agent/audio/mic_probe.h"

#include <iconv.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>

#include <json/json.h>

namespace speech_agent_audio {
namespace {

/* ----------------------------- 日志 ----------------------------- */
enum LogLevel { kLogDebug = 0, kLogInfo, kLogWarn, kLogError };

const char* LevelTag(int level) {
  switch (level) {
    case kLogDebug: return "DEBUG";
    case kLogInfo:  return "INFO";
    case kLogWarn:  return "WARN";
    default:        return "ERROR";
  }
}

void Log(int level, const char* fmt, ...) {
  char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);

  auto now = std::chrono::system_clock::now();
  auto sec = std::chrono::system_clock::to_time_t(now);
  long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                 now.time_since_epoch()).count() % 1000;
  std::tm t = *std::localtime(&sec);
  char ts[32];
  std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03ld",
                t.tm_hour, t.tm_min, t.tm_sec, ms);
  std::fprintf(stderr, "[%s] [%s] %s\n", ts, LevelTag(level), msg);
}

#define SA_LOGD(...) Log(kLogDebug, __VA_ARGS__)
#define SA_LOGI(...) Log(kLogInfo, __VA_ARGS__)
#define SA_LOGW(...) Log(kLogWarn, __VA_ARGS__)
#define SA_LOGE(...) Log(kLogError, __VA_ARGS__)

std::string NowString() {
  auto now = std::chrono::system_clock::now();
  auto sec = std::chrono::system_clock::to_time_t(now);
  long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                 now.time_since_epoch()).count() % 1000;
  std::tm t = *std::localtime(&sec);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03ld",
                t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                t.tm_hour, t.tm_min, t.tm_sec, ms);
  return std::string(buf);
}

std::string GetEnvOr(const char* name, const std::string& fallback) {
  const char* v = std::getenv(name);
  return (v != nullptr && v[0] != '\0') ? std::string(v) : fallback;
}

bool FileExists(const std::string& path) {
  std::ifstream f(path);
  return f.good();
}

std::string EnsureTrailingSlash(std::string path) {
  if (!path.empty() && path.back() != '/') {
    path.push_back('/');
  }
  return path;
}

}  // namespace

const char* EventTypeName(EventType type) {
  switch (type) {
    case EventType::kWakeup:         return "wakeup";
    case EventType::kCommandWord:    return "command_word";
    case EventType::kDoa:            return "doa";
    case EventType::kVadBegin:       return "vad_begin";
    case EventType::kVadMid:         return "vad_mid";
    case EventType::kVadEnd:         return "vad_end";
    case EventType::kVadWaitTimeout: return "vad_wait_timeout";
    case EventType::kAsr:            return "asr";
    case EventType::kAsrFinal:       return "asr_final";
  }
  return "unknown";
}

Engine::Engine(Config cfg) : cfg_(std::move(cfg)) {}

Engine::~Engine() { DeInit(); }

/* --------------------------- 静态工具 --------------------------- */

std::string Engine::ExecutableDir() {
  char buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return ".";
  buf[n] = '\0';
  std::string path(buf);
  size_t pos = path.find_last_of('/');
  return (pos == std::string::npos) ? std::string(".") : path.substr(0, pos);
}

std::string Engine::ResolveCfgRoot(const std::string& override_root) {
  auto check = [](const std::string& candidate) -> std::string {
    std::string root = EnsureTrailingSlash(candidate);
    if (!FileExists(root + "res/vtn/vtn.ini")) return "";
    char resolved[4096];
    if (::realpath(root.c_str(), resolved) != nullptr) {
      return EnsureTrailingSlash(std::string(resolved));
    }
    return root;
  };

  // 显式指定（参数 / 环境变量）时严格校验，回退会让"写错路径"变成静默 bug
  if (!override_root.empty()) {
    return check(override_root);
  }
  std::string env = GetEnvOr("SPEECH_AGENT_AUDIO_RES", "");
  if (!env.empty()) {
    return check(env);
  }

  std::vector<std::string> candidates;
  // <exe_dir>/../  (bin/speech_audio_demo -> pkg 根)
  candidates.push_back(ExecutableDir() + "/../");
  candidates.push_back("./");

  std::string distro = GetEnvOr("TROS_DISTRO", "");
  if (!distro.empty()) {
    candidates.push_back("/opt/tros/" + distro + "/lib/speech_agent_audio");
  }
  candidates.push_back("/opt/tros/humble/lib/speech_agent_audio");

  for (const auto& c : candidates) {
    std::string root = check(c);
    if (!root.empty()) return root;
  }
  return "";
}

/* ---------------------------- 初始化 ---------------------------- */

int Engine::Init() {
  if (initialized_) return 0;

  if (cfg_.cfg_root_path.empty()) {
    cfg_.cfg_root_path = ResolveCfgRoot();
  }
  if (cfg_.cfg_root_path.empty()) {
    SA_LOGE("cannot locate resource root, set Config::cfg_root_path "
            "or env SPEECH_AGENT_AUDIO_RES");
    return -1;
  }
  cfg_.cfg_root_path = EnsureTrailingSlash(cfg_.cfg_root_path);

  if (cfg_.mic_type != "4mic" && cfg_.mic_type != "6mic") {
    SA_LOGE("invalid mic_type '%s' (expect 4mic or 6mic)", cfg_.mic_type.c_str());
    return -1;
  }

  SA_LOGI("cfg_root     : %s", cfg_.cfg_root_path.c_str());
  SA_LOGI("micphone_name: %s", cfg_.micphone_name.c_str());
  SA_LOGI("mic_type     : %s", cfg_.mic_type.c_str());
  SA_LOGI("vad_eos      : %d ms", cfg_.vad_eos_timeout);

  bool ok = true;
  if (DeviceInit() != 0) {
    SA_LOGE("micphone device init failed");
    ok = false;
  }
  if (SpeechEngineInit() != 0) {
    SA_LOGE("speech engine init failed");
    ok = false;
  }
  if (VadInit() != 0) {
    SA_LOGE("vad init failed");
    ok = false;
  }
  if (!ok) {
    return -1;
  }

  initialized_ = true;
  // 命令词资源生成较慢，放到后台线程，与原实现一致
  cmd_init_thread_ = std::thread(&Engine::CmdInit, this);
  return 0;
}

int Engine::DeviceInit() {
  SA_LOGI("init to capture audio");
  micphone_device_ = alsa_device_allocate();
  if (micphone_device_ == nullptr) {
    SA_LOGE("allocate alsa device failed");
    return -1;
  }

  micphone_device_->name = const_cast<char*>(cfg_.micphone_name.c_str());
  micphone_device_->format = SND_PCM_FORMAT_S16;
  micphone_device_->direct = SND_PCM_STREAM_CAPTURE;
  micphone_device_->rate = cfg_.rate;
  micphone_device_->channels = cfg_.channels;
  micphone_device_->buffer_time = cfg_.buffer_time;
  micphone_device_->nperiods = cfg_.nperiods;
  micphone_device_->period_size = cfg_.period_size;

  int ret = alsa_device_init(micphone_device_);
  if (ret < 0) {
    SA_LOGE("alsa device init fail, ret=%d", ret);
    alsa_device_free(micphone_device_);
    micphone_device_ = nullptr;
    return -1;
  }
  return 0;
}

int Engine::SpeechEngineInit() {
  int ret = speech_agent_vtn_init(&vtn_ctx_,
                                  reinterpret_cast<void*>(VtnCallbackHandler),
                                  this,
                                  cfg_.cfg_root_path.c_str(),
                                  cfg_.mic_type.c_str());
  if (ret != 0) {
    SA_LOGE("speech_agent_vtn_init failed:%d", ret);
    return -1;
  }
  proc_interact_ = reinterpret_cast<proc_vtn_api_interact>(vtn_ctx_.proc_interact);
  SA_LOGI("speech engine init success");
  return 0;
}

int Engine::VadInit() {
  SA_LOGI("vad init");
  void* vad_handle = nullptr;
  int ret = speech_agent_vad_init(&vad_handle,
                                  reinterpret_cast<void*>(VadCallback),
                                  this,
                                  cfg_.cfg_root_path.c_str(),
                                  cfg_.vad_eos_timeout);
  if (ret != 0) {
    SA_LOGE("speech_agent_vad_init failed:%d", ret);
    return -1;
  }
  vad_handle_ = static_cast<VADHandle>(vad_handle);
  vad_eos_applied_ = cfg_.vad_eos_timeout;
  return 0;
}

/* -------------------------- 命令词资源 -------------------------- */

std::string Engine::TrimSpace(std::string s) const {
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), [](unsigned char ch) {
    return !std::isspace(ch);
  }));
  s.erase(std::find_if(s.rbegin(), s.rend(), [](unsigned char ch) {
    return !std::isspace(ch);
  }).base(), s.end());
  return s;
}

std::string Engine::Utf8ToGbk(const std::string& utf8_str) const {
  if (utf8_str.empty()) return "";
  iconv_t cd = iconv_open("GBK", "UTF-8");
  if (cd == reinterpret_cast<iconv_t>(-1)) return "";

  size_t in_left = utf8_str.size();
  size_t out_left = in_left * 2 + 1;
  std::vector<char> buffer(out_left, 0);

  char* in_buf = const_cast<char*>(utf8_str.c_str());
  char* out_buf = buffer.data();
  size_t rc = iconv(cd, &in_buf, &in_left, &out_buf, &out_left);
  iconv_close(cd);
  if (rc == static_cast<size_t>(-1)) return "";
  return std::string(buffer.data());
}

std::vector<std::string> Engine::ParseCmdFile() {
  std::string cmd_word_path = cfg_.cfg_root_path + "res/cmd_word/cmd_word.json";
  std::ifstream cmd_word_file(cmd_word_path);
  if (!cmd_word_file.is_open()) {
    SA_LOGE("open cmd word file failed:%s", cmd_word_path.c_str());
    return {};
  }
  Json::Value root;
  Json::Reader reader;
  if (!reader.parse(cmd_word_file, root, false)) {
    SA_LOGE("parse cmd word file failed:%s", cmd_word_path.c_str());
    return {};
  }
  Json::Value cmd_word_arr = root["cmd_word"];
  std::vector<std::string> cmd_list;
  for (int i = 0; i < static_cast<int>(cmd_word_arr.size()); ++i) {
    Json::Value item = cmd_word_arr[i];
    std::string cmd_text = TrimSpace(item["text"].asString());
    std::string cmd_pinyin = TrimSpace(item["pinyin"].asString());
    SA_LOGI("cmd word text:%s, pinyin:%s", cmd_text.c_str(), cmd_pinyin.c_str());
    if (!cmd_text.empty() && !cmd_pinyin.empty()) {
      cmd_words_.emplace(cmd_text);
      cmd_list.push_back(cmd_text + ";" + cmd_pinyin);
    }
  }
  return cmd_list;
}

void Engine::EvaluateCmdWord(const std::vector<std::string>& cmd_list) {
  for (const auto& cmd_word : cmd_list) {
    size_t pos = cmd_word.find(';');
    if (pos == std::string::npos) {
      SA_LOGE("cmd word invalid:%s", cmd_word.c_str());
      continue;
    }
    std::string hanzi = Utf8ToGbk(cmd_word.substr(0, pos));
    if (hanzi.empty()) {
      SA_LOGE("cmd word does not contain Chinese characters:%s", cmd_word.c_str());
      continue;
    }
    char evaluate_word_buf[128] = {0};
    size_t copy_len = std::min(hanzi.size(), sizeof(evaluate_word_buf) - 1U);
    if (copy_len > 0) {
      memcpy(evaluate_word_buf, hanzi.c_str(), copy_len);
    }
    evaluate_word_buf[copy_len] = '\0';

    DEFINE_INTERACT_INFO(256, 128, 128, 128);
    interact_info.type = VTN_INTERACT_TYPE_EVALUATE_WAKE_WORD;
    interact_info.in.raw_size = 0;
    interact_info.in.str_size =
        1U + static_cast<unsigned int>(snprintf(
                 interact_info.in.str, interact_info.in.str_size - 1U,
                 "{ \"params\":{ \"word\":\"%s\" } }", evaluate_word_buf));
    if (proc_interact_ == nullptr) {
      SA_LOGE("proc interact is null, not evaluate cmd word");
      continue;
    }
    vtn_status_code_e vtn_status =
        proc_interact_(reinterpret_cast<vtn_handle>(vtn_ctx_.vtn_handle), &interact_info);
    if (vtn_status != VTN_STATUS_SUCCESS) {
      SA_LOGE("evaluate cmd word failed:%d", static_cast<int>(vtn_status));
      continue;
    }
    if (!(VTN_INTERACT_OUTPUT_TYPE_STR & interact_info.with_out)) {
      SA_LOGE("no interact result string for:%s", hanzi.c_str());
      continue;
    }
    SA_LOGW("evaluate cmd word:%s => %s", cmd_word.substr(0, pos).c_str(),
            interact_info.out.str);
  }
}

void Engine::GenerateCmdRes(const std::string& cmd_res_file_path,
                            const std::vector<std::string>& cmd_list) {
  std::string cmd_word;
  for (std::size_t i = 0; i < cmd_list.size(); ++i) {
    cmd_word += cmd_list[i];
    if (i != cmd_list.size() - 1) cmd_word += ",";
  }
  SA_LOGW("generate cmd res for [%s]", cmd_word.c_str());

  DEFINE_INTERACT_INFO(4096, 512, 512, 16384);
  interact_info.type = VTN_INTERACT_TYPE_GENERATE_WAKE_WORD_RES;
  interact_info.in.raw_size = 0;
  interact_info.in.str_size =
      1U + static_cast<unsigned int>(snprintf(
               interact_info.in.str, interact_info.in.str_size - 1U,
               "{ \"params\":{ \"word\":\"%s\" } }", cmd_word.c_str()));
  if (proc_interact_ == nullptr) {
    SA_LOGE("proc interact is null, not generate cmd res");
    return;
  }
  vtn_status_code_e vtn_status =
      proc_interact_(reinterpret_cast<vtn_handle>(vtn_ctx_.vtn_handle), &interact_info);
  if (vtn_status != VTN_STATUS_SUCCESS) {
    SA_LOGE("generate cmd res failed:%d", static_cast<int>(vtn_status));
    return;
  }
  if (!(VTN_INTERACT_OUTPUT_TYPE_RAW & interact_info.with_out)) {
    SA_LOGE("no interact result raw for:%s", cmd_word.c_str());
    return;
  }
  SA_LOGW("generate cmd res:%s => %zu bytes", cmd_word.c_str(),
          static_cast<size_t>(interact_info.out.raw_size));

  std::ofstream out_file(cmd_res_file_path, std::ios::binary | std::ios::out);
  if (!out_file.is_open()) {
    SA_LOGE("create cmd res failed:%s", cmd_res_file_path.c_str());
    return;
  }
  out_file.write(reinterpret_cast<char*>(interact_info.out.raw),
                 interact_info.out.raw_size);
  SA_LOGI("save generated word res to:%s", cmd_res_file_path.c_str());
}

void Engine::AddCmdWordRes(const std::string& cmd_res_file_path) {
  DEFINE_INTERACT_INFO(512, 16384, 512, 512);
  interact_info.type = VTN_INTERACT_TYPE_ADD_WAKE_WORD_RES;
  std::ifstream in_file(cmd_res_file_path, std::ios::binary | std::ios::ate);
  if (!in_file.is_open()) {
    SA_LOGE("open cmd res failed:%s", cmd_res_file_path.c_str());
    return;
  }
  std::streamsize file_size = in_file.tellg();
  if (file_size <= 0) {
    SA_LOGE("cmd res is null:%s", cmd_res_file_path.c_str());
    return;
  }
  in_file.seekg(0, std::ios::beg);
  in_file.read(reinterpret_cast<char*>(interact_info.in.raw), file_size);
  if (in_file.gcount() != file_size) {
    SA_LOGE("cmd res size:%zd, but read size:%zd", file_size, in_file.gcount());
    return;
  }
  interact_info.in.raw_size = file_size;
  interact_info.in.str_size = 0;
  if (proc_interact_ == nullptr) {
    SA_LOGE("proc interact is null, not add cmd res");
    return;
  }
  vtn_status_code_e vtn_status =
      proc_interact_(reinterpret_cast<vtn_handle>(vtn_ctx_.vtn_handle), &interact_info);
  if (vtn_status != VTN_STATUS_SUCCESS) {
    SA_LOGE("add cmd res failed:%d", static_cast<int>(vtn_status));
    return;
  }
  if (!(VTN_INTERACT_OUTPUT_TYPE_STR & interact_info.with_out)) {
    SA_LOGE("no interact result string for:%s", cmd_res_file_path.c_str());
    return;
  }
  SA_LOGW("succeed add_word_res:%s", interact_info.out.str);
}

void Engine::CmdInit() {
  SA_LOGI("cmd init");
  std::vector<std::string> cmd_list = ParseCmdFile();
  if (cmd_list.empty()) {
    SA_LOGW("no cmd word configured, only wakeup/doa/vad will be reported");
  }
  EvaluateCmdWord(cmd_list);
  std::string cmd_res_file_path = cfg_.cfg_root_path + "res/cmd_word/cmd_res.bin";
  GenerateCmdRes(cmd_res_file_path, cmd_list);
  AddCmdWordRes(cmd_res_file_path);
  SA_LOGI("cmd init finish");
}

/* ---------------------------- 运行/停止 ---------------------------- */

int Engine::Start() {
  if (!initialized_) {
    SA_LOGE("engine not initialized");
    return -1;
  }
  if (running_.load()) return 0;
  if (cmd_init_thread_.joinable()) {
    cmd_init_thread_.join();
  }
  running_ = true;
  capture_thread_ = std::thread(&Engine::CaptureLoop, this);
  return 0;
}

void Engine::RequestStop() {
  if (!running_.exchange(false)) return;
  if (micphone_device_ != nullptr && micphone_device_->handle != nullptr) {
    // 让阻塞中的 snd_pcm_readi 立即返回（此时返回的错误是预期的，不打印）
    alsa_device_set_stopping(1);
    snd_pcm_drop(micphone_device_->handle);
  }
}

void Engine::Stop() {
  RequestStop();  // exchange 确保 Stop/DeInit 重入时只 drop 一次
  if (capture_thread_.joinable()) {
    capture_thread_.join();
  }
  alsa_device_set_stopping(0);
}

int Engine::Run() {
  if (Start() != 0) return -1;
  while (running_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  Stop();
  return 0;
}

int Engine::DeInit() {
  Stop();

  // 允许部分初始化失败后仍能安全释放
  if (micphone_device_ != nullptr) {
    alsa_device_deinit(micphone_device_);
    alsa_device_free(micphone_device_);
    micphone_device_ = nullptr;
  }
  if (vtn_ctx_.vtn_handle != nullptr || vtn_ctx_.proc_interact != nullptr) {
    speech_agent_vtn_deinit(&vtn_ctx_);
    vtn_ctx_ = speech_agent_vtn_ctx_t{};
  }
  if (vad_handle_ != nullptr) {
    speech_agent_vad_deinit(vad_handle_);
    vad_handle_ = nullptr;
  }
  if (cmd_init_thread_.joinable()) {
    cmd_init_thread_.join();
  }
  if (initialized_) {
    SA_LOGI("deinit done");
  }
  initialized_ = false;
  return 0;
}

void Engine::SetEventCallback(EventCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  event_cb_ = std::move(cb);
}

void Engine::SetAsrAudioCallback(AudioCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  asr_audio_cb_ = std::move(cb);
}

void Engine::SetLevelCallback(LevelCallback cb) {
  std::lock_guard<std::mutex> lock(level_mutex_);
  level_cb_ = std::move(cb);
}

void Engine::SetVadAudioCallback(AudioCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  vad_audio_cb_ = std::move(cb);
}

void Engine::SetRawAudioCallback(AudioCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  raw_audio_cb_ = std::move(cb);
}

void Engine::EmitEvent(EventType type, const std::string& text, float angle, int64_t wake_end_ms) {
  Event ev;
  ev.type = type;
  ev.text = text;
  ev.angle = angle;
  ev.wake_end_ms = wake_end_ms;
  ev.timestamp = NowString();

  EventCallback cb;
  {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    cb = event_cb_;
  }
  if (cb) {
    try {
      cb(ev);
    } catch (const std::exception& e) {
      SA_LOGE("event callback threw: %s", e.what());
    }
  }
}

void Engine::EmitAsrAudio(const uint8_t* data, size_t bytes) {
  // 调试：把 AUDIO_REC（降噪后识别音频）也落盘，用来和 AUDIO_VAD 对比端点表现。
  //   SPEECH_AGENT_REC_DUMP=/tmp/rec_in.raw
  static FILE* rec_fp = nullptr;
  static bool rec_inited = false;
  static size_t rec_bytes = 0;
  if (!rec_inited) {
    rec_inited = true;
    if (const char* path = ::getenv("SPEECH_AGENT_REC_DUMP")) {
      if (path[0]) rec_fp = ::fopen(path, "wb");
    }
  }
  if (rec_fp != nullptr && data != nullptr && rec_bytes < 16000u * 2u * 180u) {
    rec_bytes += bytes;
    std::fwrite(data, 1, bytes, rec_fp);
    std::fflush(rec_fp);
  }
  AudioCallback cb;
  {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    cb = asr_audio_cb_;
  }
  if (cb && data != nullptr && bytes > 0) {
    try {
      cb(data, bytes);
    } catch (const std::exception& e) {
      SA_LOGE("asr audio callback threw: %s", e.what());
    }
  }
}

void Engine::SetAecAudioCallback(AudioCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  aec_audio_cb_ = std::move(cb);
}

void Engine::EmitVadAudio(const uint8_t* data, size_t bytes) {
  AudioCallback cb;
  {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    cb = vad_audio_cb_;
  }
  if (cb && data != nullptr && bytes > 0) {
    try {
      cb(data, bytes);
    } catch (const std::exception& e) {
      SA_LOGE("vad audio callback threw: %s", e.what());
    }
  }
}

void Engine::EmitRawAudio(const uint8_t* data, size_t bytes) {
  AudioCallback cb;
  {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    cb = raw_audio_cb_;
  }
  if (cb && data != nullptr && bytes > 0) {
    try {
      cb(data, bytes);
    } catch (const std::exception& e) {
      SA_LOGE("raw audio callback threw: %s", e.what());
    }
  }
}

/* 引擎不输出音频时（4mic 唤醒前 / 两次会话之间），用原始麦克风音频喂 VAD：
   按 --mic-type 把 4 路或 6 路麦克风降混成单声道 16k s16。引擎自己在喂的时候跳过，
   避免重复喂。同一份降混音频还会通过 raw 回调发出去，供「免唤醒 ASR」使用。 */
void Engine::FeedRawToVad(const int16_t* interleaved, int frames) {
  if (interleaved == nullptr || frames <= 0) return;
  const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();

  // 0) 麦克风降混成单声道 16k/S16：免唤醒 ASR 的输入源。
  //    与 VTN 门控无关，所以 4mic 模式唤醒前也有连续音频。
  //    6mic 环形阵列是 6 麦 + 2 回采，前面 6 路都要混进来；只混 4 路会把
  //    第 5/6 颗麦的声音直接丢掉（外侧说话人正好落在这一对麦上）。
  const int mic_ch = (cfg_.mic_type == "4mic") ? 4 : 6;
  vad_mono_buf_.resize(static_cast<size_t>(frames));
  for (int i = 0; i < frames; ++i) {
    int32_t acc = 0;
    for (int c = 0; c < mic_ch; ++c) acc += interleaved[i * 8 + c];
    vad_mono_buf_[static_cast<size_t>(i)] = static_cast<int16_t>(acc / mic_ch);
  }
  EmitRawAudio(reinterpret_cast<const uint8_t*>(vad_mono_buf_.data()),
               static_cast<size_t>(frames) * sizeof(int16_t));

  // 1) 原始麦克风电平（按 mic_type 取 4/6 路的最大值）：两种模式都发，网页音量条与 VAD 灯都用它，
  //    比引擎的降噪流更贴近“现场有多吵”，不会被降噪/AEC 的抽动带偏
  if (now_ns - last_level_ns_.load() > 200000000LL) {
    last_level_ns_ = now_ns;
    /* 按通道算 RMS 再取最大：说话人可能只靠近某一支麦克风，
       直接多路平均会被远处的静音通道拉低，远场说话就更不容易超过底噪。
       6mic 取 6 路（死通道是 0，不影响取最大）。 */
    double ch_pow[6] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    for (int i = 0; i < frames; ++i) {
      for (int c = 0; c < mic_ch && c < 6; ++c) {
        double v = static_cast<double>(interleaved[i * 8 + c]) / 32768.0;
        ch_pow[c] += v * v;
      }
    }
    double acc_pow = ch_pow[0];
    for (int c = 1; c < mic_ch && c < 6; ++c) {
      if (ch_pow[c] > acc_pow) acc_pow = ch_pow[c];
    }
    LevelCallback cb;
    {
      std::lock_guard<std::mutex> lock(level_mutex_);
      cb = level_cb_;
    }
    if (cb) {
      double rms = std::sqrt(acc_pow / static_cast<double>(frames));
      double db = 20.0 * std::log10(rms + 1e-9);
      if (db < -96.0) db = -96.0;
      try { cb(db); } catch (...) {}
    }
  }

  // 2) 与引擎回调串行，避免回退时并发写入 VAD。
  std::lock_guard<std::mutex> lk(vad_mu_);
  if (vad_handle_ == nullptr) return;
  if (now_ns - last_vtn_vad_ns_.load() < 300000000LL ||
      now_ns - last_aec_vad_ns_.load() < 300000000LL) return;
  VADWriteAudio(vad_handle_,
                reinterpret_cast<const char*>(vad_mono_buf_.data()),
                static_cast<int>(frames * sizeof(int16_t)));
}

/* ---------------------------- 采集线程 ---------------------------- */

bool Engine::SetRecognitionBeam(int beam) {
  DEFINE_INTERACT_INFO(256, 16, 512, 16);
  interact_info.type = VTN_INTERACT_TYPE_SET_BEAM;
  interact_info.in.raw_size = 0;
  interact_info.in.str_size = 1 + std::snprintf(interact_info.in.str, interact_info.in.str_size,
      R"({"params":{"beam":%d}})", beam);
  const auto rc = proc_interact_(reinterpret_cast<vtn_handle>(vtn_ctx_.vtn_handle), &interact_info);
  if (rc != VTN_STATUS_SUCCESS) {
    SA_LOGW("%s SET_BEAM(%d) failed: %d", cfg_.mic_type.c_str(), beam, static_cast<int>(rc));
    return false;
  }
  SA_LOGI("%s SET_BEAM(%d): %s", cfg_.mic_type.c_str(), beam, beam < 0 ? "release" : "continuous REC + VAD");
  return true;
}

// X5 6mic 环阵：三对对径麦的到达时差投票。只为 VTN 选方向，不把 raw
// 送入识别器。35 mm 半径、16 kHz 时对径最大时差约 3.3 个采样点。
static int RingDirection(const int16_t* pcm, int frames) {
  if (frames < 64) return -1;
  constexpr int lag[] = {3, 2, -2, -3};  // 0/60/120/180 度，其余两档对称
  double score[6] = {};
  for (int mic = 0; mic < 3; ++mic) {
    for (int k = 0; k < 4; ++k) {
      double xx = 0, yy = 0, xy = 0;
      for (int i = 4; i < frames - 3; ++i) {
        const int a = 8 * i + mic, b = 8 * (i + lag[k]) + mic + 3;
        // 一阶差分抑制直流、低频风噪；归一化相关消除增益差。
        const double x = pcm[a] - pcm[a - 8], y = pcm[b] - pcm[b - 8];
        xx += x*x; yy += y*y; xy += x*y;
      }
      constexpr double kMinDiffRms = 80;  // PCM16，弱信号不抢方向
      if (std::min(xx, yy) < kMinDiffRms * kMinDiffRms * frames) continue;
      const double corr = xy / std::sqrt(xx * yy);
      score[(mic + k) % 6] += corr;
      if (k == 1 || k == 2) score[(mic + 6 - k) % 6] += corr;
    }
  }
  int best = 0;
  for (int b = 1; b < 6; ++b) if (score[b] > score[best]) best = b;
  // 交界处相邻两束近似等分时始终按同一环向取整，避免来回跳变。
  const int next = (best + 1) % 6;
  if (score[next] + 0.08 >= score[best]) best = next;
  return score[best] > 1.65 ? best : -1;  // 至少两对麦支持
}

// 4mic 线阵 35 mm @ 16 kHz。用跨两/三间距的麦对估计到达时差，
// 只用于选择 VTN 的左/中/右波束；识别与端点仍分别使用 REC、VAD。
static int LineBeam(const int16_t* pcm, int frames) {
  if (frames < 64) return -1;
  double ref = 0;
  for (int i = 0; i < frames; ++i) {
    const double l = pcm[8*i+6], r = pcm[8*i+7];
    ref += l*l + r*r;
  }
  if (ref > 2.0 * frames * 64 * 64) return -1;  // 扬声器回采活跃，不追踪播放声
  int votes[3] = {};
  for (int pair = 0; pair < 3; ++pair) {
    const int left = pair == 2 ? 1 : 0, right = pair == 0 ? 2 : 3;
    const int limit = right-left == 3 ? 5 : 3;
    double scores[11] = {};
    double best = 0;
    int delay = 0;
    for (int lag = -limit; lag <= limit; ++lag) {
      double xx = 0, yy = 0, xy = 0;
      for (int i = 6; i < frames-5; ++i) {
        const int a = 8*i + left, b = 8*(i-lag) + right;
        const double x = pcm[a] - pcm[a-8], y = pcm[b] - pcm[b-8];
        xx += x*x; yy += y*y; xy += x*y;
      }
      if (std::min(xx, yy) < frames * 64.0 * 64) continue;
      const double corr = xy / std::sqrt(xx * yy);
      scores[lag + limit] = corr;
      if (corr > best) { best = corr; delay = lag; }
    }
    if (best < 0.65) continue;
    // 对相关峰做亚采样插值，避免 15° 和 25° 都四舍五入为 1 点。
    double offset = delay;
    if (std::abs(delay) < limit) {
      const int peak = delay + limit;
      const double a = scores[peak-1], b = scores[peak+1];
      const double curvature = 2*best - a - b;
      if (curvature > 1e-6) offset += 0.5 * (b-a) / curvature;
    }
    // 侧束与中束交界约 17°，相邻麦时差约 0.50 个采样点。
    const double step = offset / (right-left);
    const int beam = step > 0.50 ? 2 : step < -0.50 ? 0 : 1;
    if (++votes[beam] >= 2) return beam;
  }
  return -1;
}

void Engine::CaptureLoop() {
  SA_LOGI("start to capture audio");
  if (micphone_device_ == nullptr || proc_interact_ == nullptr) {
    SA_LOGE("micphone device or engine not ready");
    return;
  }

  DEFINE_STR_INTERACT_INFO(1024, 1024);
  RESET_STR_INTERACT_INFO();
  interact_info.type = VTN_INTERACT_TYPE_FEED_AUDIO;

  snd_pcm_uframes_t frames = micphone_device_->period_size;
  int buffer_size = static_cast<int>(
      snd_pcm_frames_to_bytes(micphone_device_->handle, frames));

  // 4mic：8ch 拆成 6ch（0-3 为 mic，6-7 为回采）；6mic：8ch 直接送算法
  const bool is_4mic = (cfg_.mic_type == "4mic");
  const int vtn_input_size = is_4mic ? (buffer_size * 6 / 8) : buffer_size;
  std::vector<char> buffer(static_cast<size_t>(buffer_size));
  std::vector<char> buffer_remapped(
      static_cast<size_t>(is_4mic ? vtn_input_size : 0));

  MicProbe probe(is_4mic ? 4 : 6);
  bool beam_set = false, previous_request = false;
  int line_beam = 1, line_hold = 0;
  int ring_beam = -1, hold_frames = 0;
  int64_t retry_at = 0;
  while (running_.load()) {
    if (is_4mic) {
      const bool enable = continuous_output_.load();
      const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
      if (enable != previous_request) {
        retry_at = 0;
        line_beam = 1;
        line_hold = 0;
      }
      previous_request = enable;
      // WAKEUP_DETAIL 可能改变波束。恢复最近选定的方向，不再强制回正中。
      // 只在免唤醒连续模式恢复一次，不在 SDK 回调内重入 proc_interact。
      if (restore_continuous_beam_.exchange(false) && enable) {
        beam_set = false;
        retry_at = 0;
      }
      const bool stalled = enable && (now - rec_seen_ns_.load() > 1000000000LL ||
                                      now - vad_seen_ns_.load() > 1000000000LL);
      if (now >= retry_at && (beam_set != enable || stalled)) {
        if (SetRecognitionBeam(enable ? line_beam : -1)) beam_set = enable;
        retry_at = now + 3000000000LL;
      }
    }
    int ret = alsa_device_read(micphone_device_, buffer.data(), frames);
    if (!running_.load()) break;
    if (ret <= 0) {
      SA_LOGW("alsa device read failed:%d", ret);
      continue;
    }
    const auto* pcm = reinterpret_cast<const int16_t*>(buffer.data());
    if (!is_4mic) {
      // 在交给前端前选择本句波束；已起句、播报和唤醒接续期间不追踪。
      hold_frames = std::max(0, hold_frames - ret);
      if (restore_continuous_beam_.exchange(false)) {
        ring_beam = -1;  // 真唤醒后 SDK 自己选束，旧缓存不再有效
        hold_frames = 16000;
      }
      if (!continuous_output_.load()) {
        // circle6mic 的 SET_BEAM(-1) 会让下一帧 CAE 输出 6 而非 8 路，
        // 导致 SDK 断言。只停追踪、清缓存，下一次真唤醒由 SDK 接管选束。
        ring_beam = -1;
      } else if (!hold_frames && !pause_ring_.load() && !vad_segment_open_.load()) {
        const int beam = RingDirection(pcm, ret);
        if (beam >= 0 && beam != ring_beam) {
          if (SetRecognitionBeam(beam)) ring_beam = beam;
          hold_frames = 8000;  // 最多每 500 ms 一次，包括失败重试
        }
      }
    }
    if (is_4mic && beam_set && continuous_output_.load()) {
      line_hold = std::max(0, line_hold - ret);
      if (!line_hold && !vad_segment_open_.load()) {
        const int beam = LineBeam(pcm, ret);
        if (beam >= 0 && beam != line_beam) {
          if (SetRecognitionBeam(beam)) line_beam = beam;
          line_hold = 8000;  // 两次切换或失败重试至少相隔 500 ms
        }
      }
    }
    probe.Observe(pcm, ret);
    FeedRawToVad(pcm, ret);
    if (is_4mic) {
      int16_t* src = reinterpret_cast<int16_t*>(buffer.data());
      int16_t* dst = reinterpret_cast<int16_t*>(buffer_remapped.data());
      for (int i = 0; i < ret; ++i) {
        dst[6 * i + 0] = src[8 * i + 0];
        dst[6 * i + 1] = src[8 * i + 1];
        dst[6 * i + 2] = src[8 * i + 2];
        dst[6 * i + 3] = src[8 * i + 3];
        dst[6 * i + 4] = src[8 * i + 6];
        dst[6 * i + 5] = src[8 * i + 7];
      }
      interact_info.in.raw = buffer_remapped.data();
      interact_info.in.raw_size = ret * 6 * sizeof(int16_t);
    } else {
      interact_info.in.raw = buffer.data();
      interact_info.in.raw_size = ret * 8 * sizeof(int16_t);
    }
    vtn_status_code_e vtn_status =
        proc_interact_(reinterpret_cast<vtn_handle>(vtn_ctx_.vtn_handle), &interact_info);
    if (vtn_status != VTN_STATUS_SUCCESS) {
      SA_LOGE("proc_interact failed:%d", static_cast<int>(vtn_status));
      break;
    }
  }
  SA_LOGW("stop capture audio");
}

/* --------------------------- VTN 回调 --------------------------- */

void Engine::ParseAuthInfo(const char* info) {
  Json::Value root;
  Json::Reader reader;
  if (!reader.parse(info, root)) {
    SA_LOGW("parse auth info failed:%s", info);
    return;
  }
  if (!root.isMember("params") || !root["params"].isObject()) {
    SA_LOGW("parse auth params failed");
    return;
  }
  Json::Value& params = root["params"];
  if (!params.isMember("result") || !params["result"].isString()) {
    SA_LOGW("parse auth result failed");
    return;
  }
  SA_LOGW("auth result:%s", params["result"].asString().c_str());
}

void Engine::SwitchWakeMode(const std::string& mode) {
  if (proc_interact_ == nullptr || vtn_ctx_.vtn_handle == nullptr) return;
  DEFINE_INTERACT_INFO(256, 16, 512, 16);
  interact_info.type = VTN_INTERACT_TYPE_SWITCH_WAKE_MODE;
  interact_info.in.raw_size = 0;
  interact_info.in.str_size = 1U + static_cast<unsigned int>(snprintf(
                                         interact_info.in.str,
                                         interact_info.in.str_size - 1U,
                                         "{ \"params\":{ \"mode\":\"%s\" } }", mode.c_str()));
  vtn_status_code_e vtn_status =
      proc_interact_(reinterpret_cast<vtn_handle>(vtn_ctx_.vtn_handle), &interact_info);
  if (vtn_status != VTN_STATUS_SUCCESS) {
    SA_LOGW("switch wake mode(%s) failed:%d", mode.c_str(), static_cast<int>(vtn_status));
    return;
  }
  if ((interact_info.with_out & VTN_INTERACT_OUTPUT_TYPE_STR) != 0 &&
      interact_info.out.str != nullptr) {
    SA_LOGW("switch wake mode(%s) -> %s", mode.c_str(), interact_info.out.str);
  } else {
    SA_LOGW("switch wake mode(%s) ok", mode.c_str());
  }
}

void Engine::ParseWakeupEvent(const char* info, void* user_data) {
  Engine* self = static_cast<Engine*>(user_data);
  Json::Value root;
  Json::Reader reader;
  if (!reader.parse(info, root)) {
    SA_LOGW("parse wakeup info failed:%s", info);
    return;
  }
  if (!root.isMember("params") || !root["params"].isObject()) {
    SA_LOGW("parse wakeup params failed");
    return;
  }
  Json::Value& params = root["params"];
  if (!params.isMember("keyword") || !params["keyword"].isString() ||
      !params.isMember("keyword_type") || !params["keyword_type"].isString()) {
    SA_LOGW("parse keyword/keyword_type failed");
    return;
  }
  std::string keyword = params["keyword"].asString();
  std::string keyword_type = params["keyword_type"].asString();
  SA_LOGD("wakeup event: %s", info);

  if (keyword_type == VTN_KEYWORD_TYPE_STR_MAIN) {
    if (self->cmd_words_.find(keyword) != self->cmd_words_.end()) {
      SA_LOGW("cmd word:%s", keyword.c_str());
      self->EmitEvent(EventType::kCommandWord, keyword, 0.0f);
    } else {
      /* 不再 VADReset：VAD 常开后，唤醒瞬间复位会把正在处理的音频丢掉，
         导致唤醒后头几句检测不到 VAD；让 VAD 自己按 BOS/EOS 断句即可 */
      SA_LOGW("wakeup word:%s, %s", keyword.c_str(), NowString().c_str());
      const auto& end = params["end_ms"];
      self->EmitEvent(EventType::kWakeup, keyword, 0.0f, end.isInt64() ? end.asInt64() : -1);
    }
  } else if (keyword_type == VTN_KEYWORD_TYPE_STR_CMD) {
    SA_LOGW("cmd keyword word: %s", keyword.c_str());
  } else {
    SA_LOGW("unknown keyword type: %s", keyword_type.c_str());
  }
}

void Engine::ParseWakeupDetailEvent(const char* info, void* user_data) {
  Engine* self = static_cast<Engine*>(user_data);
  Json::Value root;
  Json::Reader reader;
  if (!reader.parse(info, root)) {
    SA_LOGW("parse wakeup detail failed:%s", info);
    return;
  }
  if (!root.isMember("params") || !root["params"].isObject()) {
    SA_LOGW("parse wakeup detail params failed");
    return;
  }
  Json::Value& params = root["params"];
  if (!params.isMember("keyword") || !params["keyword"].isString() ||
      !params.isMember("keyword_type") || !params["keyword_type"].isString()) {
    SA_LOGW("parse wakeup detail keyword failed");
    return;
  }
  if (params["keyword_type"].asString() == VTN_KEYWORD_TYPE_STR_MAIN &&
      params.isMember("angle")) {
    if (self->continuous_output_.load()) self->restore_continuous_beam_.store(true);
    float angle = params["angle"].asFloat();
    SA_LOGW("angle:%f", angle);
    self->EmitEvent(EventType::kDoa, "", angle);
  }
}

bool Engine::VadFromRec() {
  static const bool on = [] {
    const char* v = ::getenv("SPEECH_AGENT_VAD_FROM_REC");
    const bool r = (v != nullptr && v[0] == '1');
    if (r) SA_LOGI("VAD 改吃 AUDIO_REC（降噪后识别音频），不再吃 AUDIO_VAD");
    return r;
  }();
  return on;
}

void Engine::FeedAudioToVad(const char* audio, int len, void* user_data) {
  Engine* self = static_cast<Engine*>(user_data);
  std::lock_guard<std::mutex> lk(self->vad_mu_);
  if (self->vad_handle_ == nullptr) return;
  self->last_vtn_vad_ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
  // 注意：这里不做“唤醒后才喂 VAD”的门控，VAD 常开，
  // 这样页面上的 VAD 指示灯才能反映“当前是否有人声”，而不是只在唤醒后亮。
  // 调试开关：把喂给 VAD 的音频原样落盘，用来判断"EOS 不来"是算法还是输入的问题。
  //   SPEECH_AGENT_VAD_DUMP=/tmp/vad_in.raw ./build/speech_chat_demo ...
  // 16k/单声道/S16，最多存 180 秒。
  static FILE* dump_fp = nullptr;
  static bool dump_inited = false;
  static size_t dump_bytes = 0;
  if (!dump_inited) {
    dump_inited = true;
    if (const char* path = ::getenv("SPEECH_AGENT_VAD_DUMP")) {
      if (path[0]) {
        dump_fp = ::fopen(path, "wb");
        if (dump_fp) SA_LOGI("VAD 输入正在落盘：%s（最多 180 秒）", path);
      }
    }
  }
  if (dump_fp != nullptr && dump_bytes < 16000u * 2u * 180u) {
    dump_bytes += static_cast<size_t>(len);
    std::fwrite(audio, 1, static_cast<size_t>(len), dump_fp);
    std::fflush(dump_fp);
  }
  int ret = VADWriteAudio(self->vad_handle_, audio, len);
  if (ret != 0) {
    SA_LOGE("feed audio to vad failed:%d", ret);
  }
}

int Engine::SetVadEosTimeout(int ms) {
  if (ms <= 0) return -1;
  if (ms == vad_eos_applied_) return 0;
  if (vad_segment_open_.load()) return 1;
  // 先创建再切换，失败时继续用原句柄。不能持喂音锁等待 SDK 工作线程退出。
  void* next = nullptr;
  int rc = speech_agent_vad_init(&next, reinterpret_cast<void*>(VadCallback), this,
                                  cfg_.cfg_root_path.c_str(), ms);
  if (rc != 0 || !next) return -1;
  {
    std::lock_guard<std::mutex> lk(vad_mu_);
    if (vad_segment_open_.load()) rc = 1;
    else {
      std::swap(next, vad_handle_);
      vad_eos_applied_ = ms;
    }
  }
  if (next) speech_agent_vad_deinit(next);
  if (rc != 0) return rc;
  SA_LOGI("vad_eos 重建为 %d ms（网页「停顿判定」）", ms);
  return 0;
}

void Engine::VadCallback(int status, const char* audio, int a_len, void* user_data) {
  Engine* self = static_cast<Engine*>(user_data);
  switch (status) {
    case VAD_STATUS_FIND_BOS:
      if (!self->vad_segment_open_.exchange(true)) {
        SA_LOGW("vad begin");
        self->EmitEvent(EventType::kVadBegin, "", 0.0f);
      } else {
        self->EmitEvent(EventType::kVadMid, "", 0.0f);
      }
      break;
    case VAD_STATUS_CONTINUOUS:
    case VAD_STATUS_FIND_EOS:  // 短停顿，不结束当前识别会话
      if (self->vad_segment_open_.load()) self->EmitEvent(EventType::kVadMid, status == VAD_STATUS_FIND_EOS ? "pause" : "", 0.0f);
      break;
    case VAD_STATUS_BOS_TIMEOUT:
      /* VAD 常开后，空闲状态也会周期性 BOS 超时；只有“说过话但等不到结束”
         才有意义，否则只静默丢弃，避免刷日志/刷事件 */
      if (self->vad_segment_open_) {
        SA_LOGW("wait asr timeout");
        self->vad_segment_open_ = false;
        self->EmitEvent(EventType::kVadWaitTimeout, "", 0.0f);
      }
      break;
    case VAD_STATUS_SPEECH_FINISH:
      if (self->vad_segment_open_.exchange(false)) {
        SA_LOGW("vad speech finish");
        self->EmitEvent(EventType::kVadEnd, "", 0.0f);
      }
      break;
    default:
      break;
  }
  (void)audio;
  (void)a_len;
}

int Engine::VtnCallbackHandler(const vtn_callback_data_t* data_p, void* user_data) {
  Engine* self = static_cast<Engine*>(user_data);
  switch (data_p->type) {
    case VTN_CALLBACK_TYPE_AUTHORIZATION:
      ParseAuthInfo(static_cast<const char*>(data_p->data));
      break;
    case VTN_CALLBACK_TYPE_WAKEUP:
      ParseWakeupEvent(static_cast<const char*>(data_p->data), user_data);
      break;
    case VTN_CALLBACK_TYPE_WAKEUP_DETAIL:
      ParseWakeupDetailEvent(static_cast<const char*>(data_p->data), user_data);
      break;
    case VTN_CALLBACK_TYPE_AUDIO_AEC0: {
      // 仅启用已验证格式的 line4mic。AEC0 与 REC/VAD 可能同时到达。
      if (self->cfg_.mic_type != "4mic" || !data_p->data || data_p->data_size <= 0 ||
          data_p->data_size % 2) break;
      AudioCallback cb;
      {
        std::lock_guard<std::mutex> lock(self->callback_mutex_);
        cb = self->aec_audio_cb_;
      }
      if (!cb) break;
      const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
      // 专用 VAD 流优先；AEC0 仅在它缺席时替代 raw，不能刷新专用流时间戳。
      if (now - self->last_vtn_vad_ns_.load() >= 300000000LL) {
        std::lock_guard<std::mutex> lk(self->vad_mu_);
        if (self->vad_handle_) {
          self->last_aec_vad_ns_.store(now);
          VADWriteAudio(self->vad_handle_, static_cast<const char*>(data_p->data), data_p->data_size);
        }
      }
      try { cb(static_cast<const uint8_t*>(data_p->data), data_p->data_size); }
      catch (const std::exception& e) { SA_LOGE("aec audio callback threw: %s", e.what()); }
      break;
    }
    case VTN_CALLBACK_TYPE_AUDIO_REC: {
      if (!data_p->data || data_p->data_size <= 0) break;
      self->rec_seen_ns_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
      self->EmitAsrAudio(static_cast<const uint8_t*>(data_p->data),
                         static_cast<size_t>(data_p->data_size));
      if (Engine::VadFromRec()) {   // 试验：VAD 改吃这一路
        FeedAudioToVad(static_cast<const char*>(data_p->data),
                       static_cast<int>(data_p->data_size), user_data);
      }
      break;
    }
    case VTN_CALLBACK_TYPE_AUDIO_VAD:
      if (!data_p->data || data_p->data_size <= 0) break;
      self->vad_seen_ns_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
      self->EmitVadAudio(static_cast<const uint8_t*>(data_p->data),
                         static_cast<size_t>(data_p->data_size));
      if (!Engine::VadFromRec()) {  // 默认吃这一路
        FeedAudioToVad(static_cast<const char*>(data_p->data),
                       static_cast<int>(data_p->data_size), user_data);
      }
      break;
    default:
      break;
  }
  return 0;
}

}  // namespace speech_agent_audio
