#pragma once
#include <cstdint>

namespace speech_agent_audio {
// 仅统计正在采集的 PCM；每个采集线程独立，不拥有设备或音频副本。
class MicProbe {
 public:
  explicit MicProbe(int microphones) : microphones_(microphones) {}
  void Observe(const int16_t* pcm, int frames);
 private:
  void Report();
  const int microphones_;
  int skip_ = 6400;  // 只跳过统计，不丢弃送入引擎的开头
  int count_ = 0;
  int last_status_ = -1;
  int64_t sum_[8]{};
  int64_t power_[8]{};
};
}  // namespace speech_agent_audio
