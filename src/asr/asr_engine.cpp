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

#include "speech_agent/asr/asr_engine.h"
#include "speech_agent/asr/text_utils.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <utility>

namespace speech_agent_asr {
namespace {

constexpr int kFrameSamples = 320;  ///< 20ms @ 16k
constexpr int kFrameMs = 20;
// 预录、取消旧句的 finish/reset 和当前语句可同时排队。不要在常见的
// 2~3 秒短问句内就挤掉开头；保持有界（6 秒 PCM 约 192 KiB）。
constexpr size_t kMaxQueueItems = 6000 / kFrameMs;
constexpr int kWakeWindowMs = 2800;  // 允许唤醒后短暂停顿再说
constexpr int kWakeJoinMs = 1120;    // 同一段 MID：静音上下文、切点、接续确认及回调余量
constexpr int kWakeBosMs = 640;      // 独立 BOS：弥补 VAD 相对 REC 的延迟
// 引擎单帧写入比实时慢（实测约 24~26ms 处理 20ms 音频），音频喂得快时会越积越多，
// 积压会直接加在“说完→出整句”的时延上，所以这里必须有个硬上限。

void Log(const char* fmt, ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);

  auto now = std::chrono::system_clock::now();
  auto sec = std::chrono::system_clock::to_time_t(now);
  long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                 now.time_since_epoch()).count() % 1000;
  std::tm t = *std::localtime(&sec);
  std::fprintf(stderr, "[%02d:%02d:%02d.%03ld] [ASR] %s\n",
               t.tm_hour, t.tm_min, t.tm_sec, ms, msg);
}

std::string GetEnvOr(const char* name, const std::string& fallback) {
  const char* v = std::getenv(name);
  return (v != nullptr && v[0] != '\0') ? std::string(v) : fallback;
}

std::string StripTrailingSlash(std::string path) {
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  return path;
}

bool IsDir(const std::string& path) {
  struct stat st;
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool IsFile(const std::string& path) {
  struct stat st;
  return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

/** ASR 资源根是否可用：lib/libasr_sdk.so + resource/engine/asr。 */
bool UsableRoot(const std::string& root) {
  if (root.empty()) return false;
  return IsFile(root + "/lib/libasr_sdk.so") && IsDir(root + "/resource/engine/asr");
}

}  // namespace

/* ---------------------------- 资源定位 ---------------------------- */

std::string AsrEngine::ExecutableDir() {
  char buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return ".";
  buf[n] = '\0';
  std::string path(buf);
  size_t pos = path.find_last_of('/');
  return (pos == std::string::npos) ? std::string(".") : path.substr(0, pos);
}

std::string AsrEngine::ResolveResourcePath(const std::string& override_path) {
  if (!override_path.empty()) {
    std::string root = StripTrailingSlash(override_path);
    return UsableRoot(root) ? root : std::string();
  }

  std::string env = GetEnvOr("SPEECH_AGENT_ASR_RES", "");
  if (!env.empty()) {
    std::string root = StripTrailingSlash(env);
    return UsableRoot(root) ? root : std::string();
  }

  std::vector<std::string> candidates;
  candidates.push_back(ExecutableDir() + "/../asr_res");  // 本包自带的资源（可为软链）
  candidates.push_back("./asr_res");

  std::string distro = GetEnvOr("TROS_DISTRO", "");
  if (!distro.empty()) {
    candidates.push_back("/opt/tros/" + distro + "/lib/speech_agent_asr");
  }
  candidates.push_back("/opt/tros/humble/lib/speech_agent_asr");

  for (const auto& c : candidates) {
    std::string root = StripTrailingSlash(c);
    if (UsableRoot(root)) return root;
  }
  return "";
}

/* ---------------------------- 生命周期 ---------------------------- */

AsrEngine::AsrEngine(AsrConfig cfg) : cfg_(std::move(cfg)) {}

AsrEngine::~AsrEngine() { DeInit(); }

void AsrEngine::SetResultCallback(ResultCallback cb) {
  std::lock_guard<std::mutex> lock(result_mutex_);
  result_cb_ = std::move(cb);
}

int AsrEngine::Init() {
  if (inited_.load()) return 0;

  if (cfg_.resource_path.empty()) {
    cfg_.resource_path = ResolveResourcePath();
  }
  if (!UsableRoot(cfg_.resource_path)) {
    Log("ASR 资源目录不可用: '%s'（需要 lib/libasr_sdk.so 与 resource/engine/asr）",
        cfg_.resource_path.c_str());
    return -1;
  }
  Log("resource: %s", cfg_.resource_path.c_str());

  // 与官方 run.sh / ROS 的 setup_env.sh 对齐：解码器的 BLAS 走 4 线程、
  // OpenMP 单线程 + 被动等待。不设的话 BLAS 默认按 1 线程跑，慢一倍以上。
  // overwrite=0：用户自己 export 过的值优先。
  ::setenv("BLAS_NUM_THREADS", "4", 0);
  ::setenv("OMP_NUM_THREADS", "1", 0);
  ::setenv("OMP_WAIT_POLICY", "PASSIVE", 0);

  // 加载 libasr_sdk.so 并做授权（首次联网，之后用 logs/device_license）
  lib_handle_ = speech_agent_asr_init(cfg_.resource_path.c_str());
  if (lib_handle_ == nullptr) {
    Log("speech_agent_asr_init 失败（权限/授权/资源不完整）");
    return -1;
  }
  p_create_ = reinterpret_cast<sa_asr_create_t>(LOAD_SYMBOL(lib_handle_, "sa_asr_create"));
  p_write_ = reinterpret_cast<sa_asr_write_t>(LOAD_SYMBOL(lib_handle_, "sa_asr_write"));
  p_finish_ = reinterpret_cast<sa_asr_finish_t>(LOAD_SYMBOL(lib_handle_, "sa_asr_finish"));
  p_destroy_ = reinterpret_cast<sa_asr_destroy_t>(LOAD_SYMBOL(lib_handle_, "sa_asr_destroy"));
  p_reset_ = reinterpret_cast<sa_asr_reset_t>(LOAD_SYMBOL(lib_handle_, "sa_asr_reset"));
  if (p_create_ == nullptr || p_write_ == nullptr || p_finish_ == nullptr ||
      p_destroy_ == nullptr) {
    Log("加载 ASR 符号失败");
    speech_agent_asr_deinit(lib_handle_);
    lib_handle_ = nullptr;
    return -1;
  }
  if (p_reset_ != nullptr) {
    Log("SDK 支持 sa_asr_reset（会话可复用）");
  } else {
    Log("SDK 没有 sa_asr_reset：回退为每句 destroy/重建（注意新 SDK 的 create 很慢）");
  }

  /* 新版 SDK（asr v1.2.0）的 sa_asr_create 很贵（官方文档实测约 26 秒），
     官方流程就是启动时 create 一次、每句 finish+reset 复用。这里先建好，
     别等第一句话现场等 create；handle_ 之后只由 worker 线程使用。 */
  if (cfg_.reuse_session && p_reset_ != nullptr && handle_ == nullptr) {
    const auto t0 = std::chrono::steady_clock::now();
    if (p_create_(&handle_, &AsrEngine::ResultThunk, this) != 0 || handle_ == nullptr) {
      handle_ = nullptr;
      const long ms = static_cast<long>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t0).count());
      Log("预创建识别会话失败（%ld ms），第一句时再重试", ms);
    } else {
      sessions_.fetch_add(1);
      const long ms = static_cast<long>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t0).count());
      Log("识别会话预创建完成（create=%ld ms；之后每句 finish+reset 复用）", ms);
    }
  } else if (cfg_.reuse_session) {
    Log("会话复用已请求，但 SDK 缺 sa_asr_reset，按旧模式每句重建");
  }

  quit_.store(false);
  worker_ = std::thread(&AsrEngine::WorkerLoop, this);

  inited_.store(true);
  Log("初始化完成（%s，最短 %dms，最长 %dms）",
      vad_endpoint_.load() ? "VAD BOS/SPEECH_FINISH" : "能量断句", cfg_.min_speech_ms, cfg_.max_speech_ms);
  return 0;
}

void AsrEngine::DeInit() {
  if (!inited_.load()) {
    if (lib_handle_ != nullptr) {
      speech_agent_asr_deinit(lib_handle_);
      lib_handle_ = nullptr;
    }
    return;
  }
  quit_.store(true);
  {
    std::lock_guard<std::mutex> lk(queue_mutex_);
    // 不丢队列：工作线程会先把剩下的音频和 kEnd 处理完，再看到 kQuit 退出
    queue_.push_back(Command{CmdType::kQuit, {}});
  }
  queue_cv_.notify_all();
  if (worker_.joinable()) worker_.join();
  inited_.store(false);

  if (lib_handle_ != nullptr) {
    speech_agent_asr_deinit(lib_handle_);
    lib_handle_ = nullptr;
  }
  Log("已释放");
}

/* ---------------------------- 音频入口 ---------------------------- */

void AsrEngine::FeedAudio(const uint8_t* data, size_t bytes) {
  if (!inited_.load() || data == nullptr || bytes < sizeof(int16_t)) return;
  std::lock_guard<std::mutex> lock(feed_mutex_);

  const size_t samples = bytes / sizeof(int16_t);
  const int16_t* src = reinterpret_cast<const int16_t*>(data);
  if (input_gain_on_.load() && input_gain_ > 1.0001) {
    /* 现场实测：麦阵电平偏低（安静房间底噪 -57 dB，人声只有 -48 dB），
       直接喂给识别只剩 5~6 个有效比特，模型识别不出来。这里在送进识别前
       把信号抬起来（不动采集链路、不动网页电平），过载用硬限幅兜住。 */
    gain_buf_.resize(samples);
    const double g = input_gain_;
    for (size_t i = 0; i < samples; ++i) {
      double v = static_cast<double>(src[i]) * g;
      if (v > 32767.0) v = 32767.0;
      if (v < -32768.0) v = -32768.0;
      gain_buf_[i] = static_cast<int16_t>(v);
    }
    src = gain_buf_.data();
  }
  pending_.insert(pending_.end(), src, src + samples);

  size_t offset = 0;
  while (pending_.size() - offset >= static_cast<size_t>(kFrameSamples)) {
    ProcessFrame(pending_.data() + offset, kFrameSamples);
    offset += kFrameSamples;
  }
  if (offset > 0) {
    pending_.erase(pending_.begin(), pending_.begin() + static_cast<long>(offset));
  }
}

void AsrEngine::ProcessFrame(const int16_t* frame, size_t count) {
  double sum = 0.0;
  for (size_t i = 0; i < count; ++i) {
    double v = static_cast<double>(frame[i]) / 32768.0;
    sum += v * v;
  }
  const double rms = std::sqrt(sum / static_cast<double>(count));
  const double db = 20.0 * std::log10(rms + 1e-9);

  // VAD 模式下仅为网页电平表保留底噪统计，不参与起止判断。
  db_hist_.push_back(db);
  while (db_hist_.size() > 500) db_hist_.pop_front();   // 10 s

  const size_t warmup = floor_valid_ ? 10 : 15;  // 首次 300ms 建底噪（配合 300ms 回溯）
  if (db_hist_.size() >= warmup) {
    std::vector<double> tmp(db_hist_.begin(), db_hist_.end());
    const size_t idx = tmp.size() / 5;
    std::nth_element(tmp.begin(), tmp.begin() + static_cast<long>(idx), tmp.end());
    const double p20 = tmp[idx];
    if (!floor_valid_) {
      noise_floor_db_ = p20;
    } else {
      double step = 0.1 * (p20 - noise_floor_db_);
      if (step > 0.05) step = 0.05;    // 上升最多 ~2.5 dB/s，人声抬不动底噪
      if (step < -0.5) step = -0.5;    // 下降可以快
      noise_floor_db_ += step;
    }
    noise_floor_db_ = std::max(-90.0, std::min(-20.0, noise_floor_db_));
    floor_valid_ = true;
  }
  const bool vad_ready = floor_valid_ && db_hist_.size() >= warmup;
  last_db_.store(db);
  floor_db_.store(noise_floor_db_);
  vad_ready_.store(vad_ready);
  // 事件模式不依赖 REC 的能量或底噪，不再做第二次开口判断。
  if (vad_endpoint_.load()) {
    if (vad_state_ == VadState::kIdle) {
      const int keep_ms = wake_preroll_ms_ > kWakeWindowMs - kWakeJoinMs ? kWakeJoinMs
                          : wake_preroll_ms_ > 0 ? kWakeBosMs : 0;
      const int frames = std::max(keep_ms, cfg_.preroll_ms) / kFrameMs;
      if (wake_preroll_ms_ > 0) wake_preroll_ms_ -= kFrameMs;
      if (frames) {
        preroll_.emplace_back(frame, frame + count);
        while (preroll_.size() > static_cast<size_t>(frames)) preroll_.pop_front();
      }
    } else {
      PushAudio(frame, count);
      speech_ms_ += kFrameMs;
      if (speech_ms_ >= cfg_.max_speech_ms) EndUtterance(true);
    }
    return;
  }
  // 只用 abs_min_db 这一道绝对门限（默认 -55 dB）。原来还写死了 -50 dB，
  // VTN 降噪/AEC 后的识别音频常常比原始麦克风低十几 dB，会被这道写死的门限挡死：
  // 页面 VAD 亮、ASR 却一个结果都没有。
  // 双门限：起句用 slider 设的门限（够响才认为开口，防噪声），已经进入一句话之后
  // 改用更低的“保持门限”，否则句中的弱音（字头字尾、换气）会被判成静音，
  // 200ms 一到就把一句话切断（实测“给我推荐一下北京的景点”被切成 0.7s 的碎片）。
  const double gate_on_db = noise_floor_db_ + threshold_db_rt_.load();
  const double hold_extra = std::max(3.0, threshold_db_rt_.load() * 0.4);
  const double gate_hold_db = noise_floor_db_ + hold_extra;
  const bool in_body = (vad_state_ != VadState::kIdle);
  const bool voiced = vad_ready &&
                      db > (in_body ? gate_hold_db : gate_on_db) &&
                      db > cfg_.abs_min_db;

  // 数字全 0 说明采集链路没在出数据（麦克风/编解码器/混音器），
  // 不是“安静”，这时候等多久都不会有识别结果，给一条明确提示。
  if (db < -90.0) {
    zero_run_ms_ += kFrameMs;
    if (zero_run_ms_ >= 2000 && !zero_warned_) {
      zero_warned_ = true;
      Log("警告：采到的音频连续 2 秒全为 0（不是安静，是没有数据）。"
          "检查麦克风阵列/编解码器，或用 `arecord -D plughw:0,1 -f S16_LE -r 16000 "
          "-c 8 -d 2 /tmp/mic.wav` 确认；必要时重启板子复位 ES7210。");
    }
  } else {
    zero_run_ms_ = 0;
  }

  if (cooldown_ms_ > 0) cooldown_ms_ -= kFrameMs;

  if (vad_state_ == VadState::kIdle) {
    preroll_.push_back(std::vector<int16_t>(frame, frame + count));
    const size_t max_frames =
        static_cast<size_t>(std::max(1, cfg_.preroll_ms / kFrameMs));
    while (preroll_.size() > max_frames) preroll_.pop_front();

    voiced_run_ = voiced ? voiced_run_ + 1 : 0;
    // 连续 5 帧（100ms）有声才算开口，避免单帧毛刺/键盘声触发
    if (cooldown_ms_ <= 0 && voiced_run_ >= 5) {
      StartUtterance();
    }
  } else {
    PushAudio(frame, count);
    speech_ms_ += kFrameMs;
    // 句内“够响”统计：用来区分“真的有人说话”和“噪声把句子拖长”。
    // strong_ms_：整句里超过起句门限的累计时长；no_strong_ms_：距离上一次够响多久。
    if (db > gate_on_db) {
      strong_ms_ += kFrameMs;
      no_strong_ms_ = 0;
    } else {
      no_strong_ms_ += kFrameMs;
    }
    // 尾音判停要抗“孤立噪点”：噪声里每隔几十毫秒冒一帧过门限的杂音，
    // 以前会立刻把静音计数清零，导致一句话收不住（实测两字的话能拖到 4 秒）。
    // 现在只有连续 3 帧（60ms）真有声才算“还在说”，单帧毛刺直接忽略。
    if (voiced) {
      if (++voiced_run_body_ >= 3) silent_run_ms_ = 0;
    } else {
      voiced_run_body_ = 0;
      silent_run_ms_ += kFrameMs;
    }
    // 句子拖很长时逐秒记电平：能看出是“人一直在说”还是“噪声把能量 VAD 拖住了”
    if (speech_ms_ >= 4000 && speech_ms_ % 2000 == 0) {
      Log("长句 %d ms：当前 %.0f dB / 底噪 %.0f dB / 门限 +%.1f dB",
          speech_ms_, db, noise_floor_db_, threshold_db_rt_.load());
    }
    const int pause_ms = silence_ms_rt_.load();
    bool close = false;
    if (no_strong_ms_ >= 1200) {
      // 直播时噪声一直压在“保持门限”以上，句尾会被噪声吊住（实测吊到 10 秒上限），
      // 但连续 1.2 秒都没有任何一帧够得上“起句门限”，说明人已经停了，兜底收句。
      Log("voice end (1.2s 没有超过起句门限)");
      close = true;
    } else if (silent_run_ms_ >= pause_ms) {
      // 离线 WAV 或 --energy-endpoint：按连续静音收句。
      close = true;
    }
    if (close) {
      EndUtterance(false);
    } else if (speech_ms_ >= cfg_.max_speech_ms) {
      EndUtterance(true);
    }
  }
}

void AsrEngine::StartUtterance() {
  wake_preroll_ms_ = 0;
  vad_state_ = VadState::kSpeech;
  voiced_run_body_ = 0;
  in_speech_.store(true);
  silent_run_ms_ = 0;
  speech_ms_ = 0;
  strong_ms_ = 0;
  no_strong_ms_ = 0;
  voiced_run_ = 0;
  Log("voice begin");

  utter_seq_ = ++seq_counter_;
  PushCommand(CmdType::kStart, utter_seq_);
  for (const auto& f : preroll_) {
    PushAudio(f.data(), f.size());
    speech_ms_ += kFrameMs;
  }
  preroll_.clear();
}

void AsrEngine::EndUtterance(bool forced) {
  vad_state_ = VadState::kIdle;
  voiced_run_body_ = 0;
  in_speech_.store(false);
  /* 收句后的冷却：同一段话音的尾巴别再立刻起一句。实测 250 ms 不够——一句话
     说完 280 ms 后尾音就能把 VAD 重新顶开，于是同一段音频被识别两次、同一个
     问题回答两遍（日志里表现为 voice end 之后紧跟一个 voice begin）。 */
  cooldown_ms_ = 250;
  /* 上一句的预录也不能留给下一句：那是已经送去识别的音频，再当句首补喂一次
     等于把半句话重说。 */
  preroll_.clear();
  voiced_run_ = 0;
  silent_run_ms_ = 0;
  // 不清 db_hist_：底噪是 10 秒窗口的统计，清空会让稳态噪声每句都“重新变响”

  if (!forced && speech_ms_ < cfg_.min_speech_ms) {
    Log("voice too short (%dms), discarded", speech_ms_);
    PushCommand(CmdType::kAbort);
  } else {
    Log("voice end (%dms%s)", speech_ms_, forced ? ", max length" : "");
    // 这里才是“用户说完”的时刻（自然停顿/超长强制都由它收口），
    // 记下来等识别结果回来算耗时，网页气泡里显示“识别 X.Xs”。
    const long long now_ns = static_cast<long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    finish_ns_.store(now_ns);
    last_speech_ms_ = speech_ms_;
    last_strong_ms_ = strong_ms_;
    {
      std::lock_guard<std::mutex> lk(marks_mu_);
      FinishMark m;
      m.ns = now_ns;
      m.speech_ms = speech_ms_;
      marks_[utter_seq_] = m;                 // 这句的“说完”时刻，等 final 回来认领
      while (marks_.size() > 8) marks_.erase(marks_.begin());  // 兜底，别无限长
    }
    PushCommand(CmdType::kEnd, utter_seq_);
  }
  speech_ms_ = 0;
}

void AsrEngine::OnVadBegin() {
  std::lock_guard<std::mutex> lock(feed_mutex_);
  if (!inited_.load() || !vad_endpoint_.load() || vad_state_ != VadState::kIdle) return;
  Log("VAD BOS: preroll %zu ms", preroll_.size() * static_cast<size_t>(kFrameMs));
  StartUtterance();
}

void AsrEngine::OnVadEnd() {
  std::lock_guard<std::mutex> lock(feed_mutex_);
  // 唤醒词的迟到 FINISH 不应清掉切段后已经到达的问题句首。
  // 空闲时保留有限预录；真实 BOS 或等待期满后回到普通预录。
  if (!vad_endpoint_.load()) return;
  if (vad_state_ != VadState::kSpeech) {
    // 唤醒段先收口：REC 已领先 VAD，尾部可能含下一句开头，不能清空。
    // 只留接近 FINISH 的 320ms，避免唤醒词边界进入第二次 BOS。
    if (wake_preroll_ms_ > 0) {
      while (preroll_.size() > 320u / kFrameMs) preroll_.pop_front();
      wake_preroll_ms_ = std::min(wake_preroll_ms_, kWakeWindowMs - kWakeJoinMs);
    }
    return;
  }
  // 不让不足 20ms 的尾帧混入下一句。
  if (!pending_.empty()) {
    PushAudio(pending_.data(), pending_.size());
    pending_.clear();
  }
  Log("voice end (VAD SPEECH_FINISH)");
  EndUtterance(false);
}

void AsrEngine::ClearVadInput() {
  std::lock_guard<std::mutex> lock(feed_mutex_);
  pending_.clear();
  preroll_.clear();
  if (vad_state_ == VadState::kSpeech) {
    vad_state_ = VadState::kIdle;
    in_speech_.store(false);
    speech_ms_ = 0;
    PushCommand(CmdType::kAbort);
  }
}

void AsrEngine::Finish() {
  std::lock_guard<std::mutex> lock(feed_mutex_);
  if (vad_state_ == VadState::kSpeech) {
    EndUtterance(false);  // 当作正常断句：太短就丢弃，不硬灌给引擎
  }
}

void AsrEngine::Abort() {
  std::lock_guard<std::mutex> lock(feed_mutex_);
  wake_preroll_ms_ = 0;
  vad_state_ = VadState::kIdle;
  in_speech_.store(false);
  pending_.clear();
  preroll_.clear();
  voiced_run_ = 0;
  silent_run_ms_ = 0;
  speech_ms_ = 0;
  cooldown_ms_ = 0;
  db_hist_.clear();
  finish_ns_.store(0);
  PushCommand(CmdType::kAbort);
}

void AsrEngine::CancelForWake() {
  std::lock_guard<std::mutex> delivery(delivery_mu_);
  if (!inited_.load()) return;
  {
    std::lock_guard<std::mutex> feed(feed_mutex_);
    wake_cut_seq_ = seq_counter_;
    discard_results_.store(true);
  }
  // 只投递 Abort；SDK finish/reset 仍由 worker 顺序执行。
  ResetAll();
  std::lock_guard<std::mutex> feed(feed_mutex_);
  wake_preroll_ms_ = vad_endpoint_.load() ? kWakeWindowMs : 0;
}

void AsrEngine::ResetAll() {
  /* 先清队列：这里排着的是“已经喂进来、还没写进引擎”的音频，通常就是上一句的尾巴。
     不清掉的话，kAbort 之后它们还会被写进新会话，回复一结束就冒出一条旧话。 */
  {
    std::lock_guard<std::mutex> lk(queue_mutex_);
    if (quit_.load()) return;
    queue_.clear();
  }
  Abort();   // 状态机回 Idle + kAbort 复位（新 SDK，保留复用）/销毁（旧 SDK）会话
  {
    std::lock_guard<std::mutex> lk(text_mutex_);
    utterance_text_.clear();   // 已累积的分段结果也作废，别当成下一句的句首
  }
}

/* ---------------------------- 队列 / 工作线程 ---------------------------- */

void AsrEngine::PushCommand(CmdType type, uint64_t seq) {
  {
    std::lock_guard<std::mutex> lk(queue_mutex_);
    if (queue_.size() >= kMaxQueueItems) {
      // 丢最老的一条音频，别把控制命令挤掉
      for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->type == CmdType::kAudio) {
          queue_.erase(it);
          break;
        }
      }
    }
    Command c;
    c.type = type;
    c.seq = seq;
    queue_.push_back(std::move(c));
  }
  queue_cv_.notify_one();
}

void AsrEngine::PushAudio(const int16_t* samples, size_t count) {
  if (samples == nullptr || count == 0) return;
  std::vector<uint8_t> bytes(count * sizeof(int16_t));
  std::memcpy(bytes.data(), samples, bytes.size());
  {
    std::lock_guard<std::mutex> lk(queue_mutex_);
    if (queue_.size() >= kMaxQueueItems) {
      for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->type == CmdType::kAudio) {
          queue_.erase(it);
          ++dropped_frames_;
          break;
        }
      }
    }
    Command c;
    c.type = CmdType::kAudio;
    c.data = std::move(bytes);
    queue_.push_back(std::move(c));
  }
  queue_cv_.notify_one();

  // 丢了音频要能看见（限流：最多 5 秒一条）
  if (dropped_frames_ > 0) {
    const long long now_ns = static_cast<long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    if (now_ns - last_drop_log_ns_ > 5000000000LL) {
      last_drop_log_ns_ = now_ns;
      Log("识别排队积压，丢弃了 %llu 帧（约 %llu ms）最老音频，避免时延继续拉长",
          static_cast<unsigned long long>(dropped_frames_),
          static_cast<unsigned long long>(dropped_frames_ * kFrameMs));
      dropped_frames_ = 0;
    }
  }
}

namespace {
/** 当前线程/进程累计 CPU 毫秒数。 */
long ThreadCpuMs() {
  struct timespec ts {};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return static_cast<long>(ts.tv_sec) * 1000L + ts.tv_nsec / 1000000L;
}

long ProcCpuMs() {
  struct timespec ts {};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
  return static_cast<long>(ts.tv_sec) * 1000L + ts.tv_nsec / 1000000L;
}

/** 从 t0 到现在过了多少毫秒（性能打点用）。 */
long MsSince(std::chrono::steady_clock::time_point t0) {
  return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count());
}
}  // namespace

void AsrEngine::WorkerLoop() {
  uint64_t write_errors = 0;

  for (;;) {
    Command cmd;
    {
      std::unique_lock<std::mutex> lk(queue_mutex_);
      queue_cv_.wait(lk, [this] { return !queue_.empty(); });
      cmd = std::move(queue_.front());
      queue_.pop_front();
    }

    switch (cmd.type) {
      case CmdType::kQuit:
        if (handle_ != nullptr) {
          // reset 之后的空闲会话不用再 finish（官方“孤立 EOS 不触发 finish”同理）
          if (session_dirty_) p_finish_(handle_);
          p_destroy_(handle_);
          handle_ = nullptr;
          session_dirty_ = false;
        }
        return;

      case CmdType::kStart:
        active_seq_ = cmd.seq;
        discard_results_.store(false);   // 新的一句开始，恢复正常上报
        if (handle_ != nullptr && !cfg_.reuse_session) {  // 上一句还没收干净
          if (session_dirty_) p_finish_(handle_);
          p_destroy_(handle_);
          handle_ = nullptr;
          session_dirty_ = false;
        }
        {
          std::lock_guard<std::mutex> lk(final_mutex_);
          final_seen_ = false;
        }
        {
          std::lock_guard<std::mutex> lk(text_mutex_);
          utterance_text_.clear();
        }
        written_bytes_ = 0;
        write_wall_ms_ = 0;
        session_dirty_ = false;
        prof_start_ns_ = static_cast<long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        cpu_t0_ = ThreadCpuMs();
        cpu_p0_ = ProcCpuMs();
        if (handle_ == nullptr) {
          const auto t0 = std::chrono::steady_clock::now();
          if (p_create_(&handle_, &AsrEngine::ResultThunk, this) != 0 || handle_ == nullptr) {
            Log("sa_asr_create 失败");
            handle_ = nullptr;
          } else {
            sessions_.fetch_add(1);
            if (profile_.load()) Log("profile: create=%ldms", MsSince(t0));
          }
        }
        break;

      case CmdType::kAudio:
        if (handle_ != nullptr) {
          session_dirty_ = true;
          const auto t0 = std::chrono::steady_clock::now();
          int ret = p_write_(handle_, cmd.data.data(), cmd.data.size());
          if (profile_.load()) {
            written_bytes_ += cmd.data.size();
            write_wall_ms_ += MsSince(t0);
          }
          if (ret == 0) {
            write_errors = 0;
          } else {
            if (write_errors % 50 == 0) {
              Log("sa_asr_write 返回 %d", ret);
            }
            // 会话坏了（引擎报错的典型症状：一直 -6，这一句永远没有结果）。
            // 连错够多就把会话丢掉，下一句 kStart 会重新建一个，不必等整个进程重启。
            if (++write_errors >= 30) {
              Log("识别会话连续报错 %d 次，丢弃该会话（下一句重建）", write_errors);
              p_finish_(handle_);
              p_destroy_(handle_);
              handle_ = nullptr;
              session_dirty_ = false;
              write_errors = 0;
            }
          }
        }
        break;

      case CmdType::kEnd:
        dequeued_ns_.store(static_cast<long long>(
            std::chrono::steady_clock::now().time_since_epoch().count()));
        if (handle_ != nullptr) {
          // 每毫秒 16k/16bit 单声道 = 32 字节
          const size_t audio_ms = written_bytes_ / 32;
          const auto t_finish = std::chrono::steady_clock::now();
          p_finish_(handle_);
          const long finish_ms = MsSince(t_finish);

          // 注意：实测 live 输入下引擎经常根本不给 final（只给分段 partial），
          // 所以这里只做很短的一段“礼貌等待”，拿到就用，拿不到立刻把
          // 已累积的分段结果当整句交出去——不能为了等 final 把延迟拖到秒级。
          const auto t_wait = std::chrono::steady_clock::now();
          bool got_final = false;
          {
            std::unique_lock<std::mutex> lk(final_mutex_);
            got_final = final_cv_.wait_for(
                lk, std::chrono::milliseconds(cfg_.final_timeout_ms),
                [this] { return final_seen_; });
          }
          const long wait_ms = MsSince(t_wait);
          // 本句已经定稿（拿到 final 或即将用分段兜底）：之后到下一句 kStart 之前
          // SDK 再吐出的迟到结果一律拦掉，避免同一句被回答两遍。
          discard_results_.store(true);

          /* 收尾：新 SDK 用 sa_asr_reset 清状态复用句柄（create 太贵），
             老 SDK/没有 reset 符号时退回 destroy。reset 失败也退回 destroy。 */
          const auto t_cleanup = std::chrono::steady_clock::now();
          bool reset_ok = false;
          if (cfg_.reuse_session && p_reset_ != nullptr) {
            const int rr = p_reset_(handle_);
            if (rr == 0) {
              reset_ok = true;
            } else {
              Log("sa_asr_reset 返回 %d，销毁会话（下一句重建）", rr);
              p_destroy_(handle_);
              handle_ = nullptr;
            }
          } else {
            p_destroy_(handle_);
            handle_ = nullptr;
          }
          session_dirty_ = false;
          if (profile_.load() && audio_ms > 0) {
            const long cpu_t = ThreadCpuMs() - cpu_t0_;
            const long cpu_p = ProcCpuMs() - cpu_p0_;
            Log("profile: audio=%zums finish=%ldms final=%ldms(%s) %s=%ldms write=%.1fms "
                "cpu=%ldms(thread)/%ldms(proc) 平均并行 %.2fx",
                audio_ms, finish_ms, wait_ms, got_final ? "ok" : "timeout",
                reset_ok ? "reset" : "destroy", MsSince(t_cleanup),
                static_cast<double>(write_wall_ms_),
                cpu_t, cpu_p,
                static_cast<double>(cpu_p) / static_cast<double>(audio_ms));
          }
          // 引擎没给 final（超时）就把已有的分段结果当整句交给上层，别把话丢了
          if (!got_final) FlushPendingFinal();
        }
        break;

      case CmdType::kAbort:
        // 丢弃当前句：到下一句 kStart 之前，SDK 吐出的结果一律拦掉
        discard_results_.store(true);
        if (handle_ != nullptr && session_dirty_) {
          if (cfg_.reuse_session && p_reset_ != nullptr) {
            // 句子已经喂了一半（太短/被打断）：按正常收尾顺序 finish 冲刷，再 reset
            // 复用会话；finish 触发的结果由 discard_results_ 拦住。
            Log("丢弃当前句：finish+reset（保留会话）");
            p_finish_(handle_);
            const int rr = p_reset_(handle_);
            if (rr != 0) {
              Log("sa_asr_reset 返回 %d，销毁会话（下一句重建）", rr);
              p_destroy_(handle_);
              handle_ = nullptr;
            }
          } else {
            // 旧 SDK / 不支持 reset：保持原来的销毁行为
            p_destroy_(handle_);
            handle_ = nullptr;
          }
          session_dirty_ = false;
        }
        {
          std::lock_guard<std::mutex> lk(final_mutex_);
          final_seen_ = false;
        }
        {
          std::lock_guard<std::mutex> lk(text_mutex_);
          utterance_text_.clear();
        }
        break;
    }
  }
}

void AsrEngine::MarkFinalTiming() {
  // 关键：一句的 final 可能比“下一句开口”还晚到（引擎 finish 是阻塞的，麦克风不停）。
  // 所以不能拿“最后一次说完”的时间当起点，要按序号认领自己那句。
  FinishMark mark;
  {
    std::lock_guard<std::mutex> lk(marks_mu_);
    auto it = marks_.find(active_seq_);
    if (it == marks_.end()) return;      // 认不出来就别报数
    mark = it->second;
    marks_.erase(it);
  }
  finish_ns_.store(0);
  const long long tq = dequeued_ns_.exchange(0);
  const long long t0 = mark.ns;
  const long long now =
      static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count());
  const long total = static_cast<long>((now - t0) / 1000000LL);
  // 串句/异常（负数或离谱的小值）就不向上报，宁可网页不显示
  if (total < 100 || total > 60000) {
    last_final_ms_.store(-1);
    Log("整句耗时异常 %ld ms（final 晚到、和下一句串了），本次不报数", total);
    return;
  }
  last_final_ms_.store(total);
  // 拆一下时间花在哪：说是“说完”到 worker 拿到 kEnd 之前排队了多久，
  // 之后才是引擎 finish + 解码。第一句/长句子排队会明显更久。
  if (tq != 0) {
    Log("整句耗时 %ld ms = 排队 %ld ms（音频积压）+ 引擎 %ld ms（语音 %d ms）", total,
        static_cast<long>((tq - t0) / 1000000LL),
        static_cast<long>((now - tq) / 1000000LL), mark.speech_ms);
  }
}

void AsrEngine::FlushPendingFinal() {
  std::string text;
  {
    std::lock_guard<std::mutex> lk(text_mutex_);
    text.swap(utterance_text_);
  }
  if (text.empty()) return;
  // 撞到 max_speech 上限、引擎又没给 final：几乎都是噪声被当成人声，分段结果拼起来
  // 就是乱码（实测：只说了一句「你好」，拼出 19 个字的胡话）。宁可不回，也别回垃圾。
  if (!vad_endpoint_.load() && last_speech_ms_ >= cfg_.max_speech_ms && last_strong_ms_ < 400) {
    Log("超长句（%d ms，其中够响只有 %d ms）且无 final，丢弃疑似噪声结果：%s",
        last_speech_ms_, last_strong_ms_, text.c_str());
    return;
  }
  MarkFinalTiming();
  Log("引擎未给 final，用分段结果作为整句（%.0f dB 底噪）", noise_floor_db_);
  ResultCallback cb;
  {
    std::lock_guard<std::mutex> lk(result_mutex_);
    cb = result_cb_;
  }
  std::lock_guard<std::mutex> delivery(delivery_mu_);
  if (cb && active_seq_.load() > wake_cut_seq_) {
    try {
      cb(text, true);
    } catch (const std::exception& e) {
      Log("结果回调抛异常: %s", e.what());
    }
  }
}

void AsrEngine::ResultThunk(const char* text, int is_final, void* user_data) {  AsrEngine* self = static_cast<AsrEngine*>(user_data);
  if (self == nullptr) return;
  self->HandleResult(text != nullptr ? std::string(text) : std::string(), is_final != 0);
}

namespace {

/** UTF-8 字符起始字节判断。 */
bool IsUtf8Lead(unsigned char c) { return (c & 0xC0) != 0x80; }

/**
 * A 的后缀与 B 的前缀在“字符”层面的最大重叠长度（最多 cap 个字符）。
 * 用于区分“修订”和“新的一段”：修订通常会把上一个片段的结尾再带一遍。
 */
size_t SuffixPrefixOverlapChars(const std::string& a, const std::string& b,
                               size_t cap = 12) {
  size_t best = 0;
  size_t pos = a.size();
  for (size_t k = 1; k <= cap && pos > 0; ++k) {
    size_t p = pos;
    do {
      --p;
    } while (p > 0 && !IsUtf8Lead(static_cast<unsigned char>(a[p])));
    const size_t n = a.size() - p;
    if (b.size() >= n && b.compare(0, n, a, p, n) == 0) {
      best = k;
      pos = p;
    } else {
      break;
    }
  }
  return best;
}

}  // namespace

void AsrEngine::HandleResult(const std::string& raw_text, bool is_final) {
  // 当前句已被丢弃（太短/命令词/打断/会话收尾）：finish/reset 过程中的结果
  // 一律不上报，直到下一句 kStart 才恢复。
  const auto seq = active_seq_.load();
  if (discard_results_.load()) return;
  std::lock_guard<std::mutex> delivery(delivery_mu_);
  if (seq <= wake_cut_seq_ || seq != active_seq_.load() || discard_results_.load()) return;
  const std::string text = NormalizeUtf8(raw_text);
  if (profile_.load()) {
    // 打点：SDK 每次回调给的原始片段（判断“分隔符/串句”问题就看这行）
    Log("segment(%s, %zuB): %s", is_final ? "F" : "P", raw_text.size(), text.c_str());
  }
  if (profile_.load() && prof_start_ns_ != 0) {
    const long long now_ns =
        static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count());
    Log("profile: %s @%lldms（自开口）", is_final ? "final" : "partial",
        (now_ns - prof_start_ns_) / 1000000LL);
  }
  if (is_final) {
    {
      std::lock_guard<std::mutex> lk(final_mutex_);
      final_seen_ = true;
    }
    final_cv_.notify_all();
    MarkFinalTiming();  // 识别耗时 = 说完 → 拿到整句（网页气泡里显示这个数）
  }

  // 老 SDK 的回调有三种形态，都要兜住（新 SDK 上面已单独处理：final 一定是整句全文）：
  //   1) 增量：只给新的一小段（相邻语音段，直接追加）；
  //   2) 累积：给的“到目前为止的全文”（会把前面的内容重复一遍，必须整体替换）；
  //   3) 修订：给一版改过的文本（和已有内容有字符级重叠，用新的替换）。
  // final 有时只是“最后一段”，所以不能无脑覆盖，要按包含/重叠关系判断。
  std::string full;
  {
    std::lock_guard<std::mutex> lk(text_mutex_);
    if (is_final && p_reset_ != nullptr) {
      /* 新 SDK（asr v1.2.0 / tros_1.3.0，带 sa_asr_reset）：partial 是逐字增量，
         final 是整句全文。直接用它替换 partial 的拼接结果——否则 partial 漏字/
         改动时（实测“今天气…”+ final“今天天气…”）会把同一句拼两遍。 */
      if (!text.empty()) utterance_text_ = text;
    } else if (!text.empty()) {
      if (utterance_text_.empty()) {
        utterance_text_ = text;
      } else if (text.compare(0, utterance_text_.size(), utterance_text_) == 0) {
        utterance_text_ = text;                       // 前缀相同（累积/修订）：用新的
      } else if (utterance_text_.find(text) != std::string::npos) {
        // 已经包含这段（final 只是其中一部分）：忽略，别重复
      } else {
        const size_t overlap = SuffixPrefixOverlapChars(utterance_text_, text);
        if (overlap >= 2) {
          utterance_text_ = text;                     // 有 2 个以上字符重叠：按修订处理
        } else {
          const char last = utterance_text_.back();
          const char first = text.front();
          const bool ascii_word = ((last >= '0' && last <= '9') ||
                                   (last >= 'a' && last <= 'z') ||
                                   (last >= 'A' && last <= 'Z')) &&
                                  ((first >= '0' && first <= '9') ||
                                   (first >= 'a' && first <= 'z') ||
                                   (first >= 'A' && first <= 'Z'));
          if (ascii_word) utterance_text_ += ' ';
          utterance_text_ += text;                    // 增量：追加
        }
      }
    }
    full = utterance_text_;
  }

  ResultCallback cb;
  {
    std::lock_guard<std::mutex> lk(result_mutex_);
    cb = result_cb_;
  }
  if (cb) {
    try {
      cb(full, is_final);
    } catch (const std::exception& e) {
      Log("结果回调抛异常: %s", e.what());
    }
  }

  if (is_final) {
    std::lock_guard<std::mutex> lk(text_mutex_);
    utterance_text_.clear();
  }
}

}  // namespace speech_agent_asr
