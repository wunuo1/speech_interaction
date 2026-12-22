#pragma once

#include <cstdint>
#include <string>
#include <vector>

/** 与具体业务无关的小工具：文本规整、时间戳、JSON 转义。 */
namespace speech_agent_all {

/** 去掉空白和中英文标点，用来比较“一句话是不是命令词” */
std::string SqueezeSpaces(const std::string& s);

/** 读 res/cmd_word/cmd_word.json 的命令词文本（和引擎用的是同一份） */
std::vector<std::string> LoadCommandWords(const std::string& res_root);

int64_t NowNs();
std::string NowString();

/** 一句话的有效字数：去掉空白和中英文标点后剩下几个字 */
int UtteranceChars(const std::string& in);

/** 少于这个字数的识别结果按“单个词/尾音”丢弃（2 字及以下：谢谢、北京、嗯啊 都不进对话）。
    3 字以上（广州有什么、介绍一下北京）算一句话，照常进对话。 */
constexpr int kMinUtteranceChars = 3;

/** 去掉句首的唤醒词（ASR 有时会把唤醒词也转写进来） */
std::string StripLeadingWakeWord(const std::string& text, const std::string& wake_text);

/**
 * 判断一句话是不是“全是命令词”，是则返回 true 并把命中的词依次填进 hits。
 *
 * 为什么要它：以前只做“整句 == 某个命令词”的精确比较，于是
 *   · 连说好几个（“向后退向右转向前走”）、
 *   · ASR 同音字（“地方地瓜啊” ← “地瓜地瓜”）、
 *   · 词后面挂语气词（“向前走吧”）
 * 全都匹配不上，被当成一句话送进大模型，聊天框里就冒出用户和助手的对话。
 * 这里按字符扫描、允许 1 个同音字（命令词 ≥3 字时）和语气词，
 * 只有**整句都被命令词吃干净**才算命令，句子里掺了别的话就照常走对话。
 */
bool MatchCommandWords(const std::string& text, const std::vector<std::string>& words,
                       std::vector<std::string>* hits = nullptr);

/**
 * ASR 把唤醒词听错时的粗判：字数和唤醒词相差不超过 1，且一半以上的字相同。
 * 例：「土豆土豆」被听成「土的土豆」「土逗土豆」→ true；「几点了」「第八地瓜」→ false。
 * 用在“唤醒词事件刚触发，这一句又认不出唤醒词”的场景，把唤醒词那一句整句丢掉。
 */
bool LooksLikeWakeWord(const std::string& text, const std::string& wake_text);

/**
 * 一句话是不是“像某个命令词”（唤醒词相似规则的批量版，字数允许比命令词多 2 个）。
 * 用来兜住 ASR 把命令词听错、而引擎那边又没报事件的场景：“地瓜地瓜”→“第八地瓜”。
 */
bool LooksLikeAnyCommandWord(const std::string& text, const std::vector<std::string>& words);

std::string JsonEscape(const std::string& in);

}  // namespace speech_agent_all
