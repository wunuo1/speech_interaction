// Copyright (c) 2024, D-Robotics.
//
// 唤醒词管理：厂商 bootstrap 把 res_identifier 写死成 "tdtd"，引擎只会加载
// res/ivw_3.17.12/tdtd/ 这一套资源。这里用「软链切换」的方式支持配置唤醒词：
//   res/ivw_3.17.12/tdtd        -> 当前选中的唤醒词资源目录（软链）
//   res/ivw_3.17.12/tdtd.orig   -> 原始的土豆土豆资源
// 换词只需改软链指向，然后重启进程（VTN 在 vtn_api_init 时一次性加载唤醒资源）。

#ifndef SPEECH_AGENT_ALL_WAKE_WORD_H_
#define SPEECH_AGENT_ALL_WAKE_WORD_H_

#include <string>
#include <vector>

namespace speech_agent_all {

struct WakeWordOption {
  std::string id;        ///< 资源目录名，如 "tdtd" / "xbxb"
  std::string text;      ///< 中文名（认识的给中文，不认识的回落成 id）
  bool has_path = false; ///< 目录里有 *.path（自定义唤醒词解码图，能直接切）
  bool current = false;  ///< 是否是当前软链指向的词
};

/** 唤醒词 id -> 中文名（不认识就原样返回 id）。 */
std::string WakeWordText(const std::string& id);

/** 拼音（VTN 事件里给的）-> 中文；未知的去掉连字符后原样返回。 */
std::string PrettyWakeKeyword(const std::string& pinyin);

/** 扫描 res/ivw_3.17.12 下可用的唤醒词。res_root 形如 "<pkg>/res/"。 */
std::vector<WakeWordOption> ListWakeWords(const std::string& res_root);

/** 把 res/ivw_3.17.12/tdtd 软链指向选中的唤醒词资源；id 为空按 tdtd 处理。 */
bool ApplyWakeWordLink(const std::string& res_root, const std::string& id,
                       std::string* active_id, std::string* err);

}  // namespace speech_agent_all

#endif  // SPEECH_AGENT_ALL_WAKE_WORD_H_
