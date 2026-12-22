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

#include "speech_agent/tts/tts_engine.h"

#include "speech_agent/sdk/bootstrap.h"

#include <dirent.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <sstream>

namespace speech_agent_tts {
namespace {

constexpr size_t kMaxTextChars = 2000;

bool PathExists(const std::string& p, bool want_dir) {
  struct stat st {};
  if (::stat(p.c_str(), &st) != 0) return false;
  if (want_dir) return S_ISDIR(st.st_mode);
  return S_ISREG(st.st_mode);
}

std::string ExecutableDir() {
  char buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return std::string();
  buf[n] = '\0';
  std::string path(buf);
  size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string Join(const std::vector<std::string>& parts, size_t from) {
  std::string out;
  for (size_t i = from; i < parts.size(); ++i) {
    if (!out.empty()) out += "_";
    out += parts[i];
  }
  return out;
}

std::vector<std::string> Split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == sep) {
      out.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  out.push_back(cur);
  return out;
}

std::string Trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return std::string();
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

/** 从 .dat/.irf 文件名解析 vcn：<hash>_<ver>_<platform>_<name...> */
std::string VoiceNameFromStem(const std::string& stem) {
  auto parts = Split(stem, '_');
  if (parts.size() < 4) return std::string();
  return Join(parts, 2);
}

/** 引擎里的 *.so 是运行时 dlopen 的，需要先把 OpenMP 与 libaikit 提升到全局，
 *  否则 aee.so 里的 omp_* 符号、libaikitwrapper.so 的 NEEDED libaikit.so 会解析失败。 */
void PreloadEngineLibs(const std::string& res) {
  const char* gomp[] = {
      "/usr/lib/aarch64-linux-gnu/libgomp.so.1",
      "/usr/lib/aarch64-linux-gnu/libgomp.so",
      "/usr/lib/gcc/aarch64-linux-gnu/11/libgomp.so",
  };
  for (const char* p : gomp) {
    if (::dlopen(p, RTLD_NOW | RTLD_GLOBAL) != nullptr) break;
  }
  const std::string aikit = res + "/resource/engine/tts/libaikit.so";
  ::dlopen(aikit.c_str(), RTLD_NOW | RTLD_GLOBAL);
  const std::string wrapper = res + "/resource/engine/tts/libaikitwrapper.so";
  ::dlopen(wrapper.c_str(), RTLD_NOW | RTLD_GLOBAL);
}

/** 把 16k/mono/S16 采样写成 wav。 */
int WriteWav(const std::string& path, const std::vector<int16_t>& pcm,
             uint32_t rate) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return -errno;
  const uint32_t data_bytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
  const uint32_t riff = 36 + data_bytes;
  const uint32_t fmt_size = 16;
  const uint16_t fmt = 1, ch = 1, align = 2, bits = 16;
  const uint32_t byte_rate = rate * 2;
  bool ok = true;
  ok = ok && std::fwrite("RIFF", 1, 4, f) == 4;
  ok = ok && std::fwrite(&riff, 4, 1, f) == 1;
  ok = ok && std::fwrite("WAVEfmt ", 1, 8, f) == 8;
  ok = ok && std::fwrite(&fmt_size, 4, 1, f) == 1;
  ok = ok && std::fwrite(&fmt, 2, 1, f) == 1;
  ok = ok && std::fwrite(&ch, 2, 1, f) == 1;
  ok = ok && std::fwrite(&rate, 4, 1, f) == 1;
  ok = ok && std::fwrite(&byte_rate, 4, 1, f) == 1;
  ok = ok && std::fwrite(&align, 2, 1, f) == 1;
  ok = ok && std::fwrite(&bits, 2, 1, f) == 1;
  ok = ok && std::fwrite("data", 1, 4, f) == 4;
  ok = ok && std::fwrite(&data_bytes, 4, 1, f) == 1;
  if (!pcm.empty()) {
    ok = ok && std::fwrite(pcm.data(), 2, pcm.size(), f) == pcm.size();
  }
  std::fclose(f);
  return ok ? 0 : -EIO;
}

}  // namespace

TtsEngine::TtsEngine(Config cfg) : cfg_(std::move(cfg)) {}

TtsEngine::~TtsEngine() { DeInit(); }

/* ------------------------------ 初始化 ------------------------------ */

int TtsEngine::Init() {
  if (ready_.load()) return 0;

  res_root_ = ResolveResourcePath(cfg_.resource_path);
  if (res_root_.empty()) {
    SetLastError(
        "找不到 TTS 资源目录（需要 lib/libtts_sdk.so 与 resource/engine/tts）；"
        "用 --tts-res 指定，或运行 scripts/setup_tts_res.sh");
    return -1;
  }
  cfg_.resource_path = res_root_;

  const std::string sdk = res_root_ + "/lib/libtts_sdk.so";
  if (!PathExists(sdk, false)) {
    SetLastError("资源目录里没有 " + sdk + "（见 scripts/setup_tts_res.sh）");
    return -1;
  }

  PreloadEngineLibs(res_root_);

  lib_handle_ = speech_agent_tts_init(res_root_.c_str());  if (lib_handle_ == nullptr) {
    SetLastError("speech_agent_tts_init 失败（鉴权/引擎日志见 " + res_root_ +
                 "/logs/app.log）");
    return -1;
  }

  auto p_create = (sa_tts_create_t)LOAD_SYMBOL(lib_handle_, "sa_tts_create");
  p_sa_tts_synthesize_ =
      (sa_tts_synthesize_t)LOAD_SYMBOL(lib_handle_, "sa_tts_synthesize");
  p_sa_tts_destroy_ = (sa_tts_destroy_t)LOAD_SYMBOL(lib_handle_, "sa_tts_destroy");
  if (p_create == nullptr || p_sa_tts_synthesize_ == nullptr ||
      p_sa_tts_destroy_ == nullptr) {
    SetLastError("libtts_sdk.so 缺少 sa_tts_* 符号");
    speech_agent_tts_deinit(lib_handle_);
    lib_handle_ = nullptr;
    return -1;
  }

  int ret = p_create(&tts_handle_, &TtsEngine::OnPcmData, this);
  if (ret != 0 || tts_handle_ == nullptr) {
    SetLastError("sa_tts_create 失败：" + std::to_string(ret));
    speech_agent_tts_deinit(lib_handle_);
    lib_handle_ = nullptr;
    return -1;
  }

  if (cfg_.playback) {
    speaker_ = tts_alsa_device_allocate();
    if (speaker_ == nullptr) {
      SetLastError("分配 ALSA 设备失败");
      DeInit();
      return -1;
    }
    speaker_->name = const_cast<char*>(cfg_.device.c_str());
    speaker_->format = SND_PCM_FORMAT_S16;
    speaker_->direct = SND_PCM_STREAM_PLAYBACK;
    speaker_->rate = static_cast<unsigned int>(cfg_.rate);
    speaker_->channels = static_cast<unsigned int>(std::max(1, cfg_.channels));
    speaker_->buffer_time = 0;
    speaker_->nperiods = static_cast<unsigned int>(cfg_.nperiods);
    speaker_->period_size = static_cast<snd_pcm_uframes_t>(cfg_.period_frames);

    int ar = tts_alsa_device_init(speaker_);
    if (ar < 0) {
      SetLastError("打开播放设备 " + cfg_.device + " 失败：" +
                   std::string(snd_strerror(ar)));
      tts_alsa_device_free(speaker_);
      speaker_ = nullptr;
      DeInit();
      return -1;
    }
    std::lock_guard<std::mutex> lk(alsa_mu_);
    snd_pcm_prepare(speaker_->handle);
  }

  running_ = true;
  synth_thread_ = std::thread(&TtsEngine::SynthLoop, this);
  if (cfg_.playback) play_thread_ = std::thread(&TtsEngine::PlayLoop, this);
  ready_ = true;
  return 0;
}

void TtsEngine::DeInit() {
  const bool was_running = running_.exchange(false);
  text_cv_.notify_all();
  pcm_cv_.notify_all();

  // 先让正在 blocking write 的播放线程退出
  if (speaker_ != nullptr) {
    std::lock_guard<std::mutex> lk(alsa_mu_);
    snd_pcm_drop(speaker_->handle);
  }

  if (synth_thread_.joinable()) synth_thread_.join();
  if (play_thread_.joinable()) play_thread_.join();
  (void)was_running;

  if (tts_handle_ != nullptr && p_sa_tts_destroy_ != nullptr) {
    p_sa_tts_destroy_(tts_handle_);
    tts_handle_ = nullptr;
  }
  if (lib_handle_ != nullptr) {
    speech_agent_tts_deinit(lib_handle_);
    lib_handle_ = nullptr;
  }
  if (speaker_ != nullptr) {
    tts_alsa_device_deinit(speaker_);
    tts_alsa_device_free(speaker_);
    speaker_ = nullptr;
  }
  ready_ = false;
  synthesizing_ = false;
  playing_ = false;
  ClearPcmQueue();
}

/* ------------------------------ 对外接口 ------------------------------ */

bool TtsEngine::Speak(const std::string& text_in, const TtsParams& params) {
  if (!ready_.load()) return false;
  const std::string text = Trim(text_in);
  if (text.empty() || text.size() > kMaxTextChars) return false;

  Request req;
  req.text = text;
  req.params = params;
  TtsParams def = DefaultParams();
  if (req.params.voice.empty()) req.params.voice = def.voice;
  if (req.params.speed <= 0) req.params.speed = def.speed;
  if (req.params.pitch <= 0) req.params.pitch = def.pitch;
  if (req.params.volume <= 0) req.params.volume = def.volume;

  {
    std::lock_guard<std::mutex> lk(text_mu_);
    if (text_q_.size() >= cfg_.max_text_queue) return false;
    text_q_.push_back(std::move(req));
  }
  {
    std::lock_guard<std::mutex> lk(info_mu_);
    last_error_.clear();
  }
  text_cv_.notify_one();

  TtsEvent ev;
  ev.type = TtsEventType::kQueued;
  ev.text = text;
  ev.ts = NowHms();
  Emit(std::move(ev));
  return true;
}

void TtsEngine::Stop() {
  generation_.fetch_add(1);
  {
    std::lock_guard<std::mutex> lk(text_mu_);
    text_q_.clear();
  }
  ClearPcmQueue();
  if (speaker_ != nullptr && cfg_.playback) {
    std::lock_guard<std::mutex> lk(alsa_mu_);
    snd_pcm_drop(speaker_->handle);
    snd_pcm_prepare(speaker_->handle);
  }
  playing_ = false;
  TtsEvent ev;
  ev.type = TtsEventType::kStopped;
  ev.ts = NowHms();
  Emit(std::move(ev));
}

void TtsEngine::SetDefaultParams(const TtsParams& p) {
  std::lock_guard<std::mutex> lk(info_mu_);
  defaults_ = p;
}

TtsParams TtsEngine::DefaultParams() const {
  std::lock_guard<std::mutex> lk(info_mu_);
  return defaults_;
}

TtsStatus TtsEngine::GetStatus() const {
  TtsStatus st;
  st.ready = ready_.load();
  st.synthesizing = synthesizing_.load();
  st.playing = playing_.load();
  {
    std::lock_guard<std::mutex> lk(text_mu_);
    st.text_queue = text_q_.size();
  }
  {
    std::lock_guard<std::mutex> lk(pcm_mu_);
    st.pcm_queue = pcm_q_.size();
  }
  st.synth_count = synth_count_.load();
  st.played_samples = played_samples_.load();
  st.last_synth_ms = last_synth_ms_.load();
  st.sample_rate = cfg_.rate;
  {
    std::lock_guard<std::mutex> lk(info_mu_);
    st.last_text = last_text_;
    st.last_error = last_error_;
  }
  return st;
}

void TtsEngine::SetEventCallback(std::function<void(const TtsEvent&)> cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  event_cb_ = std::move(cb);
}

void TtsEngine::SetLastError(const std::string& msg) {
  std::lock_guard<std::mutex> lk(info_mu_);
  last_error_ = msg;
}

void TtsEngine::Emit(TtsEvent ev) {
  if (ev.ts.empty()) ev.ts = NowHms();
  std::function<void(const TtsEvent&)> cb;
  {
    std::lock_guard<std::mutex> lk(cb_mu_);
    cb = event_cb_;
  }
  if (cb) cb(ev);
}

/* ------------------------------ 合成线程 ------------------------------ */

void TtsEngine::SynthLoop() {
  while (running_.load()) {
    Request req;
    {
      std::unique_lock<std::mutex> lk(text_mu_);
      text_cv_.wait(lk, [this] {
        return !text_q_.empty() || !running_.load();
      });
      if (!running_.load()) break;
      req = std::move(text_q_.front());
      text_q_.pop_front();
    }
    if (req.text.empty()) continue;

    {
      std::lock_guard<std::mutex> lk(info_mu_);
      last_text_ = req.text;
    }
    synthesizing_ = true;
    synth_gen_ = generation_.load();
    synth_samples_ = 0;

    TtsEvent start;
    start.type = TtsEventType::kSynthStart;
    start.text = req.text;
    start.ts = NowHms();
    Emit(start);

    sa_tts_params sp;
    sp.vcn = req.params.voice.c_str();
    sp.speed = req.params.speed;
    sp.pitch = req.params.pitch;
    sp.volume = req.params.volume;

    const auto t0 = std::chrono::steady_clock::now();
    const int ret = p_sa_tts_synthesize_(tts_handle_, req.text.c_str(), &sp);
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0).count();
    synthesizing_ = false;
    last_synth_ms_ = ms;

    TtsEvent ev;
    ev.text = req.text;
    ev.ts = NowHms();
    ev.synth_ms = static_cast<int>(ms + 0.5);
    ev.samples = synth_samples_.load();
    if (ret != SA_OK) {
      ev.type = TtsEventType::kError;
      ev.message = "合成失败，错误码 " + std::to_string(ret) +
                   (ret == SA_ERR_ENGINE_BUSY ? "（引擎忙）" : "");
      SetLastError(ev.message);
    } else {
      ev.type = TtsEventType::kSynthDone;
      synth_count_.fetch_add(1);
    }
    Emit(std::move(ev));
  }
}

/* ------------------------------ 播放线程 ------------------------------ */

void TtsEngine::PlayLoop() {
  {
    std::lock_guard<std::mutex> lk(alsa_mu_);
    if (speaker_ != nullptr) snd_pcm_prepare(speaker_->handle);
  }

  std::vector<PcmChunk> batch;
  while (running_.load()) {
    {
      std::unique_lock<std::mutex> lk(pcm_mu_);
      pcm_cv_.wait(lk, [this] {
        return !pcm_q_.empty() || !running_.load();
      });
      if (!running_.load()) break;
      batch.clear();
      while (!pcm_q_.empty()) {
        batch.push_back(std::move(pcm_q_.front()));
        pcm_q_.pop_front();
      }
    }
    playing_ = true;

    bool aborted = false;
    for (auto& chunk : batch) {
      if (!running_.load()) {
        aborted = true;
        break;
      }
      // Stop() 之后 generation 变了，旧的 PCM 全部丢弃
      if (chunk.gen != generation_.load()) continue;
      if (!WritePcm(chunk.data.get(), chunk.samples)) {
        aborted = true;
        break;
      }
    }
    batch.clear();
    playing_ = false;

    if (!aborted && running_.load() && QueuesEmpty() && !synthesizing_.load()) {
      TtsEvent ev;
      ev.type = TtsEventType::kPlayDone;
      ev.ts = NowHms();
      Emit(std::move(ev));
    }
  }
}

bool TtsEngine::WritePcm(const int16_t* mono, size_t samples) {
  if (samples == 0) return true;
  const uint64_t gen = generation_.load();
  if (speaker_ == nullptr || !cfg_.playback) {
    played_samples_.fetch_add(samples);
    return true;
  }

  const size_t ch = static_cast<size_t>(std::max(1, cfg_.channels));
  const size_t period = speaker_->period_size > 0 ? speaker_->period_size : 256;
  std::vector<int16_t> buf(period * ch);

  size_t off = 0;
  while (off < samples) {
    if (!running_.load() || generation_.load() != gen) return false;
    const size_t n = std::min(period, samples - off);
    if (ch == 1) {
      std::memcpy(buf.data(), mono + off, n * sizeof(int16_t));
    } else {
      int16_t* dst = buf.data();
      for (size_t i = 0; i < n; ++i) {
        const int16_t v = mono[off + i];
        for (size_t c = 0; c < ch; ++c) *dst++ = v;
      }
    }

    snd_pcm_sframes_t ret;
    {
      std::lock_guard<std::mutex> lk(alsa_mu_);
      ret = snd_pcm_writei(speaker_->handle, buf.data(), n);
      if (ret < 0) {
        // 停止/退出时不要重试，否则会把旧音频又写回去
        if (generation_.load() != gen || !running_.load()) return false;
        // 欠载/挂起：prepare 后重试一次
        if (ret == -EPIPE || ret == -ESTRPIPE || ret == -EBADFD) {
          snd_pcm_prepare(speaker_->handle);
          ret = snd_pcm_writei(speaker_->handle, buf.data(), n);
        }
      }
    }
    if (ret < 0) {
      SetLastError(std::string("ALSA 写入失败：") + snd_strerror(ret));
      return false;
    }
    if (ret > 0 && static_cast<size_t>(ret) < n) {
      // 极少见的短写：按实际写入量推进
      off += static_cast<size_t>(ret);
      played_samples_.fetch_add(static_cast<size_t>(ret));
      continue;
    }
    off += n;
    played_samples_.fetch_add(n);
  }
  return true;
}

/* ------------------------------ 回调/工具 ------------------------------ */

void TtsEngine::OnPcmData(const void* pcm, size_t bytes, int is_end,
                          void* user_data) {
  (void)is_end;
  auto* self = static_cast<TtsEngine*>(user_data);
  if (self == nullptr || bytes == 0) return;

  const size_t samples = bytes / sizeof(int16_t);
  self->synth_samples_.fetch_add(samples);

  {
    std::lock_guard<std::mutex> lk(self->collect_mu_);
    if (self->collecting_) {
      const int16_t* p = static_cast<const int16_t*>(pcm);
      self->collected_.insert(self->collected_.end(), p, p + samples);
      return;
    }
  }

  if (!self->running_.load()) return;
  if (!self->cfg_.playback) return;  // --mute：只合成不出声，PCM 直接丢弃
  const uint64_t gen = self->generation_.load();
  if (self->synth_gen_.load() != gen) return;  // 已被 Stop() 取消

  std::unique_ptr<int16_t[]> copy(new int16_t[samples]);
  std::memcpy(copy.get(), pcm, bytes);

  {
    std::lock_guard<std::mutex> lk(self->pcm_mu_);
    if (self->pcm_q_.size() >= self->cfg_.max_pcm_chunks) {
      self->pcm_q_.pop_front();
    }
    PcmChunk chunk;
    chunk.data = std::move(copy);
    chunk.samples = samples;
    chunk.gen = gen;
    self->pcm_q_.push_back(std::move(chunk));
  }
  self->pcm_cv_.notify_one();
}

bool TtsEngine::QueuesEmpty() {
  {
    std::lock_guard<std::mutex> lk(text_mu_);
    if (!text_q_.empty()) return false;
  }
  {
    std::lock_guard<std::mutex> lk(pcm_mu_);
    if (!pcm_q_.empty()) return false;
  }
  return true;
}

void TtsEngine::ClearPcmQueue() {
  std::deque<PcmChunk> dropped;
  {
    std::lock_guard<std::mutex> lk(pcm_mu_);
    dropped.swap(pcm_q_);
  }
}

int TtsEngine::SynthToWav(const std::string& text, const TtsParams& params,
                          const std::string& wav_path) {
  if (!ready_.load()) return -1;
  if (synthesizing_.load()) return -2;
  {
    std::lock_guard<std::mutex> lk(text_mu_);
    if (!text_q_.empty()) return -2;
  }
  if (Trim(text).empty()) return -3;

  {
    std::lock_guard<std::mutex> lk(collect_mu_);
    collecting_ = true;
    collected_.clear();
  }
  synth_samples_ = 0;
  synth_gen_ = generation_.load();

  sa_tts_params sp;
  sp.vcn = params.voice.c_str();
  sp.speed = params.speed;
  sp.pitch = params.pitch;
  sp.volume = params.volume;

  TtsEvent start;
  start.type = TtsEventType::kSynthStart;
  start.text = text;
  start.ts = NowHms();
  Emit(start);

  const auto t0 = std::chrono::steady_clock::now();
  const int ret = p_sa_tts_synthesize_(tts_handle_, text.c_str(), &sp);
  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();

  std::vector<int16_t> pcm;
  {
    std::lock_guard<std::mutex> lk(collect_mu_);
    collecting_ = false;
    pcm.swap(collected_);
  }
  last_synth_ms_ = ms;

  TtsEvent ev;
  ev.text = text;
  ev.ts = NowHms();
  ev.synth_ms = static_cast<int>(ms + 0.5);
  ev.samples = pcm.size();
  if (ret != SA_OK) {
    ev.type = TtsEventType::kError;
    ev.message = "合成失败，错误码 " + std::to_string(ret);
    SetLastError(ev.message);
    Emit(std::move(ev));
    return ret;
  }
  ev.type = TtsEventType::kSynthDone;
  Emit(std::move(ev));

  if (!wav_path.empty()) {
    int wr = WriteWav(wav_path, pcm, static_cast<uint32_t>(cfg_.rate));
    if (wr != 0) {
      SetLastError("写 wav 失败：" + wav_path);
      return wr;
    }
  }
  return 0;
}

/* ------------------------------ 静态工具 ------------------------------ */

std::string TtsEngine::ResolveResourcePath(const std::string& hint) {
  auto ok = [](const std::string& p) {
    return !p.empty() && PathExists(p + "/lib/libtts_sdk.so", false) &&
           PathExists(p + "/resource/engine/tts", true);
  };
  if (ok(hint)) return hint;

  const char* env = std::getenv("SPEECH_AGENT_TTS_RES");
  if (env != nullptr && ok(env)) return env;

  const std::string exe_dir = ExecutableDir();
  if (!exe_dir.empty()) {
    if (ok(exe_dir + "/../tts_res")) return exe_dir + "/../tts_res";
    if (ok(exe_dir + "/tts_res")) return exe_dir + "/tts_res";
  }
  if (ok("./tts_res")) return "./tts_res";

  const char* distros[] = {"humble", "jazzy"};
  for (const char* d : distros) {
    std::string p = std::string("/opt/tros/") + d + "/lib/speech_agent_tts";
    if (ok(p)) return p;
  }
  return std::string();
}

std::vector<std::string> TtsEngine::ListVoices(const std::string& res_root) {
  std::vector<std::string> voices;
  const std::string dir = res_root + "/resource/engine/tts/xtts30";
  DIR* d = ::opendir(dir.c_str());
  if (d == nullptr) return voices;

  std::map<std::string, std::pair<bool, bool>> seen;  // name -> (dat, irf)
  struct dirent* ent;
  while ((ent = ::readdir(d)) != nullptr) {
    std::string name(ent->d_name);
    if (name == "." || name == "..") continue;
    bool is_dat = name.size() > 4 && name.compare(name.size() - 4, 4, ".dat") == 0;
    bool is_irf = name.size() > 4 && name.compare(name.size() - 4, 4, ".irf") == 0;
    if (!is_dat && !is_irf) continue;
    const std::string stem = name.substr(0, name.size() - 4);
    const std::string vcn = VoiceNameFromStem(stem);
    if (vcn.empty()) continue;
    auto& flags = seen[vcn];
    if (is_dat) flags.first = true;
    if (is_irf) flags.second = true;
  }
  ::closedir(d);

  for (const auto& kv : seen) {
    if (kv.second.first && kv.second.second) voices.push_back(kv.first);
  }
  if (voices.empty()) voices.push_back("x_yezi_cpu5_10");
  std::sort(voices.begin(), voices.end());
  return voices;
}

std::string TtsEngine::NowHms() {
  auto now = std::chrono::system_clock::now();
  auto sec = std::chrono::system_clock::to_time_t(now);
  std::tm t = *std::localtime(&sec);
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", t.tm_hour, t.tm_min,
                t.tm_sec);
  return buf;
}

}  // namespace speech_agent_tts
