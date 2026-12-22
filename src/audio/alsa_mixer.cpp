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

#include "speech_agent/audio/alsa_mixer.h"

#include <alsa/asoundlib.h>
#include <sys/wait.h>

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace speech_agent_tts {
namespace {

struct MixerHandle {
  snd_mixer_t* mixer = nullptr;
  snd_mixer_elem_t* elem = nullptr;

  ~MixerHandle() {
    if (mixer != nullptr) snd_mixer_close(mixer);
  }
};

/** 优先精确匹配 “DAC Playback Volume”，其次名字里带 DAC 的，最后任意播放音量控件。 */
snd_mixer_elem_t* FindDacElement(snd_mixer_t* mixer) {
  snd_mixer_elem_t* with_dac = nullptr;
  snd_mixer_elem_t* any = nullptr;
  for (snd_mixer_elem_t* e = snd_mixer_first_elem(mixer); e != nullptr;
       e = snd_mixer_elem_next(e)) {
    if (!snd_mixer_selem_is_active(e)) continue;
    if (!snd_mixer_selem_has_playback_volume(e)) continue;
    const char* n = snd_mixer_selem_get_name(e);
    if (n == nullptr) continue;
    if (std::strcmp(n, "DAC Playback Volume") == 0) return e;
    if (with_dac == nullptr && std::strstr(n, "DAC") != nullptr) with_dac = e;
    if (any == nullptr) any = e;
  }
  return with_dac != nullptr ? with_dac : any;
}

int OpenDac(int card, MixerHandle* h, std::string* err) {
  if (snd_mixer_open(&h->mixer, 0) < 0) {
    if (err) *err = "snd_mixer_open 失败";
    return -EIO;
  }
  const std::string dev = "hw:" + std::to_string(card);
  if (snd_mixer_attach(h->mixer, dev.c_str()) < 0) {
    if (err) *err = "打不开 " + dev + " 的 mixer";
    return -EIO;
  }
  if (snd_mixer_selem_register(h->mixer, nullptr, nullptr) < 0) {
    if (err) *err = "snd_mixer_selem_register 失败";
    return -EIO;
  }
  if (snd_mixer_load(h->mixer) < 0) {
    if (err) *err = "snd_mixer_load 失败";
    return -EIO;
  }
  h->elem = FindDacElement(h->mixer);
  if (h->elem == nullptr) {
    if (err) *err = dev + " 上没有 DAC 播放音量控件";
    return -ENOENT;
  }
  return 0;
}

int ReadChannelVolume(snd_mixer_elem_t* e, long* out) {
  if (snd_mixer_selem_has_playback_channel(e, SND_MIXER_SCHN_FRONT_LEFT)) {
    return snd_mixer_selem_get_playback_volume(e, SND_MIXER_SCHN_FRONT_LEFT, out);
  }
  return snd_mixer_selem_get_playback_volume(e,
                                             (snd_mixer_selem_channel_id_t)0,
                                             out);
}

}  // namespace

int AlsaCardFromDevice(const std::string& device) {
  for (const char* prefix : {"plughw:", "hw:"}) {
    size_t pos = device.find(prefix);
    if (pos == std::string::npos) continue;
    const char* p = device.c_str() + pos + std::strlen(prefix);
    return std::atoi(p);
  }
  return 0;
}

DacVolumeInfo ReadDacVolume(int card) {
  DacVolumeInfo info;
  info.card = card;

  MixerHandle h;
  int rc = OpenDac(card, &h, &info.error);
  if (rc != 0) return info;

  long v = 0;
  if (ReadChannelVolume(h.elem, &v) < 0) {
    info.error = "读取音量失败";
    return info;
  }
  long vmin = 0, vmax = 255;
  snd_mixer_selem_get_playback_volume_range(h.elem, &vmin, &vmax);

  info.value = static_cast<int>(v);
  info.min = static_cast<int>(vmin);
  info.max = static_cast<int>(vmax);
  info.name = snd_mixer_selem_get_name(h.elem);

  long db = 0;
  if (snd_mixer_selem_get_playback_dB(h.elem, SND_MIXER_SCHN_FRONT_LEFT, &db) >= 0) {
    info.db = static_cast<double>(db) / 100.0;
  } else {
    long dmin = 0, dmax = 0;
    if (snd_mixer_selem_get_playback_dB_range(h.elem, &dmin, &dmax) >= 0 &&
        vmax > vmin) {
      info.db = (static_cast<double>(dmin) +
                 (v - vmin) * (static_cast<double>(dmax) - dmin) / (vmax - vmin)) /
                100.0;
    }
  }
  info.ok = true;
  return info;
}

int WriteDacVolume(int card, int value) {
  MixerHandle h;
  std::string err;
  int rc = OpenDac(card, &h, &err);
  if (rc != 0) return rc;

  long vmin = 0, vmax = 255;
  snd_mixer_selem_get_playback_volume_range(h.elem, &vmin, &vmax);
  if (value < vmin) value = static_cast<int>(vmin);
  if (value > vmax) value = static_cast<int>(vmax);

  if (snd_mixer_selem_set_playback_volume_all(h.elem, value) < 0) {
    return -EIO;
  }
  return 0;
}

int UnmuteAdcCapture(int card) {
  MixerHandle h;
  std::string err;
  if (OpenDac(card, &h, &err) != 0) return -EIO;
  int changed = 0;
  for (snd_mixer_elem_t* e = snd_mixer_first_elem(h.mixer); e != nullptr;
       e = snd_mixer_elem_next(e)) {
    const char* name = snd_mixer_selem_get_name(e);
    if (name == nullptr || std::strncmp(name, "ADC", 3) != 0) continue;
    if (std::strstr(name, "_MUTE") == nullptr) continue;
    if (snd_mixer_selem_has_playback_switch(e)) {
      int cur = 1;
      if (snd_mixer_selem_get_playback_switch(e, SND_MIXER_SCHN_MONO, &cur) == 0 && cur != 0) {
        snd_mixer_selem_set_playback_switch_all(e, 0);
        ++changed;
      }
    } else if (snd_mixer_selem_has_capture_switch(e)) {
      int cur = 1;
      if (snd_mixer_selem_get_capture_switch(e, SND_MIXER_SCHN_MONO, &cur) == 0 && cur != 0) {
        snd_mixer_selem_set_capture_switch_all(e, 0);
        ++changed;
      }
    }
  }
  return changed;
}

int PersistAlsaState(int card) {
  const std::string cmd =
      "alsactl store " + std::to_string(card) + " >/dev/null 2>&1";
  int rc = std::system(cmd.c_str());
  if (rc == -1) return -errno;
  if (WIFEXITED(rc)) return WEXITSTATUS(rc) == 0 ? 0 : -EIO;
  return -EIO;
}

}  // namespace speech_agent_tts
