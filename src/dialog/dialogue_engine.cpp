// Copyright (c) 2024, D-Robotics.

#include "speech_agent/dialog/dialogue_engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace speech_agent_all {
namespace {

std::string Trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return std::string();
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

bool EndsWith(const std::string& s, const std::string& tail) {
  return s.size() >= tail.size() &&
         s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

/** 从缓冲区头部取出一句（含标点）。返回 false 表示还没有完整的句子。 */
bool NextSentence(std::string* buf, std::string* out) {
  if (buf->empty()) return false;
  static const char* kStops[] = {"。", "！", "？", "；", "!", "?", ";", "\n"};
  size_t best = std::string::npos;
  size_t best_len = 1;
  for (const char* stop : kStops) {
    const size_t pos = buf->find(stop);
    if (pos != std::string::npos && pos < best) {
      best = pos;
      best_len = std::strlen(stop);
    }
  }
  // 没有句末标点时，特别长的句子在逗号处分段（避免一句话等太久才开口）
  if (best == std::string::npos) {
    const size_t pos = buf->find("，");
    if (pos != std::string::npos && pos >= 42) {
      best = pos;
      best_len = 3;
    }
  }
  // 再不行就硬切（UTF-8 边界），防止模型不输出标点
  if (best == std::string::npos) {
    if (buf->size() < 120) return false;
    size_t cut = 120;
    while (cut > 0 && (static_cast<unsigned char>((*buf)[cut]) & 0xC0) == 0x80) --cut;
    if (cut == 0) cut = 120;
    best = cut;
    best_len = 0;
  }
  std::string sentence = Trim(buf->substr(0, best + best_len));
  *buf = buf->substr(best + best_len);
  if (sentence.empty()) return NextSentence(buf, out);
  *out = sentence;
  return true;
}

/** 适合朗读：去掉 Markdown 装饰、合并空白。 */
std::string CleanForSpeech(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    const char c = in[i];
    if (c == '*' || c == '`' || c == '#') continue;
    if (c == '\r') continue;
    if (c == '\n') {
      out.push_back(' ');
      continue;
    }
    out.push_back(c);
  }
  return Trim(out);
}

}  // namespace

std::string DialogueEngine::NowHms() {
  auto now = std::chrono::system_clock::now();
  auto sec = std::chrono::system_clock::to_time_t(now);
  std::tm t = *std::localtime(&sec);
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec);
  return std::string(buf);
}

std::string DialogueEngine::NextId(const char* prefix) {
  static std::atomic<uint64_t> seq{0};
  return std::string(prefix) + std::to_string(++seq);
}

DialogueEngine::DialogueEngine(LlmClient* llm, speech_agent_tts::TtsEngine* tts,
                               const DialogueConfig& cfg)
    : llm_(llm), tts_(tts), cfg_(cfg) {
  auto_speak_ = cfg.auto_speak;
  if (tts_ != nullptr) {
    tts_->SetEventCallback(
        [this](const speech_agent_tts::TtsEvent& ev) { OnTtsEvent(ev); });
  }
}

DialogueEngine::~DialogueEngine() { Stop(); }

void DialogueEngine::SetEventCallback(EventCallback cb) {
  std::lock_guard<std::mutex> lk(cb_mu_);
  cb_ = std::move(cb);
}

void DialogueEngine::Emit(DialogueEvent ev) {
  EventCallback cb;
  {
    std::lock_guard<std::mutex> lk(cb_mu_);
    cb = cb_;
  }
  if (cb) cb(ev);
}

void DialogueEngine::emit_state() {
  DialogueEvent ev;
  ev.type = DialogueEvent::Type::kState;
  ev.detail = State();
  Emit(ev);
}

void DialogueEngine::SetSystemPrompt(const std::string& s) {
  std::lock_guard<std::mutex> lk(prompt_mu_);
  system_prompt_ = s;
}

std::string DialogueEngine::system_prompt() const {
  std::lock_guard<std::mutex> lk(prompt_mu_);
  return system_prompt_;
}

void DialogueEngine::SetHistoryTurns(int n) {
  if (n < 0) n = 0;
  if (n > 40) n = 40;
  cfg_.history_turns = n;
}

void DialogueEngine::SetTtsParams(const speech_agent_tts::TtsParams& p) {
  std::lock_guard<std::mutex> lk(tts_mu_);
  tts_params_ = p;
}

speech_agent_tts::TtsParams DialogueEngine::tts_params() const {
  std::lock_guard<std::mutex> lk(tts_mu_);
  return tts_params_;
}

void DialogueEngine::Start() {
  if (running_.exchange(true)) return;
  worker_ = std::thread([this] { WorkerLoop(); });
  emit_state();
}

void DialogueEngine::Stop() {
  if (!running_.exchange(false)) return;
  Cancel();
  q_cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

bool DialogueEngine::Speaking() const {
  if (tts_ == nullptr) return false;
  const auto st = tts_->GetStatus();
  return st.synthesizing || st.playing || st.text_queue > 0 || st.pcm_queue > 0;
}

std::string DialogueEngine::State() const {
  if (busy_.load()) return "thinking";
  if (Speaking()) return "speaking";
  return "listening";
}

bool DialogueEngine::Submit(const std::string& text, bool from_voice, std::string* err,
                            long asr_ms) {
  const std::string clean = Trim(text);
  if (clean.empty()) {
    if (err != nullptr) *err = "内容为空";
    return false;
  }
  if (!running_.load()) {
    if (err != nullptr) *err = "对话引擎未启动";
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(q_mu_);
    if (busy_.load() || !queue_.empty()) {
      if (err != nullptr) *err = "上一句还在回答，可以先点“打断”";
      return false;
    }
    Request req;
    req.text = clean;
    req.from_voice = from_voice;
    req.asr_ms = asr_ms;
    queue_.push_back(std::move(req));
    busy_ = true;
  }

  // 上一句还在朗读时又发来新的：先把旧语音停掉，避免两段声音叠在一起
  if (tts_ != nullptr && Speaking()) tts_->Stop();

  const std::string id = NextId("u");
  AddTurn("user", clean, id, false);
  total_user_.fetch_add(1);

  DialogueEvent ev;
  ev.type = DialogueEvent::Type::kUser;
  ev.id = id;
  ev.text = clean;
  ev.detail = from_voice ? "voice" : "text";
  Emit(std::move(ev));
  emit_state();

  q_cv_.notify_one();
  return true;
}

void DialogueEngine::Cancel() {
  ++generation_;
  {
    std::lock_guard<std::mutex> lk(cancel_mu_);
    if (active_cancel_ != nullptr) active_cancel_->store(true);
  }
  {
    std::lock_guard<std::mutex> lk(q_mu_);
    queue_.clear();
  }
  busy_ = false;
  if (tts_ != nullptr) tts_->Stop();
  emit_state();
}

void DialogueEngine::AddTurn(const std::string& role, const std::string& text,
                             const std::string& id, bool partial) {
  Turn t;
  t.id = id;
  t.role = role;
  t.text = text;
  t.ts = NowHms();
  t.partial = partial;
  std::lock_guard<std::mutex> lk(turns_mu_);
  turns_.push_back(std::move(t));
  TrimTurnsLocked();
}

void DialogueEngine::TrimTurnsLocked() {
  while (turns_.size() > cfg_.max_turns_ui) turns_.pop_front();
}

std::vector<Turn> DialogueEngine::Turns() const {
  std::lock_guard<std::mutex> lk(turns_mu_);
  return std::vector<Turn>(turns_.begin(), turns_.end());
}

size_t DialogueEngine::turn_count() const {
  std::lock_guard<std::mutex> lk(turns_mu_);
  return turns_.size();
}

void DialogueEngine::ClearHistory() {
  {
    std::lock_guard<std::mutex> lk(turns_mu_);
    turns_.clear();
  }
  Cancel();
}

std::vector<ChatMessage> DialogueEngine::BuildMessagesLocked(
    const std::string& user_text) const {
  std::vector<ChatMessage> msgs;
  const std::string sys = system_prompt();
  if (!sys.empty()) msgs.push_back({"system", sys});

  std::string last_user = user_text;
  bool dropped = false;
  {
    std::lock_guard<std::mutex> lk(turns_mu_);
    std::vector<Turn> recent(turns_.begin(), turns_.end());
    // 当前用户这句话已经进 turns_，历史里去掉它，最后统一追加
    if (!recent.empty() && recent.back().role == "user" &&
        recent.back().text == user_text) {
      recent.pop_back();
    }
    const size_t want = static_cast<size_t>(std::max(0, cfg_.history_turns)) * 2;
    size_t begin = recent.size() > want ? recent.size() - want : 0;
    // 保证从用户消息开始（避免历史里第一条是 assistant）
    while (begin < recent.size() && recent[begin].role != "user") ++begin;
    for (size_t i = begin; i < recent.size(); ++i) {
      if (recent[i].text.empty()) continue;
      msgs.push_back({recent[i].role, recent[i].text});
    }
    if (begin > 0 && !recent.empty() && begin >= recent.size()) dropped = true;
    (void)dropped;
  }
  if (!last_user.empty()) msgs.push_back({"user", last_user});
  return msgs;
}

void DialogueEngine::EnqueueTts(const std::string& sentence, uint64_t gen,
                                const std::string& turn_id) {
  if (tts_ == nullptr || !auto_speak_.load()) return;
  const std::string clean = CleanForSpeech(sentence);
  if (clean.empty()) return;
  const auto params = tts_params();
  for (int i = 0; i < 60; ++i) {           // 队列满时最多等 3 秒
    if (generation_.load() != gen) return;
    if (tts_->Speak(clean, params)) {
      std::lock_guard<std::mutex> lk(tts_acc_mu_);
      if (tts_acc_id_ != turn_id) {   // 新的一轮
        tts_acc_id_ = turn_id;
        tts_acc_pending_ = 0;
        tts_acc_ms_ = 0;
        tts_acc_asr_ = -1;
        tts_acc_llm_done_ = false;
      }
      ++tts_acc_pending_;
      return;
    }
    if (!running_.load()) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

void DialogueEngine::OnTtsEvent(const speech_agent_tts::TtsEvent& ev) {
  DialogueEvent out;
  out.type = DialogueEvent::Type::kTts;
  out.text = ev.text;
  out.ms = ev.synth_ms;
  switch (ev.type) {
    case speech_agent_tts::TtsEventType::kQueued: out.detail = "queued"; break;
    case speech_agent_tts::TtsEventType::kSynthStart: out.detail = "synth_start"; break;
    case speech_agent_tts::TtsEventType::kSynthDone: out.detail = "synth_done"; break;
    case speech_agent_tts::TtsEventType::kPlayDone: out.detail = "play_done"; break;
    case speech_agent_tts::TtsEventType::kStopped: out.detail = "stopped"; break;
    case speech_agent_tts::TtsEventType::kError:
      out.detail = "error";
      out.ok = false;
      out.text = ev.message;
      total_errors_.fetch_add(1);
      break;
  }
  if (!out.ok) {
    DialogueEvent err;
    err.type = DialogueEvent::Type::kError;
    err.text = ev.message;
    err.detail = "tts";
    Emit(std::move(err));
  }
  Emit(std::move(out));

  // 这一轮的所有句子都合成完了 → 把 TTS 总耗时告诉网页，补到气泡上
  if (ev.type == speech_agent_tts::TtsEventType::kSynthDone) {
    DialogueEvent timing;
    bool ready = false;
    {
      std::lock_guard<std::mutex> lk(tts_acc_mu_);
      if (!tts_acc_id_.empty()) {
        tts_acc_ms_ += ev.synth_ms;
        if (tts_acc_pending_ > 0) --tts_acc_pending_;
        if (tts_acc_pending_ == 0 && tts_acc_llm_done_) {
          timing.type = DialogueEvent::Type::kAsstTiming;
          timing.id = tts_acc_id_;
          timing.tts_ms = tts_acc_ms_;
          timing.asr_ms = tts_acc_asr_;
          ready = true;
          tts_acc_id_.clear();
          tts_acc_ms_ = 0;
          tts_acc_pending_ = 0;
          tts_acc_asr_ = -1;
          tts_acc_llm_done_ = false;
        }
      }
    }
    if (ready) {
      {
        std::lock_guard<std::mutex> lk(turns_mu_);
        for (auto it = turns_.rbegin(); it != turns_.rend(); ++it) {
          if (it->id == timing.id) {
            it->tts_ms = timing.tts_ms;
            break;
          }
        }
      }
      Emit(std::move(timing));
    }
  }

  emit_state();
}

void DialogueEngine::WorkerLoop() {
  while (running_.load()) {
    Request req;
    {
      std::unique_lock<std::mutex> lk(q_mu_);
      q_cv_.wait(lk, [this] { return !queue_.empty() || !running_.load(); });
      if (!running_.load()) break;
      req = std::move(queue_.front());
      queue_.pop_front();
    }
    RunRequest(req);
  }
}

void DialogueEngine::RunRequest(const Request& req) {
  const uint64_t gen = generation_.load();
  const std::string asst_id = NextId("a");

  DialogueEvent start;
  start.type = DialogueEvent::Type::kAsstStart;
  start.id = asst_id;
  Emit(std::move(start));

  std::atomic<bool> cancel{false};
  {
    std::lock_guard<std::mutex> lk(cancel_mu_);
    active_cancel_ = &cancel;
  }

  std::string pending;
  int sentences = 0;
  long first_delta_ms = -1;
  std::string full;
  std::string err;
  LlmUsage usage;
  const auto t0 = std::chrono::steady_clock::now();

  auto on_delta = [&](const std::string& piece) {
    if (piece.empty()) return;
    if (generation_.load() != gen) return;
    if (first_delta_ms < 0) {
      first_delta_ms = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - t0).count());
    }
    pending += piece;
    DialogueEvent d;
    d.type = DialogueEvent::Type::kAsstDelta;
    d.id = asst_id;
    d.text = piece;
    Emit(std::move(d));

    std::string sentence;
    while (NextSentence(&pending, &sentence)) {
      if (sentences >= cfg_.max_sentences) continue;
      ++sentences;
      EnqueueTts(sentence, gen, asst_id);
    }
  };

  const bool ok = llm_->ChatStream(BuildMessagesLocked(req.text), on_delta, &full,
                                   &usage, &err, &cancel);

  {
    std::lock_guard<std::mutex> lk(cancel_mu_);
    if (active_cancel_ == &cancel) active_cancel_ = nullptr;
  }

  if (generation_.load() != gen) {
    busy_ = false;
    emit_state();
    return;  // 已被打断 / 已经被新请求取代
  }

  const long ms = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count());
  if (!ok) {
    busy_ = false;
    total_errors_.fetch_add(1);
    DialogueEvent e;
    e.type = DialogueEvent::Type::kError;
    e.text = err;
    e.id = asst_id;
    e.ms = ms;
    e.detail = "llm";
    Emit(std::move(e));
    emit_state();
    return;
  }

  std::printf("[%s] [LLM] %.0f ms（首字 %ld ms），输出 %zu 字，tokens %d+%d\n",
              NowHms().c_str(), static_cast<double>(ms), first_delta_ms, full.size(),
              usage.prompt_tokens, usage.completion_tokens);

  // 最后一段（没有句末标点）也要读出来
  const std::string tail = Trim(pending);
  if (!tail.empty() && sentences < cfg_.max_sentences) {
    EnqueueTts(tail, gen, asst_id);
  }

  AddTurn("assistant", full, asst_id, false);
  {
    // 把这一轮的识别/大模型耗时记进历史（网页刷新后气泡上还能看到）
    std::lock_guard<std::mutex> lk(turns_mu_);
    for (auto it = turns_.rbegin(); it != turns_.rend(); ++it) {
      if (it->id == asst_id) {
        it->asr_ms = req.asr_ms;
        it->llm_ms = ms;
        break;
      }
    }
  }
  total_replies_.fetch_add(1);
  busy_ = false;

  DialogueEvent done;
  done.type = DialogueEvent::Type::kAsstDone;
  done.id = asst_id;
  done.text = full;
  done.ms = ms;
  done.asr_ms = req.asr_ms;
  done.detail = usage.has_usage
                    ? ("tokens " + std::to_string(usage.prompt_tokens) + "+" +
                       std::to_string(usage.completion_tokens))
                    : std::string();
  Emit(std::move(done));

  // 标记“大模型这轮完了”，如果合成也全完了（或者压根没开语音），立刻补总耗时
  DialogueEvent timing;
  bool emit_timing = false;
  {
    std::lock_guard<std::mutex> lk(tts_acc_mu_);
    tts_acc_asr_ = req.asr_ms;
    if (tts_acc_id_.empty()) {
      if (tts_acc_pending_ > 0) {
        tts_acc_llm_done_ = true;
      } else {
        // 这一轮没有合成（纯文字模式 / 语音关闭）
        timing.type = DialogueEvent::Type::kAsstTiming;
        timing.id = asst_id;
        timing.tts_ms = 0;
        timing.asr_ms = req.asr_ms;
        emit_timing = true;
      }
    } else if (tts_acc_id_ == asst_id) {
      if (tts_acc_pending_ > 0) {
        tts_acc_llm_done_ = true;
      } else {
        timing.type = DialogueEvent::Type::kAsstTiming;
        timing.id = asst_id;
        timing.tts_ms = tts_acc_ms_;
        timing.asr_ms = req.asr_ms;
        emit_timing = true;
        tts_acc_id_.clear();
        tts_acc_ms_ = 0;
      }
    }
  }
  if (emit_timing) {
    {
      std::lock_guard<std::mutex> lk(turns_mu_);
      for (auto it = turns_.rbegin(); it != turns_.rend(); ++it) {
        if (it->id == asst_id) {
          it->tts_ms = timing.tts_ms;
          break;
        }
      }
    }
    Emit(std::move(timing));
  }
  emit_state();
}

}  // namespace speech_agent_all
