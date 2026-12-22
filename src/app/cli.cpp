#include "speech_agent/app/cli.h"

#include <alsa/asoundlib.h>
#include <cstdio>
#include <cstring>

#include "speech_agent/audio/alsa_capture.h"

namespace speech_agent_all {

void PrintUsage(const char* argv0) {
  std::printf(
      "speech_chat_demo - 录音前端(唤醒/命令词/DOA/VAD) + 免唤醒 ASR + deepseek-flash 对话 + TTS\n"
      "\n"
      "用法: %s [选项]\n"
      "\n"
      "音频前端:\n"
      "  --mic NAME          采集设备，默认 plughw:0,1\n"
      "  --mic-type TYPE     6mic | 4mic，默认 6mic\n"
      "  --res PATH          音频资源根（含 res/、lib/），默认自动探测\n"
      "  --vad-eos MS        板端 VAD 后端点超时，默认跟随启动时停顿配置\n"
      "  --vad-endpoint      实时用板端 VAD BOS/SPEECH_FINISH 判起止（默认）\n"
      "  --energy-endpoint   实时改用能量判起止；离线 WAV 始终用能量\n"
      "  --doa-radians       引擎 DOA 输出为弧度时强制换算（默认自动判断）\n"
      "\n"
      "识别（免唤醒）:\n"
      "  --asr-res PATH      ASR 资源根，默认 <包>/asr_res 或 /opt/tros/...\n"
      "  --asr-source SRC    auto | raw | engine | vad，默认 auto（4mic 支持连续 AEC）\n"
      "  --asr-silence MS    静音多久断句，默认 500\n"
      "  --asr-preroll MS    句首回溯，默认 240\n"
      "  --asr-min MS        最短语音，默认 300\n"
      "  --asr-max MS        一句话最长，默认 10000\n"
      "  --asr-threshold DB  高于底噪多少 dB 算人声，默认 9\n"
      "  --asr-reuse         复用同一个识别会话（默认；新 SDK 每句 create 很慢）\n"
      "  --no-asr-reuse      关闭会话复用（仅排查用，每句 destroy/重建）\n"
      "  --asr-profile       打印 SDK 每次回调的原始分段（排查串句/修订用）\n"
      "  --no-asr            关闭识别（只跑音频前端 + 网页）\n"
      "\n"
      "合成:\n"
      "  --tts-res PATH      TTS 资源根，默认 <包>/tts_res 或 /opt/tros/...\n"
      "  --tts-voice NAME    音色，默认 x_yezi_cpu5_10\n"
      "  --volume N          软件音量 0~100，默认 90\n"
      "  --dac-volume N      硬件 DAC 音量 0~255（192 = 0 dB）\n"
      "  --no-tts            关闭合成（只出文字）\n"
      "\n"
      "大模型（默认 deepseek-flash，配置见 config/llm.json）:\n"
      "  --llm-url URL       OpenAI 兼容地址，默认 https://ai-api.d-robotics.cc/v1\n"
      "  --llm-key KEY       API Key（也可用 $DEEPSEEK_API_KEY）\n"
      "  --llm-model NAME    模型名，默认 deepseek-flash\n"
      "  --system-prompt S   系统提示词\n"
      "  --auto-speak 0|1    回复是否自动朗读，默认 1\n"
      "  --wake-gate 0|1     对话必须先喊唤醒词（唤醒后一段时间免唤醒），默认 0\n"
      "  --say \"文本\"        离线把一句话合成到 wav（配 --say-out，不占声卡）\n"
      "  --wake-window SEC   唤醒后的连续对话窗口，默认 10 秒\n"
      "  --wake-word ID      唤醒词资源 id（res/ivw_3.17.12/<id>，如 tdtd/xbxb），重启生效\n"
      "\n"
      "网页/运行:\n"
      "  --web-port PORT     默认 8080（0 或 --no-web 关闭）\n"
      "  --web-addr ADDR     默认 0.0.0.0\n"
      "  --web-debug         允许 POST /api/event 注入假事件\n"
      "  --duration SEC      运行指定秒数后退出\n"
      "  --wav FILE          离线：把 wav(16k/mono/PCM16) 当麦克风输入，跑完整对话\n"
      "  --selftest          自检：TTS 合成 wav → ASR 识别 → 大模型回答（不占麦克风）\n"
      "  --list-devices      列出可用的采集设备\n"
      "  --list-voices       列出 TTS 音色\n"
      "  --quiet             少打印\n"
      "  -h, --help          显示帮助\n",
      argv0);
}

void ListCaptureDevices() {
  void** hints = nullptr;
  int err = snd_device_name_hint(-1, "pcm", &hints);
  if (err != 0) {
    std::fprintf(stderr, "snd_device_name_hint failed: %s\n", snd_strerror(err));
    return;
  }
  std::printf("可用的 PCM 设备（支持录音的）：\n");
  for (void** h = hints; *h != nullptr; ++h) {
    char* name = snd_device_name_get_hint(*h, "NAME");
    char* desc = snd_device_name_get_hint(*h, "DESC");
    char* ioid = snd_device_name_get_hint(*h, "IOID");
    if (name != nullptr && (ioid == nullptr || std::strcmp(ioid, "Input") == 0)) {
      std::printf("  %-28s %s\n", name, desc != nullptr ? desc : "");
    }
    if (name != nullptr) free(name);
    if (desc != nullptr) free(desc);
    if (ioid != nullptr) free(ioid);
  }
  snd_device_name_free_hint(hints);
  std::printf("\n麦克风阵列通常形如 hw:0,1 / plughw:0,1（cat /proc/asound/cards 查看序号）\n");
}

/** 读 16k/mono/S16_LE 的 wav。 */

}  // namespace speech_agent_all
