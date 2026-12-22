// Copyright (c) 2024, D-Robotics.

#include "speech_agent/dialog/llm_client.h"

#include <curl/curl.h>

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sstream>

#include <json/json.h>

namespace speech_agent_all {
namespace {

std::once_flag g_curl_once;

void EnsureCurl() {
  std::call_once(g_curl_once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::string Trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return std::string();
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::string JoinUrl(const std::string& base, const std::string& path) {
  std::string b = base;
  while (!b.empty() && b.back() == '/') b.pop_back();
  return b + path;
}

std::string Snippet(const std::string& s, size_t n = 300) {
  if (s.size() <= n) return s;
  return s.substr(0, n) + "...";
}

}  // namespace

struct LlmClient::SseState {
  std::string buf;
  std::string full;
  std::string err;
  LlmUsage usage;
  int content_chunks = 0;
  int reasoning_chunks = 0;
  size_t body_bytes = 0;
  bool saw_done = false;
  bool parse_failed = false;
  const std::atomic<bool>* cancel = nullptr;
  std::function<void(const std::string&)> on_delta;

  void ConsumeLine(const std::string& raw) {
    std::string line = raw;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) return;
    if (line[0] == ':') return;  // SSE 注释/心跳
    if (line.compare(0, 5, "data:") != 0) return;
    std::string payload = Trim(line.substr(5));
    if (payload.empty()) return;
    if (payload == "[DONE]") {
      saw_done = true;
      return;
    }
    Json::Value v;
    Json::CharReaderBuilder b;
    std::unique_ptr<Json::CharReader> reader(b.newCharReader());
    std::string errs;
    if (!reader->parse(payload.data(), payload.data() + payload.size(), &v, &errs)) {
      parse_failed = true;
      return;
    }
    if (!v.isObject()) return;
    if (v.isMember("error")) {
      const Json::Value& e = v["error"];
      err = e.isObject() ? (e.isMember("message") ? e["message"].asString()
                                                   : Snippet(payload))
                         : Snippet(payload);
      return;
    }
    if (v.isMember("usage") && v["usage"].isObject()) {
      const Json::Value& u = v["usage"];
      if (u.isMember("prompt_tokens")) usage.prompt_tokens = u["prompt_tokens"].asInt();
      if (u.isMember("completion_tokens")) {
        usage.completion_tokens = u["completion_tokens"].asInt();
      }
      usage.has_usage = true;
    }
    if (!v.isMember("choices") || !v["choices"].isArray()) return;
    const Json::Value& choices = v["choices"];
    for (Json::ArrayIndex i = 0; i < choices.size(); ++i) {
      const Json::Value& c = choices[i];
      const Json::Value* d = nullptr;
      if (c.isMember("delta") && c["delta"].isObject()) d = &c["delta"];
      else if (c.isMember("message") && c["message"].isObject()) d = &c["message"];
      if (d == nullptr) continue;
      if (d->isMember("content") && (*d)["content"].isString()) {
        const std::string piece = (*d)["content"].asString();
        if (!piece.empty()) {
          full += piece;
          ++content_chunks;
          if (on_delta) on_delta(piece);
        }
      }
      if (d->isMember("reasoning_content") && (*d)["reasoning_content"].isString()) {
        const std::string r = (*d)["reasoning_content"].asString();
        if (!r.empty()) ++reasoning_chunks;
      }
    }
  }

  bool OnData(const char* data, size_t n) {
    buf.append(data, n);
    body_bytes += n;
    for (;;) {
      size_t pos = buf.find('\n');
      if (pos == std::string::npos) break;
      std::string line = buf.substr(0, pos);
      buf.erase(0, pos + 1);
      ConsumeLine(line);
      if (!err.empty()) return false;
    }
    return true;
  }
};

LlmClient::LlmClient(const LlmConfig& cfg) : cfg_(cfg) { EnsureCurl(); }

void LlmClient::SetConfig(const LlmConfig& cfg) {
  std::lock_guard<std::mutex> lk(cfg_mu_);
  cfg_ = cfg;
}

LlmConfig LlmClient::config() const {
  std::lock_guard<std::mutex> lk(cfg_mu_);
  return cfg_;
}

bool LlmClient::ChatStream(const std::vector<ChatMessage>& messages,
                           const std::function<void(const std::string&)>& on_delta,
                           std::string* full_text, LlmUsage* usage, std::string* err,
                           const std::atomic<bool>* cancel) {
  std::lock_guard<std::mutex> req_lk(req_mu_);
  LlmConfig cfg;
  {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    cfg = cfg_;
  }
  auto fail = [&](const std::string& msg) {
    if (err != nullptr) *err = msg;
    return false;
  };
  if (full_text != nullptr) full_text->clear();
  if (usage != nullptr) *usage = LlmUsage();
  if (cfg.api_key.empty()) return fail("API Key 未配置");
  if (cancel != nullptr && cancel->load()) return fail("cancelled");

  Json::Value body(Json::objectValue);
  body["model"] = cfg.model;
  body["stream"] = true;
  body["temperature"] = cfg.temperature;
  body["max_tokens"] = cfg.max_tokens;
  body["stream_options"]["include_usage"] = true;
  if (cfg.disable_thinking) body["thinking"]["type"] = "disabled";

  Json::Value arr(Json::arrayValue);
  for (const auto& m : messages) {
    Json::Value item(Json::objectValue);
    item["role"] = m.role;
    item["content"] = m.content;
    arr.append(item);
  }
  body["messages"] = arr;

  Json::StreamWriterBuilder wb;
  wb["indentation"] = "";
  const std::string payload = Json::writeString(wb, body);

  CURL* curl = curl_easy_init();
  if (curl == nullptr) return fail("curl_easy_init 失败");

  SseState st;
  st.cancel = cancel;
  st.on_delta = on_delta;

  struct curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Content-Type: application/json");
  headers = curl_slist_append(headers, "Accept: text/event-stream");
  const std::string auth = "Authorization: Bearer " + cfg.api_key;
  headers = curl_slist_append(headers, auth.c_str());

  auto write_cb = [](char* ptr, size_t size, size_t nmemb, void* ud) -> size_t {
    auto* state = static_cast<SseState*>(ud);
    const size_t n = size * nmemb;
    if (!state->OnData(ptr, n)) return 0;
    return n;
  };
  auto xfer_cb = [](void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
    auto* state = static_cast<SseState*>(ud);
    if (state->cancel != nullptr && state->cancel->load()) return 1;
    return 0;
  };

  // 注意：curl_easy_setopt 是可变参数 C 函数，lambda 对象不能直接传进去
  // （-O3 下会传成野指针，表现为 CURLE_WRITE_ERROR）。先退化成函数指针。
  size_t (*write_fn)(char*, size_t, size_t, void*) = write_cb;
  int (*xfer_fn)(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) = xfer_cb;

  const std::string url = JoinUrl(cfg.base_url, "/chat/completions");
  if (::getenv("SPEECH_AGENT_LLM_DEBUG") != nullptr) {
    std::fprintf(stderr, "[llm-debug] url=%s max_tokens=%d temp=%.2f key_len=%zu timeout=%d payload=%s\n",
                 url.c_str(), cfg.max_tokens, cfg.temperature, cfg.api_key.size(),
                 cfg.timeout_ms, payload.c_str());
  }
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.data());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.size()));
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_fn);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_fn);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &st);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(cfg.connect_timeout_ms));
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(cfg.timeout_ms));
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
  curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);

  const CURLcode rc = curl_easy_perform(curl);
  long http_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);

  const bool cancelled = (cancel != nullptr && cancel->load()) ||
                         rc == CURLE_ABORTED_BY_CALLBACK;

  // 非流式（或网关直接返回错误 JSON）时，整个 body 在 st.buf 里
  if (!st.buf.empty() && st.content_chunks == 0 && st.err.empty()) {
    // 尝试把整体当成普通 JSON 响应
    Json::Value v;
    Json::CharReaderBuilder b;
    std::unique_ptr<Json::CharReader> reader(b.newCharReader());
    std::string errs;
    if (reader->parse(st.buf.data(), st.buf.data() + st.buf.size(), &v, &errs) &&
        v.isObject()) {
      if (v.isMember("error")) {
        const Json::Value& e = v["error"];
        st.err = e.isObject() && e.isMember("message") ? e["message"].asString()
                                                       : Snippet(st.buf);
      } else if (v.isMember("choices") && v["choices"].isArray() &&
                 !v["choices"].empty()) {
        const Json::Value& m = v["choices"][0]["message"];
        if (m.isObject() && m.isMember("content") && m["content"].isString()) {
          const std::string text = m["content"].asString();
          if (!text.empty()) {
            st.full = text;
            ++st.content_chunks;
            if (on_delta) on_delta(text);
          }
          if (v.isMember("usage") && v["usage"].isObject()) {
            st.usage.prompt_tokens = v["usage"].get("prompt_tokens", 0).asInt();
            st.usage.completion_tokens = v["usage"].get("completion_tokens", 0).asInt();
            st.usage.has_usage = true;
          }
        }
      }
    }
  }

  if (full_text != nullptr) *full_text = st.full;
  if (usage != nullptr) *usage = st.usage;

  if (cancelled) {
    if (err != nullptr) *err = "cancelled";
    return false;
  }
  if (!st.err.empty()) return fail(st.err);
  if (rc != CURLE_OK) {
    return fail(std::string("网络错误：") + curl_easy_strerror(rc) +
                (http_code > 0 ? "（HTTP " + std::to_string(http_code) + "）" : ""));
  }
  if (http_code >= 400) {
    return fail("HTTP " + std::to_string(http_code) + "：" +
                (st.buf.empty() ? std::string("（网关没有返回内容，多半是上游暂时不可用）")
                                : Snippet(st.buf)));
  }
  if (st.content_chunks == 0 && st.full.empty()) {
    if (st.reasoning_chunks > 0) {
      return fail("模型只返回了思考过程，没有正文（可尝试关闭 thinking）");
    }
    return fail("模型没有返回内容");
  }
  return true;
}

bool LlmClient::ListModels(const std::string& base_url, const std::string& api_key,
                           std::vector<std::string>* out, std::string* err) {
  EnsureCurl();
  CURL* curl = curl_easy_init();
  if (curl == nullptr) {
    if (err != nullptr) *err = "curl_easy_init 失败";
    return false;
  }
  std::string body;
  struct curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Accept: application/json");
  if (!api_key.empty()) {
    const std::string auth = "Authorization: Bearer " + api_key;
    headers = curl_slist_append(headers, auth.c_str());
  }
  auto write_cb = [](char* ptr, size_t size, size_t nmemb, void* ud) -> size_t {
    auto* s = static_cast<std::string*>(ud);
    s->append(ptr, size * nmemb);
    return size * nmemb;
  };
  const std::string url = JoinUrl(base_url, "/models");
  size_t (*write_fn)(char*, size_t, size_t, void*) = write_cb;
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_fn);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 8000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 20000L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  const CURLcode rc = curl_easy_perform(curl);
  long http_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  if (rc != CURLE_OK) {
    if (err != nullptr) *err = std::string("网络错误：") + curl_easy_strerror(rc);
    return false;
  }
  if (http_code >= 400) {
    if (err != nullptr) *err = "HTTP " + std::to_string(http_code) + "：" + Snippet(body);
    return false;
  }
  Json::Value v;
  Json::CharReaderBuilder b;
  std::unique_ptr<Json::CharReader> reader(b.newCharReader());
  std::string errs;
  if (!reader->parse(body.data(), body.data() + body.size(), &v, &errs)) {
    if (err != nullptr) *err = "JSON 解析失败：" + errs;
    return false;
  }
  if (out != nullptr) {
    out->clear();
    if (v.isMember("data") && v["data"].isArray()) {
      for (const auto& m : v["data"]) {
        if (m.isObject() && m.isMember("id") && m["id"].isString()) {
          out->push_back(m["id"].asString());
        }
      }
    }
  }
  return true;
}

}  // namespace speech_agent_all
