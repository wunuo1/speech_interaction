#include "speech_agent/common/text_util.h"

#include <json/json.h>

#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

namespace speech_agent_all {

/** 去掉空白和标点后比较，用来判断一句话是不是命令词 */
std::string SqueezeSpaces(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    if (c == ',' || c == '.' || c == '!' || c == '?' || c == ';' || c == ':' ||
        c == '\'' || c == '"') {
      continue;
    }
    if (static_cast<unsigned char>(c) >= 0x80) {
      // 中文标点：，。！？；：、“”‘’（）《》
      static const char* kPunct[] = {"\xEF\xBC\x8C", "\xE3\x80\x82", "\xEF\xBC\x81",
                                     "\xEF\xBC\x9F", "\xEF\xBC\x9B", "\xEF\xBC\x9A",
                                     "\xE3\x80\x81", "\xE2\x80\x9C", "\xE2\x80\x9D",
                                     "\xE2\x80\x98", "\xE2\x80\x99", "\xEF\xBC\x88",
                                     "\xEF\xBC\x89"};
      bool skip = false;
      for (const char* p : kPunct) {
        if (s.compare(i, std::strlen(p), p) == 0) {
          i += std::strlen(p) - 1;
          skip = true;
          break;
        }
      }
      if (skip) continue;
    }
    out.push_back(c);
  }
  return out;
}

/** 读 res/cmd_word/cmd_word.json 的命令词文本（和引擎用的是同一份） */
std::vector<std::string> LoadCommandWords(const std::string& res_root) {
  std::vector<std::string> out;
  const std::string path = res_root + "cmd_word/cmd_word.json";
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return out;
  std::string text;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
  std::fclose(f);
  Json::Value root;
  Json::CharReaderBuilder b;
  std::unique_ptr<Json::CharReader> reader(b.newCharReader());
  std::string errs;
  if (reader->parse(text.data(), text.data() + text.size(), &root, &errs) &&
      root.isObject() && root["cmd_word"].isArray()) {
    for (const auto& it : root["cmd_word"]) {
      const std::string t = it.get("text", "").asString();
      if (!t.empty()) out.push_back(SqueezeSpaces(t));
    }
  }
  return out;
}

int64_t NowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::string NowString() {
  auto now = std::chrono::system_clock::now();
  auto sec = std::chrono::system_clock::to_time_t(now);
  long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                 now.time_since_epoch()).count() % 1000;
  std::tm t = *std::localtime(&sec);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03ld",
                t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min,
                t.tm_sec, ms);
  return std::string(buf);
}

/* 一句话的有效字数：去掉空白和中英文标点后剩下几个字。
   ASR 偶尔会把噪声/尾音识别成单字（“的”“啊”“嗯”），这种一律丢掉：
   不显示到对话窗口、不提交给大模型、也不拿它去打断朗读。 */
int UtteranceChars(const std::string& in) {
  static const char* kPunct[] = {
      "。", "，", "、", "！", "？", "；", "：", "“", "”", "‘", "’", "（", "）",
      "《", "》", "【", "】", "…", "—", "·", "－", "～",
      ".", ",", "!", "?", ";", ":", "\"", "'", "(", ")", "[", "]", "-", "_",
      " ", "\t", "\n", "\r"};
  std::string t = in;
  for (const char* p0 : kPunct) {
    const size_t n = std::strlen(p0);
    size_t pos;
    while ((pos = t.find(p0)) != std::string::npos) t.erase(pos, n);
  }
  int n = 0;
  for (size_t i = 0; i < t.size();) {
    const unsigned char c = static_cast<unsigned char>(t[i]);
    if (c < 0x80) { ++n; i += 1; }
    else {
      const int len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : 2;
      i += static_cast<size_t>(len);
      ++n;
    }
  }
  return n;
}


namespace {

/** 按 UTF-8 码点切成“字”。 */
std::vector<std::string> SplitChars(const std::string& s) {
  std::vector<std::string> out;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    size_t len = (c < 0x80) ? 1 : (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : 2;
    if (i + len > s.size()) len = s.size() - i;
    out.push_back(s.substr(i, len));
    i += len;
  }
  return out;
}

/** 按“字”算编辑距离；只用来比较几个字长的唤醒词前缀，DP 足够。 */
size_t CharEditDistance(const std::vector<std::string>& a,
                        const std::vector<std::string>& b) {
  std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
  for (size_t j = 0; j <= b.size(); ++j) prev[j] = j;
  for (size_t i = 1; i <= a.size(); ++i) {
    cur[0] = i;
    for (size_t j = 1; j <= b.size(); ++j) {
      const size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
      cur[j] = std::min(std::min(prev[j] + 1, cur[j - 1] + 1), prev[j - 1] + cost);
    }
    prev.swap(cur);
  }
  return prev[b.size()];
}

}  // namespace

/**
 * 去掉句首的唤醒词（开启唤醒门控时，ASR 常把唤醒词也转写进来）。
 *
 * 除了完全相等，还要容忍“差一个字”：实测说“土豆土豆今天天气怎么样”，ASR 给出的是
 * “豆土豆今天天气怎么样”（少听了第一个“土”），按精确前缀比会剥不掉，于是整句带着
 * 唤醒词进对话，或者被唤醒门控当成“未唤醒”整句丢掉——两种都错。这里改成按字算
 * 编辑距离，长度允许 ±1、距离 ≤1 就算命中，把这一截剥掉，后面的话原样保留。
 */
std::string StripLeadingWakeWord(const std::string& text,
                                 const std::string& wake_text) {
  const char* kWake[] = {wake_text.c_str(), "土豆土豆", "地瓜地瓜", "小宝小宝"};
  // 先去掉空白/中英文标点再比前缀：ASR 经常给“土 豆 土 豆”“土豆、土豆。”这种
  // 带分隔的形式，直接按字节比前缀会漏掉。
  const std::string compact = SqueezeSpaces(text);
  const std::vector<std::string> chars = SplitChars(compact);
  for (const char* w : kWake) {
    const std::string wc = SqueezeSpaces(w);
    const std::vector<std::string> wchars = SplitChars(wc);
    const size_t L = wchars.size();
    if (L == 0 || L < 2 || chars.size() < L - 1) continue;
    /* 0) 连喊两遍（“土豆土豆土豆今天…”）：精确比 2×L 个字的头，整段剥掉 */
    if (chars.size() >= 2 * L) {
      bool same = true;
      for (size_t i = 0; i < 2 * L && same; ++i) same = (chars[i] == wchars[i % L]);
      if (same) {
        std::string rest;
        for (size_t i = 2 * L; i < chars.size(); ++i) rest += chars[i];
        return rest;
      }
    }
    /* 1) 单个唤醒词：长度 ±1、编辑距离 ≤1 都算命中（“豆土豆”“土逗土豆”）；
          同样命中时取更短的那一截——多算一个字会把后面的话吃掉（“土豆土今”）。 */
    size_t best_n = 0, best_d = 99;
    for (size_t n = (L > 1 ? L - 1 : 1); n <= L + 1 && n <= chars.size(); ++n) {
      const std::vector<std::string> head(chars.begin(), chars.begin() + n);
      const size_t d = CharEditDistance(head, wchars);
      if (d > 1) continue;
      if (d < best_d || (d == best_d && n < best_n)) {
        best_d = d;
        best_n = n;
      }
    }
    if (best_n != 0) {
      std::string rest;
      for (size_t i = best_n; i < chars.size(); ++i) rest += chars[i];
      return rest;
    }
  }
  return text;
}

namespace {

/** 按 UTF-8 码点切成“字”，命令词匹配都是按字比，不能按字节比。 */
std::vector<std::string> Utf8Chars(const std::string& s) {
  std::vector<std::string> out;
  out.reserve(s.size() / 2);
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    size_t len = (c < 0x80) ? 1 : (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : 2;
    if (i + len > s.size()) len = s.size() - i;
    out.push_back(s.substr(i, len));
    i += len;
  }
  return out;
}

/** 语气词：命令词后面常被 ASR 带出来（“向前走吧”“停止运动啊”），不算内容。 */
bool IsFillerChar(const std::string& ch) {
  static const char* kFiller[] = {"啊", "呀", "吧", "呢", "啦", "了", "的", "哈",
                                  "嘛", "哦", "噢", "喔", "哇", "嘞", "咯", "嗯",
                                  "一", "下"};   // “向左转一下”
  for (const char* f : kFiller) {
    if (ch == f) return true;
  }
  return false;
}

}  // namespace

bool MatchCommandWords(const std::string& text, const std::vector<std::string>& words,
                       std::vector<std::string>* hits) {
  const std::string compact = SqueezeSpaces(text);
  if (compact.empty() || words.empty()) return false;
  const std::vector<std::string> chars = Utf8Chars(compact);
  std::vector<std::vector<std::string>> wchars;
  std::vector<std::string> texts;   // 和 wchars 一一对应（跳过空词）
  for (const auto& w : words) {
    const std::vector<std::string> c = Utf8Chars(w);
    if (c.empty()) continue;
    wchars.push_back(c);
    texts.push_back(w);
  }
  if (wchars.empty()) return false;
  std::vector<size_t> order(wchars.size());
  for (size_t i = 0; i < order.size(); ++i) order[i] = i;
  // 长词优先：“向前走”先于“向前”，避免短词把长词吃掉
  std::sort(order.begin(), order.end(),
            [&](size_t a, size_t b) { return wchars[a].size() > wchars[b].size(); });

  std::vector<size_t> matched;   // 先攒着，整句都对上才写回 hits
  size_t i = 0;
  while (i < chars.size()) {
    if (IsFillerChar(chars[i])) {   // 语气词/停顿
      ++i;
      continue;
    }
    int pick = -1;
    // 第一轮只认完全相同的：否则“向右转”会被“向左转”的同音容错抢走（实测过错）
    for (size_t k : order) {
      const std::vector<std::string>& w = wchars[k];
      if (w.size() > chars.size() - i) continue;
      bool same = true;
      for (size_t j = 0; j < w.size(); ++j) {
        if (chars[i + j] != w[j]) { same = false; break; }
      }
      if (same) { pick = static_cast<int>(k); break; }
    }
    // 第二轮才放宽：3 字以上的词允许差一个字（实测“地瓜地瓜”被识别成“地方地瓜啊”）
    if (pick < 0) {
      for (size_t k : order) {
        const std::vector<std::string>& w = wchars[k];
        if (w.size() < 3 || w.size() > chars.size() - i) continue;
        size_t diff = 0;
        for (size_t j = 0; j < w.size() && diff <= 1; ++j) {
          if (chars[i + j] != w[j]) ++diff;
        }
        if (diff == 1) { pick = static_cast<int>(k); break; }
      }
    }
    if (pick < 0) return false;   // 冒出命令词以外的字：不是纯命令，照常走对话
    matched.push_back(static_cast<size_t>(pick));
    i += wchars[static_cast<size_t>(pick)].size();
  }
  if (matched.empty()) return false;
  if (hits != nullptr) {
    for (size_t k : matched) hits->push_back(texts[k]);
  }
  return true;
}


bool LooksLikeWakeWord(const std::string& text, const std::string& wake_text) {
  const std::vector<std::string> a = Utf8Chars(SqueezeSpaces(text));
  const std::vector<std::string> b = Utf8Chars(SqueezeSpaces(wake_text));
  if (a.empty() || b.empty()) return false;
  const size_t la = a.size(), lb = b.size();
  if (la + 1 < lb || lb + 1 < la) return false;   // 字数差超过 1：不是同一个词
  const size_t n = std::min(la, lb);
  size_t same = 0;
  for (size_t i = 0; i < n; ++i) {
    if (a[i] == b[i]) ++same;
  }
  return same * 2 >= n;   // 一半以上的字相同
}

bool LooksLikeAnyCommandWord(const std::string& text, const std::vector<std::string>& words) {
  const size_t n_text = Utf8Chars(SqueezeSpaces(text)).size();
  for (const auto& w : words) {
    const size_t n_word = Utf8Chars(SqueezeSpaces(w)).size();
    if (n_text == 0) return false;
    if (n_text > n_word + 2) continue;   // 比命令词长出太多：那是别的话
    if (LooksLikeWakeWord(text, w)) return true;
  }
  return false;
}

std::string JsonEscape(const std::string& in) {
  std::string out;
  out.reserve(in.size() + 8);
  for (unsigned char c : in) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

}  // namespace speech_agent_all
