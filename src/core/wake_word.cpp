// Copyright (c) 2024, D-Robotics.

#include "speech_agent/core/wake_word.h"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace speech_agent_all {
namespace {

std::string WithSlash(std::string s) {
  if (!s.empty() && s.back() != '/') s += '/';
  return s;
}

bool IsDir(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool ValidId(const std::string& id) {
  if (id.empty() || id.size() > 40) return false;
  for (char c : id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    if (!ok) return false;
  }
  return id.find("..") == std::string::npos;
}

bool HasPathFile(const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (!d) return false;
  bool found = false;
  while (struct dirent* e = readdir(d)) {
    const std::string name = e->d_name;
    if (name.size() > 5 && name.compare(name.size() - 5, 5, ".path") == 0) {
      found = true;
      break;
    }
  }
  closedir(d);
  return found;
}

std::string Normalize(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  bool last_space = true;
  for (char c : s) {
    char x = (c == '-' || c == '_') ? ' ' : c;
    if (x == ' ') {
      if (!last_space) out.push_back(' ');
      last_space = true;
    } else {
      out.push_back(x);
      last_space = false;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

}  // namespace

std::string WakeWordText(const std::string& id) {
  if (id == "tdtd") return "土豆土豆";
  if (id == "xbxb") return "小宝小宝";
  if (id == "xsxs") return "小赛小赛";
  if (id == "xmgj") return "小木管家";
  if (id == "jdgj") return "酒店管家";
  return id;
}

std::string PrettyWakeKeyword(const std::string& pinyin) {
  const std::string n = Normalize(pinyin);
  if (n == "tu3 dou4 tu3 dou4") return "土豆土豆";
  if (n == "xiao3 bao3 xiao3 bao3") return "小宝小宝";
  if (n == "di4 gua1 di4 gua1") return "地瓜地瓜";
  if (n == "xiao3 sai4 xiao3 sai4") return "小赛小赛";
  if (n == "jiu3 dian4 guan3 jia1") return "酒店管家";
  if (n == "xiao3 mu4 guan3 jia1") return "小木管家";
  return pinyin;
}

std::vector<WakeWordOption> ListWakeWords(const std::string& res_root) {
  std::vector<WakeWordOption> out;
  const std::string ivw = WithSlash(res_root) + "ivw_3.17.12/";
  DIR* d = opendir(ivw.c_str());
  if (!d) return out;
  while (struct dirent* e = readdir(d)) {
    std::string name = e->d_name;
    if (name.empty() || name[0] == '.') continue;
    if (name == "tdtd") continue;  // 软链，统一用 tdtd.orig / 当前目标代表
    const std::string dir = ivw + name;
    if (!IsDir(dir)) continue;
    std::string id = name;
    if (id == "tdtd.orig") id = "tdtd";
    if (std::any_of(out.begin(), out.end(),
                    [&](const WakeWordOption& o) { return o.id == id; })) {
      continue;
    }
    WakeWordOption o;
    o.id = id;
    o.text = WakeWordText(id);
    o.has_path = HasPathFile(dir);
    out.push_back(o);
  }
  closedir(d);
  // 认识的词排前面，其余按 id 排序
  std::sort(out.begin(), out.end(), [](const WakeWordOption& a, const WakeWordOption& b) {
    const bool ka = a.text != a.id, kb = b.text != b.id;
    if (ka != kb) return ka;
    return a.id < b.id;
  });
  return out;
}

bool ApplyWakeWordLink(const std::string& res_root, const std::string& id_in,
                       std::string* active_id, std::string* err) {
  const std::string id = id_in.empty() ? "tdtd" : id_in;
  if (!ValidId(id)) {
    if (err) *err = "唤醒词 id 不合法：" + id;
    return false;
  }
  const std::string ivw = WithSlash(res_root) + "ivw_3.17.12/";
  const std::string td = ivw + "tdtd";
  const std::string orig = ivw + "tdtd.orig";
  const std::string target = (id == "tdtd") ? "tdtd.orig" : id;

  struct stat st;
  // 首次运行：把真正的 tdtd 目录改名成 tdtd.orig，之后 tdtd 永远是软链
  if (lstat(td.c_str(), &st) == 0 && !S_ISLNK(st.st_mode)) {
    if (lstat(orig.c_str(), &st) == 0) {
      if (err) *err = "tdtd 和 tdtd.orig 同时存在，请先整理 " + ivw;
      return false;
    }
    if (rename(td.c_str(), orig.c_str()) != 0) {
      if (err) *err = "重命名 tdtd 失败：" + std::string(std::strerror(errno));
      return false;
    }
  }

  if (!IsDir(ivw + target)) {
    if (err) *err = "找不到唤醒词资源：" + ivw + target;
    return false;
  }

  char cur[512] = {0};
  const ssize_t n = readlink(td.c_str(), cur, sizeof(cur) - 1);
  if (n > 0 && std::string(cur) == target) {
    if (active_id) *active_id = id;
    return true;
  }
  unlink(td.c_str());
  if (symlink(target.c_str(), td.c_str()) != 0) {
    if (err) *err = "创建软链失败：" + std::string(std::strerror(errno));
    return false;
  }
  if (active_id) *active_id = id;
  return true;
}

}  // namespace speech_agent_all
