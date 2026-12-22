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
//
// 文本编码兜底：识别 SDK 偶尔会给出 GBK 字节（例如 "然说" 的 GBK 是
// C8 BB CB B5，按 UTF-8 解码会变成 "Ȼ˵"）。这里做一次判定 + 转码，
// 保证打印到终端/网页、以及拼句时都是 UTF-8。

#ifndef SPEECH_AGENT_ASR_TEXT_UTILS_H_
#define SPEECH_AGENT_ASR_TEXT_UTILS_H_

#include <iconv.h>

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace speech_agent_asr {

namespace text_utils_detail {

/** 是否为合法 UTF-8（严格校验，不接受超长编码/代理区/越界）。 */
inline bool IsValidUtf8(const std::string& s) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data());
  const size_t n = s.size();
  size_t i = 0;
  while (i < n) {
    const unsigned char c = p[i];
    size_t len = 0;
    unsigned int cp = 0;
    if (c < 0x80) {
      i += 1;
      continue;
    } else if ((c & 0xE0) == 0xC0) {
      len = 2;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + len > n) return false;
    for (size_t k = 1; k < len; ++k) {
      const unsigned char cc = p[i + k];
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
        (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += len;
  }
  return true;
}

/** 文本是否“像正常中文/英文”：有汉字，或者纯 ASCII。 */
inline bool LooksPlausible(const std::string& s) {
  size_t i = 0;
  bool has_cjk = false;
  bool has_ascii = false;
  bool has_odd = false;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data());
  const size_t n = s.size();
  while (i < n) {
    const unsigned char c = p[i];
    if (c < 0x80) {
      if (c >= 0x20) has_ascii = true;
      i += 1;
      continue;
    }
    size_t len = 0;
    unsigned int cp = 0;
    if ((c & 0xE0) == 0xC0) {
      len = 2;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
      cp = c & 0x07;
    } else {
      has_odd = true;
      break;
    }
    if (i + len > n) {
      has_odd = true;
      break;
    }
    for (size_t k = 1; k < len; ++k) cp = (cp << 6) | (p[i + k] & 0x3F);
    // CJK 统一表意文字 + 中文标点
    if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
        (cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFF00 && cp <= 0xFFEF)) {
      has_cjk = true;
    } else if (cp > 0xFF) {
      has_odd = true;
    }
    i += len;
  }
  if (has_cjk) return true;
  return has_ascii && !has_odd;
}

/** GBK -> UTF-8；失败返回空串。 */
inline std::string GbkToUtf8(const std::string& in) {
  iconv_t cd = iconv_open("UTF-8", "GBK");
  if (cd == reinterpret_cast<iconv_t>(-1)) return std::string();

  std::string out;
  std::vector<char> inbuf(in.begin(), in.end());
  char* inptr = inbuf.data();
  size_t inleft = inbuf.size();
  char buf[512];

  while (inleft > 0) {
    char* outptr = buf;
    size_t outleft = sizeof(buf);
    size_t ret = iconv(cd, &inptr, &inleft, &outptr, &outleft);
    out.append(buf, sizeof(buf) - outleft);
    if (ret == static_cast<size_t>(-1)) {
      if (errno == E2BIG) continue;
      iconv_close(cd);
      return std::string();
    }
  }
  iconv_close(cd);
  return out;
}

}  // namespace text_utils_detail

/**
 * 归一化成 UTF-8：合法且像正常文本就原样返回；否则按 GBK 重解一次；
 * 都解不出来就返回空串（宁可不显示，也不打印乱码）。
 */
inline std::string NormalizeUtf8(const std::string& text) {
  if (text.empty()) return text;
  using namespace text_utils_detail;
  if (IsValidUtf8(text) && LooksPlausible(text)) return text;

  const std::string converted = GbkToUtf8(text);
  if (!converted.empty() && IsValidUtf8(converted) && LooksPlausible(converted)) {
    return converted;
  }
  if (IsValidUtf8(text)) return text;
  return std::string();
}

}  // namespace speech_agent_asr

#endif  // SPEECH_AGENT_ASR_TEXT_UTILS_H_
