// Copyright (c) 2024, D-Robotics.

#include "speech_agent/web/web_server.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#include "speech_agent/core/wake_word.h"
#include "speech_agent/audio/alsa_mixer.h"

namespace speech_agent_all {
namespace {

constexpr int kMaxRequestBytes = 131072;

void WebLog(const char* fmt, ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  auto now = std::chrono::system_clock::now();
  auto sec = std::chrono::system_clock::to_time_t(now);
  std::tm t = *std::localtime(&sec);
  std::fprintf(stderr, "[%02d:%02d:%02d] [web] %s\n", t.tm_hour, t.tm_min, t.tm_sec,
               msg);
}

std::string JsonCompact(const Json::Value& v) {
  Json::StreamWriterBuilder b;
  b["indentation"] = "";
  return Json::writeString(b, v);
}

bool ReadFileStr(const std::string& path, std::string* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  *out = ss.str();
  return true;
}

const char* MimeFor(const std::string& path) {
  auto ends = [&](const char* suffix) {
    const size_t n = std::strlen(suffix);
    return path.size() >= n && path.compare(path.size() - n, n, suffix) == 0;
  };
  if (ends(".html")) return "text/html; charset=utf-8";
  if (ends(".css")) return "text/css; charset=utf-8";
  if (ends(".js")) return "application/javascript; charset=utf-8";
  if (ends(".json")) return "application/json; charset=utf-8";
  if (ends(".svg")) return "image/svg+xml";
  if (ends(".png")) return "image/png";
  if (ends(".ico")) return "image/x-icon";
  return "text/plain; charset=utf-8";
}

std::string NowStamp() {
  auto now = std::chrono::system_clock::now();
  auto sec = std::chrono::system_clock::to_time_t(now);
  long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                 now.time_since_epoch()).count() % 1000;
  std::tm t = *std::localtime(&sec);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03ld",
                t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min,
                t.tm_sec, ms);
  return buf;
}

}  // namespace

struct WebServer::SseClient {
  int fd = -1;
  std::mutex m;
  std::condition_variable cv;
  std::deque<std::string> q;
  bool closed = false;
};

struct WebServer::ClientGuard {
  explicit ClientGuard(WebServer* s) : self(s) {
    std::lock_guard<std::mutex> lk(self->conn_mu_);
    ++self->active_conns_;
  }
  ~ClientGuard() {
    std::lock_guard<std::mutex> lk(self->conn_mu_);
    --self->active_conns_;
    self->conn_cv_.notify_all();
  }
  WebServer* self;
};

WebServer::WebServer(WebConfig cfg)
    : cfg_(std::move(cfg)), start_ts_(std::chrono::steady_clock::now()) {
  mic_type_ = cfg_.mic_type;
}

WebServer::~WebServer() { Stop(); }

void WebServer::Attach(DialogueEngine* dialogue, speech_agent_tts::TtsEngine* tts,
                       LlmClient* llm, SettingsStore* settings) {
  dialogue_ = dialogue;
  tts_ = tts;
  llm_ = llm;
  settings_ = settings;
  if (!cfg_.tts_res_root.empty()) {
    std::lock_guard<std::mutex> lk(state_mu_);
    voices_ = speech_agent_tts::TtsEngine::ListVoices(cfg_.tts_res_root);
    // 去掉英文音色（x3_EnGam_Catherine / x3_EnGam_Lindsay）：读中文会串音，
    // 列表里混着也不好选，直接从可选项里拿掉
    voices_.erase(std::remove_if(voices_.begin(), voices_.end(),
                                 [](const std::string& n) {
                                   return n.rfind("x3_EnGam", 0) == 0;
                                 }),
                  voices_.end());
    WebLog("扫描到 %zu 个音色", voices_.size());
  } else if (tts_ != nullptr) {
    std::lock_guard<std::mutex> lk(state_mu_);
    voices_ = speech_agent_tts::TtsEngine::ListVoices(
        speech_agent_tts::TtsEngine::ResolveResourcePath());
    voices_.erase(std::remove_if(voices_.begin(), voices_.end(),
                                 [](const std::string& n) {
                                   return n.rfind("x3_EnGam", 0) == 0;
                                 }),
                  voices_.end());
  }
}

/* ------------------------------ 启停 ------------------------------ */

int WebServer::Start() {
  if (cfg_.port <= 0) return 0;
  if (running_.load()) return 0;

  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    WebLog("socket() failed: %s", std::strerror(errno));
    return -1;
  }
  int on = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(cfg_.port));
  if (::inet_pton(AF_INET, cfg_.addr.c_str(), &addr.sin_addr) != 1) {
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
  }
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    WebLog("bind %s:%d failed: %s", cfg_.addr.c_str(), cfg_.port, std::strerror(errno));
    ::close(fd);
    return -1;
  }
  if (::listen(fd, 32) != 0) {
    WebLog("listen failed: %s", std::strerror(errno));
    ::close(fd);
    return -1;
  }
  sockaddr_in got{};
  socklen_t got_len = sizeof(got);
  bound_port_ = ::getsockname(fd, reinterpret_cast<sockaddr*>(&got), &got_len) == 0
                    ? ntohs(got.sin_port)
                    : cfg_.port;
  listen_fd_ = fd;
  running_ = true;
  accept_thread_ = std::thread(&WebServer::AcceptLoop, this);
  WebLog("listening on %s:%d（页面目录 %s）", cfg_.addr.c_str(), bound_port_,
         cfg_.web_dir.c_str());
  return 0;
}

void WebServer::Stop() {
  if (!running_.exchange(false)) return;
  if (listen_fd_ >= 0) {
    ::shutdown(listen_fd_, SHUT_RDWR);
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  if (accept_thread_.joinable()) accept_thread_.join();

  std::vector<std::shared_ptr<SseClient>> clients;
  {
    std::lock_guard<std::mutex> lk(clients_mu_);
    clients.swap(clients_);
  }
  for (auto& c : clients) {
    {
      std::lock_guard<std::mutex> lk(c->m);
      c->closed = true;
    }
    c->cv.notify_all();
    ::shutdown(c->fd, SHUT_RDWR);
  }
  {
    std::unique_lock<std::mutex> lk(conn_mu_);
    conn_cv_.wait_for(lk, std::chrono::seconds(3), [this] { return active_conns_ <= 0; });
  }
  WebLog("stopped");
}

std::vector<std::string> WebServer::LocalIps() {
  std::vector<std::string> out;
  struct ifaddrs* ifs = nullptr;
  if (::getifaddrs(&ifs) != 0) return out;
  std::vector<std::string> fallback;
  for (struct ifaddrs* it = ifs; it != nullptr; it = it->ifa_next) {
    if (it->ifa_addr == nullptr || it->ifa_addr->sa_family != AF_INET) continue;
    if ((it->ifa_flags & IFF_LOOPBACK) != 0) continue;
    char buf[INET_ADDRSTRLEN] = {0};
    auto* sin = reinterpret_cast<sockaddr_in*>(it->ifa_addr);
    if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) == nullptr) continue;
    if ((it->ifa_flags & IFF_UP) == 0) {
      fallback.push_back(buf);
    } else {
      out.push_back(buf);
    }
  }
  ::freeifaddrs(ifs);
  // wlan / usb / eth 优先，同一个列表里保持接口顺序
  std::stable_sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
    auto rank = [](const std::string& ip) {
      if (ip.rfind("192.168.", 0) == 0) return 0;
      if (ip.rfind("192.168.66.", 0) == 0) return -1;
      return 1;
    };
    return rank(a) < rank(b);
  });
  out.insert(out.end(), fallback.begin(), fallback.end());
  return out;
}

/* ---------------------------- 接入/解析 ---------------------------- */

void WebServer::AcceptLoop() {
  while (running_.load()) {
    sockaddr_in cli{};
    socklen_t len = sizeof(cli);
    int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &len);
    if (fd < 0) {
      if (errno == EINTR) continue;
      if (!running_.load()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    timeval tv{};
    tv.tv_sec = 3;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int nodelay = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    std::thread([this, fd] { HandleConnection(fd); }).detach();
  }
}

std::string WebServer::ReadRequest(int fd, std::string* method, std::string* path,
                                   std::string* body) {
  std::string req;
  char buf[4096];
  while (req.size() < kMaxRequestBytes) {
    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    req.append(buf, static_cast<size_t>(n));
    if (req.find("\r\n\r\n") != std::string::npos) break;
  }
  if (req.empty()) return req;

  size_t line_end = req.find("\r\n");
  if (line_end == std::string::npos) return req;
  std::istringstream iss(req.substr(0, line_end));
  iss >> *method >> *path;

  size_t head_end = req.find("\r\n\r\n");
  std::string head = (head_end == std::string::npos) ? req : req.substr(0, head_end);
  std::string rest = (head_end == std::string::npos) ? std::string() : req.substr(head_end + 4);

  std::string lower = head;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(::tolower(c)); });
  size_t cl_pos = lower.find("content-length:");
  size_t content_len = 0;
  if (cl_pos != std::string::npos) {
    content_len = static_cast<size_t>(std::strtoul(head.c_str() + cl_pos + 15, nullptr, 10));
  }
  if (content_len > 0) {
    *body = rest;
    while (body->size() < content_len) {
      ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) break;
      body->append(buf, static_cast<size_t>(n));
    }
    if (body->size() > content_len) body->resize(content_len);
  }
  return req;
}

void WebServer::HandleConnection(int fd) {
  ClientGuard guard(this);
  std::string method, path, body;
  const std::string req = ReadRequest(fd, &method, &path, &body);
  if (req.empty()) {
    ::close(fd);
    return;
  }
  std::string route = path;
  const size_t qpos = route.find('?');
  if (qpos != std::string::npos) route = route.substr(0, qpos);

  if (route == "/api/events") {
    ServeSse(fd);  // 内部阻塞到断开，自己负责 close
    return;
  }

  if (route == "/" || route == "/index.html" || route == "/style.css" ||
      route == "/app.js" || route == "/favicon.ico") {
    ServeStatic(fd, route);
  } else if (route == "/api/state") {
    SendJson(fd, 200, StateJson());
  } else if (route == "/api/chat") {
    if (method != "POST") SendJson(fd, 405, R"({"ok":false,"err":"POST only"})");
    else ServeChat(fd, body);
  } else if (route == "/api/speak") {
    if (method != "POST") SendJson(fd, 405, R"({"ok":false,"err":"POST only"})");
    else ServeSpeak(fd, body);
  } else if (route == "/api/stop") {
    ServeStop(fd);
  } else if (route == "/api/clear") {
    ServeClear(fd);
  } else if (route == "/api/volume") {
    ServeVolume(fd, method, body);
  } else if (route == "/api/settings") {
    if (method != "POST") SendJson(fd, 405, R"({"ok":false,"err":"POST only"})");
    else ServeSettings(fd, body);
  } else if (route == "/api/llm/test") {
    if (method != "POST") SendJson(fd, 405, R"({"ok":false,"err":"POST only"})");
    else ServeLlmTest(fd, body);
  } else if (route == "/api/voices") {
    ServeVoices(fd);
  } else if (route == "/api/wakewords") {
    ServeWakeWords(fd);
  } else if (route == "/api/cmdwords") {
    ServeCmdWords(fd);
  } else if (route == "/api/event") {
    if (!cfg_.allow_debug) {
      SendJson(fd, 403, R"({"ok":false,"err":"需要 --web-debug"})");
    } else if (method != "POST") {
      SendJson(fd, 405, R"({"ok":false,"err":"POST only"})");
    } else {
      ServeInject(fd, body);
    }
  } else if (route == "/healthz") {
    SendAll(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n"
                "Connection: close\r\n\r\nok");
  } else {
    SendJson(fd, 404, R"({"ok":false,"err":"not found"})");
  }
  ::close(fd);
}

bool WebServer::SendAll(int fd, const std::string& data) {
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;  // EPIPE / ECONNRESET：浏览器已经走了
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

void WebServer::SendJson(int fd, int code, const std::string& json) {
  const char* reason = code == 200 ? "OK" : (code == 404 ? "Not Found" : "Error");
  std::ostringstream oss;
  oss << "HTTP/1.1 " << code << " " << reason << "\r\n"
      << "Content-Type: application/json; charset=utf-8\r\n"
      << "Content-Length: " << json.size() << "\r\n"
      << "Cache-Control: no-store\r\n"
      << "Access-Control-Allow-Origin: *\r\n"
      << "Connection: close\r\n\r\n"
      << json;
  SendAll(fd, oss.str());
}

void WebServer::SendFile(int fd, const std::string& path, const std::string& type) {
  std::string body;
  if (!ReadFileStr(path, &body)) {
    SendJson(fd, 404, R"({"ok":false,"err":"file not found"})");
    return;
  }
  std::ostringstream oss;
  oss << "HTTP/1.1 200 OK\r\n"
      << "Content-Type: " << type << "\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << "Cache-Control: no-store\r\n"
      << "Connection: close\r\n\r\n";
  SendAll(fd, oss.str() + body);
}

void WebServer::ServeStatic(int fd, const std::string& route) {
  if (route == "/favicon.ico") {
    SendAll(fd, "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n");
    return;
  }
  std::string rel = (route == "/") ? "index.html" : route.substr(1);
  if (rel.find("..") != std::string::npos) {
    SendJson(fd, 404, R"({"ok":false,"err":"bad path"})");
    return;
  }
  const std::string path = cfg_.web_dir + rel;
  if (rel != "index.html") {
    SendFile(fd, path, MimeFor(rel));
    return;
  }
  // 首页：把当前状态直接内联进 HTML（window.__BOOT__），刷新时首屏立刻有
  // 对话记录/DOA/音量，不用等 SSE 的 hello。
  std::string body;
  if (!ReadFileStr(path, &body)) {
    SendJson(fd, 404, R"({"ok":false,"err":"web/index.html 不存在"})");
    return;
  }
  const std::string marker = "<!--BOOT-->";
  const size_t pos = body.find(marker);
  if (pos != std::string::npos) {
    std::string st = StateJson();
    // 防止对话文本里的 </script> 提前结束内联脚本
    for (size_t p = st.find("</"); p != std::string::npos; p = st.find("</", p + 1)) {
      st.replace(p, 2, "<\\/");
    }
    const std::string inject = "<script>window.__BOOT__ = " + st + ";</script>";
    body.replace(pos, marker.size(), inject);
  }
  std::ostringstream oss;
  oss << "HTTP/1.1 200 OK\r\n"
      << "Content-Type: text/html; charset=utf-8\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << "Cache-Control: no-store\r\n"
      << "Connection: close\r\n\r\n";
  SendAll(fd, oss.str() + body);
}

/* ---------------------------- 状态 JSON ---------------------------- */

Json::Value WebServer::SettingsJson() const {
  Json::Value s(Json::objectValue);
  if (settings_ == nullptr) return s;
  const Settings cur = settings_->Get();
  s["voice"] = cur.voice;
  s["speed"] = cur.speed;
  s["pitch"] = cur.pitch;
  s["volume"] = cur.volume;
  s["dac_volume"] = cur.dac_volume;
  s["auto_speak"] = cur.auto_speak;
  s["barge_in"] = cur.barge_in;
  s["asr_silence_ms"] = cur.asr_silence_ms;
  s["asr_energy_db"] = cur.asr_energy_db;
  s["show_events"] = cur.show_events;
  s["wake_word"] = cur.wake_word;
  s["wake_word_text"] = WakeWordText(cur.wake_word);
  s["wake_gate"] = cur.wake_gate;
  s["wake_window_sec"] = cur.wake_window_sec;
  s["system_prompt"] = cur.system_prompt;
  s["model"] = cur.model;
  s["base_url"] = cur.base_url;
  s["temperature"] = cur.temperature;
  s["max_tokens"] = cur.max_tokens;
  s["history_turns"] = cur.history_turns;
  s["has_key"] = !cur.api_key.empty();
  return s;
}

Json::Value WebServer::StateJsonLocked() {
  Json::Value root(Json::objectValue);
  root["ok"] = true;
  root["sse_clients"] = sse_clients_.load();
  root["cmd_words"] = CmdWordsJson();
  root["mic_type"] = mic_type_;
  root["uptime_sec"] = std::chrono::duration<double>(
                           std::chrono::steady_clock::now() - start_ts_).count();
  root["asr_ready"] = asr_ready_;
  root["tts_ready"] = tts_ready_;
  root["vad"] = vad_on_;
  root["level_db"] = level_db_;
  root["asr_live"] = asr_live_;
  root["last_wake"] = last_wake_;
  root["last_cmd"] = last_cmd_;
  if (has_angle_) root["angle_deg"] = angle_deg_;

  root["settings"] = SettingsJson();

  if (dialogue_ != nullptr) {
    root["state"] = dialogue_->State();
    root["busy"] = dialogue_->Busy();
    root["speaking"] = dialogue_->Speaking();
    Json::Value conv(Json::arrayValue);
    for (const auto& t : dialogue_->Turns()) {
      Json::Value item(Json::objectValue);
      item["id"] = t.id;
      item["role"] = t.role;
      item["text"] = t.text;
      item["ts"] = t.ts;
      item["asr_ms"] = static_cast<Json::Int64>(t.asr_ms);
      item["llm_ms"] = static_cast<Json::Int64>(t.llm_ms);
      item["tts_ms"] = static_cast<Json::Int64>(t.tts_ms);
      conv.append(item);
    }
    root["conversation"] = conv;
    Json::Value stats(Json::objectValue);
    stats["user"] = static_cast<Json::UInt64>(dialogue_->total_user());
    stats["replies"] = static_cast<Json::UInt64>(dialogue_->total_replies());
    stats["errors"] = static_cast<Json::UInt64>(dialogue_->total_errors());
    {
      std::lock_guard<std::mutex> lk(asr_src_mu_);
      stats["asr_raw_bytes"] = static_cast<Json::UInt64>(asr_src_raw_);
      stats["asr_engine_bytes"] = static_cast<Json::UInt64>(asr_src_engine_);
      stats["asr_vad_bytes"] = static_cast<Json::UInt64>(asr_src_vad_);
      stats["asr_source"] = asr_src_active_;
    }
    {
      std::lock_guard<std::mutex> lk(asr_meter_mu_);
      stats["asr_feed_db"] = asr_feed_db_;
      stats["asr_floor_db"] = asr_floor_db_;
      stats["asr_vad_ready"] = asr_vad_ready_;
    }
    root["stats"] = stats;
  }

  if (tts_ != nullptr) {
    const auto st = tts_->GetStatus();
    Json::Value t(Json::objectValue);
    t["ready"] = st.ready;
    t["synthesizing"] = st.synthesizing;
    t["playing"] = st.playing;
    t["text_queue"] = static_cast<Json::UInt64>(st.text_queue);
    t["pcm_queue"] = static_cast<Json::UInt64>(st.pcm_queue);
    t["synth_count"] = static_cast<Json::UInt64>(st.synth_count);
    t["last_synth_ms"] = st.last_synth_ms;
    t["last_text"] = st.last_text;
    t["last_error"] = st.last_error;
    root["tts_status"] = t;
  }

  Json::Value voices(Json::arrayValue);
  for (const auto& v : voices_) voices.append(v);
  root["voices"] = voices;
  root["endpoint_mode"] = cfg_.endpoint_mode;
  root["vad_eos_override_ms"] = cfg_.vad_eos_override_ms;

  if (tts_ != nullptr) {
    const auto vol = speech_agent_tts::ReadDacVolume(cfg_.tts_card);
    Json::Value v(Json::objectValue);
    v["ok"] = vol.ok;
    v["value"] = vol.value;
    v["min"] = vol.min;
    v["max"] = vol.max;
    v["db"] = vol.db;
    v["name"] = vol.name;
    if (!vol.ok) v["error"] = vol.error;
    root["dac"] = v;
  }
  return root;
}

std::string WebServer::StateJson() {
  std::lock_guard<std::mutex> lk(state_mu_);
  return JsonCompact(StateJsonLocked());
}

std::string WebServer::HelloJson() {
  std::lock_guard<std::mutex> lk(state_mu_);
  Json::Value root = StateJsonLocked();
  root["kind"] = "hello";
  return JsonCompact(root);
}

/* ---------------------------- SSE ---------------------------- */

void WebServer::ServeSse(int fd) {
  SendAll(fd, "HTTP/1.1 200 OK\r\n"
              "Content-Type: text/event-stream; charset=utf-8\r\n"
              "Cache-Control: no-cache\r\n"
              "Connection: keep-alive\r\n"
              "X-Accel-Buffering: no\r\n\r\n");

  auto client = std::make_shared<SseClient>();
  client->fd = fd;
  {
    std::lock_guard<std::mutex> lk(clients_mu_);
    // 先摘掉已经断开的连接（浏览器刷新/关页面后残留），再判断上限
    for (size_t i = clients_.size(); i-- > 0;) {
      struct pollfd pfd = {clients_[i]->fd, POLLIN, 0};
      if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLRDHUP))) {
        {
          std::lock_guard<std::mutex> lk2(clients_[i]->m);
          clients_[i]->closed = true;
        }
        clients_[i]->cv.notify_all();
        clients_.erase(clients_.begin() + static_cast<long>(i));
      }
    }
    if (clients_.size() > 64) {
      SendAll(fd, "data: {\"kind\":\"error\",\"message\":\"too many clients\"}\n\n");
      ::close(fd);
      return;
    }
    clients_.push_back(client);
    sse_clients_.store(static_cast<int>(clients_.size()));
  }

  const std::string hello = "data: " + HelloJson() + "\n\n";
  if (!SendAll(fd, hello)) {
    std::lock_guard<std::mutex> lk(clients_mu_);
    clients_.erase(std::remove(clients_.begin(), clients_.end(), client), clients_.end());
    sse_clients_.store(static_cast<int>(clients_.size()));
    ::close(fd);
    return;
  }

  while (running_.load()) {
    std::deque<std::string> frames;
    {
      std::unique_lock<std::mutex> lk(client->m);
      client->cv.wait_for(lk, std::chrono::seconds(10),
                          [&] { return client->closed || !client->q.empty(); });
      if (client->closed) break;
      frames.swap(client->q);
    }
    if (frames.empty()) {
      // 心跳，避免代理/浏览器断掉；顺便探测对端是否还活着
      if (!SendAll(fd, ": ping\n\n")) break;
      continue;
    }
    std::string out;
    for (const auto& f : frames) {
      out += "data: ";
      out += f;
      out += "\n\n";
    }
    if (!SendAll(fd, out)) break;
  }

  {
    std::lock_guard<std::mutex> lk(client->m);
    client->closed = true;
  }
  {
    std::lock_guard<std::mutex> lk(clients_mu_);
    clients_.erase(std::remove(clients_.begin(), clients_.end(), client), clients_.end());
    sse_clients_.store(static_cast<int>(clients_.size()));
  }
  ::close(fd);
}

void WebServer::Broadcast(const std::string& frame) {
  if (!running_.load()) return;
  std::lock_guard<std::mutex> lk(clients_mu_);
  for (auto& c : clients_) {
    {
      std::lock_guard<std::mutex> lk2(c->m);
      if (c->closed) continue;
      if (c->q.size() < 256) c->q.push_back(frame);
    }
    c->cv.notify_one();
  }
}

void WebServer::BroadcastKind(const std::string& kind, const Json::Value& body) {
  Json::Value v = body;
  v["kind"] = kind;
  Broadcast(JsonCompact(v));
}

/* ---------------------------- 推送 ---------------------------- */

void WebServer::SetMicType(const std::string& mic_type) {
  std::lock_guard<std::mutex> lk(state_mu_);
  mic_type_ = mic_type;
}

void WebServer::SetAsrSourceStats(uint64_t raw_bytes, uint64_t engine_bytes,
                                  uint64_t vad_bytes, const std::string& active) {
  std::lock_guard<std::mutex> lk(asr_src_mu_);
  asr_src_raw_ = raw_bytes;
  asr_src_engine_ = engine_bytes;
  asr_src_vad_ = vad_bytes;
  asr_src_active_ = active;
}

void WebServer::SetAsrMeter(double feed_db, double floor_db, bool ready) {
  std::lock_guard<std::mutex> lk(asr_meter_mu_);
  asr_feed_db_ = feed_db;
  asr_floor_db_ = floor_db;
  asr_vad_ready_ = ready;
}

void WebServer::SetAsrReady(bool ready) {
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    if (asr_ready_ == ready) return;
    asr_ready_ = ready;
  }
  Json::Value v(Json::objectValue);
  v["asr_ready"] = ready;
  v["state"] = ready ? "ready" : "initializing";
  BroadcastKind("status", v);
  WebLog("ASR %s", ready ? "已就绪" : "初始化中");
}

void WebServer::SetTtsReady(bool ready) {
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    tts_ready_ = ready;
  }
  Json::Value v(Json::objectValue);
  v["tts_ready"] = ready;
  BroadcastKind("status", v);
}

void WebServer::PublishLevel(double dbfs) {
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    level_db_ = dbfs;
  }
  Json::Value v(Json::objectValue);
  v["db"] = dbfs;
  {
    std::lock_guard<std::mutex> lk(asr_meter_mu_);
    v["asr_db"] = asr_feed_db_;
    v["floor_db"] = asr_floor_db_;
    v["vad_ready"] = asr_vad_ready_;
  }
  BroadcastKind("level", v);
}

void WebServer::PublishDoa(double angle_deg) {
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    angle_deg_ = angle_deg;
    has_angle_ = true;
  }
  Json::Value v(Json::objectValue);
  v["angle_deg"] = angle_deg;
  v["ts"] = NowStamp();
  BroadcastKind("doa", v);
}

void WebServer::PublishVad(bool on) {
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    vad_on_ = on;
  }
  Json::Value v(Json::objectValue);
  v["on"] = on;
  BroadcastKind("vad", v);
}

void WebServer::PublishKeyword(const std::string& kind, const std::string& text) {
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    if (kind == "cmd") last_cmd_ = text;
    else { last_wake_ = text; asr_live_.clear(); }
  }
  Json::Value v(Json::objectValue);
  v["text"] = text;
  v["ts"] = NowStamp();
  BroadcastKind(kind, v);
}

void WebServer::PublishAsr(const std::string& text, bool is_final,
                           const std::string& note) {
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    asr_live_ = is_final ? std::string() : text;
  }
  Json::Value v(Json::objectValue);
  v["text"] = text;
  v["final"] = is_final;
  v["ts"] = NowStamp();
  if (!note.empty()) v["note"] = note;
  BroadcastKind("asr", v);
}

void WebServer::PublishDialogue(const DialogueEvent& ev) {
  switch (ev.type) {
    case DialogueEvent::Type::kUser: {
      Json::Value v(Json::objectValue);
      v["id"] = ev.id;
      v["text"] = ev.text;
      v["source"] = ev.detail;
      v["ts"] = NowStamp();
      BroadcastKind("user", v);
      break;
    }
    case DialogueEvent::Type::kAsstStart: {
      Json::Value v(Json::objectValue);
      v["id"] = ev.id;
      v["ts"] = NowStamp();
      BroadcastKind("asst_start", v);
      break;
    }
    case DialogueEvent::Type::kAsstDelta: {
      Json::Value v(Json::objectValue);
      v["id"] = ev.id;
      v["text"] = ev.text;
      BroadcastKind("asst_delta", v);
      break;
    }
    case DialogueEvent::Type::kAsstDone: {
      Json::Value v(Json::objectValue);
      v["id"] = ev.id;
      v["text"] = ev.text;
      v["ms"] = static_cast<Json::Int64>(ev.ms);            // 大模型耗时
      v["asr_ms"] = static_cast<Json::Int64>(ev.asr_ms);    // 识别耗时（-1 = 非语音）
      if (!ev.detail.empty()) v["detail"] = ev.detail;
      BroadcastKind("asst_done", v);
      break;
    }
    case DialogueEvent::Type::kAsstTiming: {
      Json::Value v(Json::objectValue);
      v["id"] = ev.id;
      v["tts_ms"] = static_cast<Json::Int64>(ev.tts_ms);    // 语音合成总耗时
      v["asr_ms"] = static_cast<Json::Int64>(ev.asr_ms);
      BroadcastKind("asst_timing", v);
      break;
    }
    case DialogueEvent::Type::kError: {
      Json::Value v(Json::objectValue);
      v["message"] = ev.text;
      v["detail"] = ev.detail;
      BroadcastKind("error", v);
      break;
    }
    case DialogueEvent::Type::kTts: {
      Json::Value v(Json::objectValue);
      v["phase"] = ev.detail;
      v["text"] = ev.text;
      v["ms"] = static_cast<Json::Int64>(ev.ms);
      v["ok"] = ev.ok;
      BroadcastKind("tts", v);
      break;
    }
    case DialogueEvent::Type::kState: {
      Json::Value v(Json::objectValue);
      v["state"] = ev.detail;
      {
        std::lock_guard<std::mutex> lk(state_mu_);
        v["asr_ready"] = asr_ready_;
      }
      if (dialogue_ != nullptr) {
        v["busy"] = dialogue_->Busy();
        v["speaking"] = dialogue_->Speaking();
      }
      BroadcastKind("state", v);
      break;
    }
  }
}

void WebServer::NotifySettings(const std::string& source) {
  Json::Value v(Json::objectValue);
  v["settings"] = SettingsJson();
  v["source"] = source;
  if (tts_ != nullptr) {
    const auto st = tts_->GetStatus();
    v["tts_status"]["ready"] = st.ready;
  }
  BroadcastKind("settings", v);
}

/* ---------------------------- 接口实现 ---------------------------- */

void WebServer::ServeChat(int fd, const std::string& body) {
  Json::Value req;
  Json::CharReaderBuilder b;
  std::unique_ptr<Json::CharReader> reader(b.newCharReader());
  std::string errs;
  if (!reader->parse(body.data(), body.data() + body.size(), &req, &errs) ||
      !req.isObject()) {
    SendJson(fd, 400, R"({"ok":false,"err":"无效 JSON"})");
    return;
  }
  std::string text = req.get("text", "").asString();
  if (text.empty()) {
    SendJson(fd, 400, R"({"ok":false,"err":"text 为空"})");
    return;
  }
  if (dialogue_ == nullptr) {
    SendJson(fd, 503, R"({"ok":false,"err":"对话引擎未就绪"})");
    return;
  }
  std::string err;
  if (!dialogue_->Submit(text, false, &err)) {
    Json::Value v(Json::objectValue);
    v["ok"] = false;
    v["err"] = err;
    SendJson(fd, 409, JsonCompact(v));
    return;
  }
  SendJson(fd, 200, R"({"ok":true})");
}

void WebServer::ServeSpeak(int fd, const std::string& body) {
  Json::Value req;
  Json::CharReaderBuilder b;
  std::unique_ptr<Json::CharReader> reader(b.newCharReader());
  std::string errs;
  if (!reader->parse(body.data(), body.data() + body.size(), &req, &errs) ||
      !req.isObject()) {
    SendJson(fd, 400, R"({"ok":false,"err":"无效 JSON"})");
    return;
  }
  std::string text = req.get("text", "").asString();
  if (text.empty()) text = "你好，我是小地瓜，语音合成已就绪。";
  if (text.size() > 2000) text.resize(2000);
  if (tts_ == nullptr) {
    SendJson(fd, 503, R"({"ok":false,"err":"TTS 未就绪"})");
    return;
  }
  const auto params = dialogue_ != nullptr ? dialogue_->tts_params()
                                           : tts_->DefaultParams();
  const bool ok = tts_->Speak(text, params);
  Json::Value v(Json::objectValue);
  v["ok"] = ok;
  if (!ok) v["err"] = "合成队列已满";
  SendJson(fd, ok ? 200 : 503, JsonCompact(v));
}

void WebServer::ServeStop(int fd) {
  if (dialogue_ != nullptr) dialogue_->Cancel();
  SendJson(fd, 200, R"({"ok":true})");
}

void WebServer::ServeClear(int fd) {
  if (dialogue_ != nullptr) dialogue_->ClearHistory();
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    asr_live_.clear();
  }
  BroadcastKind("cleared", Json::Value(Json::objectValue));
  SendJson(fd, 200, R"({"ok":true})");
}

void WebServer::ServeVoices(int fd) {
  Json::Value v(Json::objectValue);
  v["ok"] = true;
  Json::Value arr(Json::arrayValue);
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    for (const auto& name : voices_) arr.append(name);
  }
  v["voices"] = arr;
  SendJson(fd, 200, JsonCompact(v));
}

Json::Value WebServer::CmdWordsJson() const {
  Json::Value arr(Json::arrayValue);
  std::string text;
  const std::string path = cfg_.res_root + "cmd_word/cmd_word.json";
  if (ReadFileStr(path, &text)) {
    Json::Value root;
    Json::CharReaderBuilder b;
    std::unique_ptr<Json::CharReader> reader(b.newCharReader());
    std::string errs;
    if (reader->parse(text.data(), text.data() + text.size(), &root, &errs) &&
        root.isObject() && root["cmd_word"].isArray()) {
      for (const auto& it : root["cmd_word"]) {
        Json::Value item(Json::objectValue);
        item["text"] = it.get("text", "").asString();
        item["pinyin"] = it.get("pinyin", "").asString();
        arr.append(item);
      }
    }
  }
  return arr;
}

void WebServer::ServeCmdWords(int fd) {
  Json::Value v(Json::objectValue);
  v["ok"] = true;
  Json::Value arr = CmdWordsJson();
  v["cmd_words"] = arr;
  v["count"] = static_cast<int>(arr.size());
  v["path"] = cfg_.cmd_word_path;  ///< 增删命令词的文件位置，页面直接展示
  SendJson(fd, 200, JsonCompact(v));
}

void WebServer::ServeWakeWords(int fd) {
  Json::Value v(Json::objectValue);
  v["ok"] = true;
  std::string cur;
  if (settings_ != nullptr) cur = settings_->Get().wake_word;
  Json::Value arr(Json::arrayValue);
  for (const auto& o : ListWakeWords(cfg_.res_root)) {
    Json::Value item(Json::objectValue);
    item["id"] = o.id;
    item["text"] = o.text;
    item["has_path"] = o.has_path;
    item["current"] = (o.id == cur);
    arr.append(item);
  }
  v["wake_words"] = arr;
  v["current"] = cur;
  SendJson(fd, 200, JsonCompact(v));
}

void WebServer::ServeVolume(int fd, const std::string& method,
                            const std::string& body) {
  if (method == "GET") {
    const auto vol = speech_agent_tts::ReadDacVolume(cfg_.tts_card);
    Json::Value v(Json::objectValue);
    v["ok"] = vol.ok;
    v["value"] = vol.value;
    v["min"] = vol.min;
    v["max"] = vol.max;
    v["db"] = vol.db;
    v["name"] = vol.name;
    if (!vol.ok) v["err"] = vol.error;
    SendJson(fd, 200, JsonCompact(v));
    return;
  }
  if (method != "POST") {
    SendJson(fd, 405, R"({"ok":false,"err":"GET/POST only"})");
    return;
  }
  Json::Value req;
  Json::CharReaderBuilder b;
  std::unique_ptr<Json::CharReader> reader(b.newCharReader());
  std::string errs;
  if (!reader->parse(body.data(), body.data() + body.size(), &req, &errs) ||
      !req.isObject() || !req.isMember("value")) {
    SendJson(fd, 400, R"({"ok":false,"err":"需要 {\"value\":0..255}"})");
    return;
  }
  const int value = req["value"].asInt();
  const int rc = speech_agent_tts::WriteDacVolume(cfg_.tts_card, value);
  if (rc != 0) {
    Json::Value v(Json::objectValue);
    v["ok"] = false;
    v["err"] = std::string("写入失败：") + std::strerror(-rc);
    SendJson(fd, 500, JsonCompact(v));
    return;
  }
  if (req.get("persist", true).asBool()) {
    speech_agent_tts::PersistAlsaState(cfg_.tts_card);
  }
  const auto vol = speech_agent_tts::ReadDacVolume(cfg_.tts_card);
  {
    Settings cur = settings_->Get();
    cur.dac_volume = vol.value;
    settings_->Set(cur);
    std::string err;
    SaveRuntimeSettings(cur, &err);
  }
  Json::Value v(Json::objectValue);
  v["ok"] = vol.ok;
  v["value"] = vol.value;
  v["min"] = vol.min;
  v["max"] = vol.max;
  v["db"] = vol.db;
  v["name"] = vol.name;
  BroadcastKind("volume", v);
  SendJson(fd, 200, JsonCompact(v));
}

void WebServer::ServeSettings(int fd, const std::string& body) {
  Json::Value req;
  Json::CharReaderBuilder b;
  std::unique_ptr<Json::CharReader> reader(b.newCharReader());
  std::string errs;
  if (!reader->parse(body.data(), body.data() + body.size(), &req, &errs) ||
      !req.isObject()) {
    SendJson(fd, 400, R"({"ok":false,"err":"无效 JSON"})");
    return;
  }
  if (settings_ == nullptr) {
    SendJson(fd, 503, R"({"ok":false,"err":"设置未就绪"})");
    return;
  }
  Settings cur = settings_->Get();
  bool llm_changed = false;

  auto clamp = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };
  if (req.isMember("voice") && req["voice"].isString()) cur.voice = req["voice"].asString();
  if (req.isMember("speed")) cur.speed = clamp(req["speed"].asInt(), 0, 100);
  if (req.isMember("pitch")) cur.pitch = clamp(req["pitch"].asInt(), 0, 100);
  if (req.isMember("volume")) cur.volume = clamp(req["volume"].asInt(), 0, 100);
  if (req.isMember("auto_speak")) cur.auto_speak = req["auto_speak"].asBool();
  if (req.isMember("barge_in")) cur.barge_in = req["barge_in"].asBool();
  else if (req.isMember("wake_interrupt")) cur.barge_in = req["wake_interrupt"].asBool();
  if (req.isMember("show_events")) cur.show_events = req["show_events"].asBool();
  if (req.isMember("wake_word")) {
    const std::string id = req["wake_word"].asString();
    bool ok = false;
    for (const auto& o : ListWakeWords(cfg_.res_root)) {
      if (o.id == id) { ok = true; break; }
    }
    if (!ok) {
      SendJson(fd, 400, R"({"ok":false,"err":"未知的唤醒词"})");
      return;
    }
    cur.wake_word = id;
  }
  if (req.isMember("asr_energy_db")) {
    double db = req["asr_energy_db"].asDouble();
    if (db < 3.0) db = 3.0;
    if (db > 20.0) db = 20.0;
    cur.asr_energy_db = db;
  }
  if (req.isMember("asr_silence_ms")) {
    cur.asr_silence_ms = clamp(req["asr_silence_ms"].asInt(), 200, 3000);
  }
  if (req.isMember("wake_gate")) cur.wake_gate = req["wake_gate"].asBool();
  if (req.isMember("wake_window_sec")) {
    cur.wake_window_sec = clamp(req["wake_window_sec"].asInt(), 5, 600);
  }
  if (req.isMember("system_prompt") && req["system_prompt"].isString()) {
    cur.system_prompt = req["system_prompt"].asString();
    if (cur.system_prompt.size() > 4000) cur.system_prompt.resize(4000);
    llm_changed = true;
  }
  if (req.isMember("model") && req["model"].isString() && !req["model"].asString().empty()) {
    cur.model = req["model"].asString();
    llm_changed = true;
  }
  if (req.isMember("base_url") && req["base_url"].isString()) {
    std::string u = req["base_url"].asString();
    while (!u.empty() && (u.front() == ' ' || u.front() == '\t')) u.erase(u.begin());
    while (!u.empty() && (u.back() == ' ' || u.back() == '\t' || u.back() == '/')) u.pop_back();
    if (!u.empty() && u.compare(0, 7, "http://") != 0 && u.compare(0, 8, "https://") != 0) {
      Json::Value e(Json::objectValue);
      e["ok"] = false;
      e["err"] = "接口地址要以 http:// 或 https:// 开头";
      SendJson(fd, 400, JsonCompact(e));
      return;
    }
    if (!u.empty() && u != cur.base_url) {
      cur.base_url = u;
      llm_changed = true;
    }
  }
  if (req.isMember("api_key") && req["api_key"].isString() && !req["api_key"].asString().empty()) {
    cur.api_key = req["api_key"].asString();
    llm_changed = true;
  }
  if (req.isMember("temperature")) {
    const double t = req["temperature"].asDouble();
    cur.temperature = t < 0.0 ? 0.0 : (t > 2.0 ? 2.0 : t);
    llm_changed = true;
  }
  if (req.isMember("max_tokens")) {
    cur.max_tokens = clamp(req["max_tokens"].asInt(), 32, 4096);
    llm_changed = true;
  }
  if (req.isMember("history_turns")) {
    cur.history_turns = clamp(req["history_turns"].asInt(), 0, 20);
    llm_changed = true;
  }
  if (req.isMember("dac_volume")) {
    const int v = clamp(req["dac_volume"].asInt(), 0, 255);
    speech_agent_tts::WriteDacVolume(cfg_.tts_card, v);
    if (req.get("persist", true).asBool()) {
      speech_agent_tts::PersistAlsaState(cfg_.tts_card);
    }
    cur.dac_volume = v;
  }

  settings_->Set(cur);

  speech_agent_tts::TtsParams tp;
  tp.voice = cur.voice;
  tp.speed = cur.speed;
  tp.pitch = cur.pitch;
  tp.volume = cur.volume;
  if (dialogue_ != nullptr) {
    dialogue_->SetTtsParams(tp);
    dialogue_->SetAutoSpeak(cur.auto_speak);
    dialogue_->SetSystemPrompt(cur.system_prompt);
    dialogue_->SetHistoryTurns(cur.history_turns);
  }
  if (tts_ != nullptr) tts_->SetDefaultParams(tp);
  if (llm_changed && llm_ != nullptr) {
    LlmConfig lc = llm_->config();
    lc.model = cur.model;
    lc.base_url = cur.base_url;
    if (!cur.api_key.empty()) lc.api_key = cur.api_key;
    lc.temperature = cur.temperature;
    lc.max_tokens = cur.max_tokens;
    llm_->SetConfig(lc);
  }

  std::string werr;
  SaveRuntimeSettings(cur, &werr);
  if (llm_changed) SaveLlmSettings(cur, &werr);

  NotifySettings("api");

  Json::Value v(Json::objectValue);
  v["ok"] = true;
  v["settings"] = SettingsJson();
  SendJson(fd, 200, JsonCompact(v));
}

/* 「测试连接」：用表单里当前的地址/模型/Key 真发一次最小对话请求。
   目的不是验证“能不能聊天”，而是把“地址写没写错 / Key 有没有过期 /
   模型名在不在这个网关上”这三件事一次性暴露出来，省得用户保存后等一轮
   对话才发现不通。表单留空的字段回退到已保存的设置（Key 尤其常见）。 */
void WebServer::ServeLlmTest(int fd, const std::string& body) {
  Json::Value req(Json::objectValue);
  if (!body.empty()) {
    Json::CharReaderBuilder b;
    std::unique_ptr<Json::CharReader> reader(b.newCharReader());
    std::string errs;
    if (!reader->parse(body.data(), body.data() + body.size(), &req, &errs) ||
        !req.isObject()) {
      SendJson(fd, 400, R"({"ok":false,"err":"无效 JSON"})");
      return;
    }
  }

  LlmConfig lc;                       // 兜底：没接对话引擎时也能测
  if (llm_ != nullptr) {
    lc = llm_->config();
  } else if (settings_ != nullptr) {
    const Settings cur = settings_->Get();
    lc.base_url = cur.base_url;
    lc.api_key = cur.api_key;
    lc.model = cur.model;
  }

  auto trim = [](std::string s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
  };

  if (req.isMember("base_url") && req["base_url"].isString()) {
    std::string u = trim(req["base_url"].asString());
    while (!u.empty() && u.back() == '/') u.pop_back();
    if (!u.empty()) lc.base_url = u;
  }
  if (req.isMember("model") && req["model"].isString()) {
    const std::string m = trim(req["model"].asString());
    if (!m.empty()) lc.model = m;
  }
  if (req.isMember("api_key") && req["api_key"].isString()) {
    const std::string k = trim(req["api_key"].asString());
    if (!k.empty()) lc.api_key = k;   // 页面留空 = 沿用已保存的 Key
  }

  Json::Value out(Json::objectValue);
  out["base_url"] = lc.base_url;
  out["model"] = lc.model;

  if (lc.base_url.compare(0, 7, "http://") != 0 &&
      lc.base_url.compare(0, 8, "https://") != 0) {
    out["ok"] = false;
    out["err"] = "接口地址要以 http:// 或 https:// 开头";
    SendJson(fd, 400, JsonCompact(out));
    return;
  }
  if (lc.api_key.empty()) {
    out["ok"] = false;
    out["err"] = "还没有 API Key（填一个，或先在页面上保存）";
    SendJson(fd, 400, JsonCompact(out));
    return;
  }

  // 只要一个最短的往返：小 max_tokens、关闭思考链，超时压到 25 秒内
  // （网关上模型冷启动时首字可能要 10 秒，太短会把“能通”误判成失败）。
  lc.temperature = 0.0;
  lc.max_tokens = 32;
  lc.disable_thinking = true;
  lc.connect_timeout_ms = 8000;
  lc.timeout_ms = 25000;

  std::vector<ChatMessage> msgs;
  msgs.push_back(ChatMessage{"system", "你是一个连通性测试助手，只回复 ok。"});
  msgs.push_back(ChatMessage{"user", "ping"});

  const auto t0 = std::chrono::steady_clock::now();
  LlmClient probe(lc);   // 独立实例：不和正在回答的对话抢同一把请求锁
  std::string reply, err;
  LlmUsage usage;
  const bool ok = probe.ChatStream(msgs, nullptr, &reply, &usage, &err, nullptr);
  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();

  out["ok"] = ok;
  out["ms"] = static_cast<Json::Int64>(ms + 0.5);
  if (ok) {
    std::string shown = trim(reply);
    // 换行/空白压一下，只留一小段给页面显示
    std::string flat;
    for (char c : shown) flat += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
    if (flat.size() > 40) flat = flat.substr(0, 40) + "…";
    out["reply"] = flat;
    if (usage.has_usage) {
      out["prompt_tokens"] = usage.prompt_tokens;
      out["completion_tokens"] = usage.completion_tokens;
    }
  } else {
    out["err"] = err.empty() ? "连接失败" : err;
  }
  SendJson(fd, ok ? 200 : 502, JsonCompact(out));
}

void WebServer::ServeInject(int fd, const std::string& body) {
  Json::Value req;
  Json::CharReaderBuilder b;
  std::unique_ptr<Json::CharReader> reader(b.newCharReader());
  std::string errs;
  if (!reader->parse(body.data(), body.data() + body.size(), &req, &errs) ||
      !req.isObject()) {
    SendJson(fd, 400, R"({"ok":false,"err":"无效 JSON"})");
    return;
  }
  const std::string type = req.get("type", "").asString();
  const std::string text = req.get("text", "").asString();
  if (type == "asr") {
    PublishAsr(text, false);
  } else if (type == "asr_final") {
    PublishAsr(text, true);
  } else if (type == "doa") {
    const Json::Value& a = req.isMember("angle") ? req["angle"] : req["angle_deg"];
    PublishDoa(static_cast<float>(a.asFloat()));
  } else if (type == "wakeup" || type == "wake") {
    PublishKeyword("wake", text);
    if (debug_wake_) debug_wake_();
  } else if (type == "command_word" || type == "cmd") {
    PublishKeyword("cmd", text);
  } else if (type == "vad") {
    PublishVad(req.get("on", true).asBool());
  } else {
    SendJson(fd, 400, R"({"ok":false,"err":"type 支持 asr/asr_final/doa/wakeup/command_word/vad"})");
    return;
  }
  SendJson(fd, 200, R"({"ok":true})");
}

}  // namespace speech_agent_all
