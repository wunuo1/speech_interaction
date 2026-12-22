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
// 直接读写 ALSA mixer 里的 “DAC Playback Volume”（板载 ES8156）。
// 网页上的“硬件音量”滑杆和 scripts/audio_volume.sh 走的是同一个控件。

#ifndef SPEECH_AGENT_TTS_ALSA_MIXER_H_
#define SPEECH_AGENT_TTS_ALSA_MIXER_H_

#include <string>

namespace speech_agent_tts {

struct DacVolumeInfo {
  bool ok = false;
  int card = -1;
  int value = 0;
  int min = 0;
  int max = 255;
  double db = 0.0;
  std::string name;
  std::string error;
};

/** "plughw:0,0" / "hw:1,0" / "default" → 声卡号（默认 0）。 */
int AlsaCardFromDevice(const std::string& device);

DacVolumeInfo ReadDacVolume(int card);

/** 成功返回 0，否则返回负 errno。value 会按控件范围截断。 */
int WriteDacVolume(int card, int value);

/** 把 ES7210 的 ADC1..4_MUTE 全部取消静音（部分固件开机默认静音，采集会全是 0）。
 *  返回这次真正被打开的控件数，失败返回负 errno。 */
int UnmuteAdcCapture(int card);

/** alsactl store <card>，把当前音量写进 /var/lib/alsa/asound.state。 */
int PersistAlsaState(int card);

}  // namespace speech_agent_tts

#endif  // SPEECH_AGENT_TTS_ALSA_MIXER_H_
