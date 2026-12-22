#include "speech_agent/audio/mic_probe.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace speech_agent_audio {
void MicProbe::Observe(const int16_t* pcm, int frames) {
  for (int i = 0; i < frames; ++i) {
    if (skip_ > 0) { --skip_; continue; }
    for (int c = 0; c < 8; ++c) {
      const int64_t v = pcm[8 * i + c];
      sum_[c] += v;
      power_[c] += v * v;
    }
    if (++count_ == 16000) Report();
  }
}

void MicProbe::Report() {
  double db[8];
  int zero = 0, dc = 0;
  for (int c = 0; c < 8; ++c) {
    const double mean = static_cast<double>(sum_[c]) / count_;
    const double variance = static_cast<double>(power_[c]) / count_ - mean * mean;
    db[c] = 20 * std::log10(std::sqrt(std::max(0.0, variance)) / 32768.0 + 1e-12);
    if (c < microphones_) {
      if (power_[c] == 0) zero |= 1 << c;
      if (std::abs(mean) > 500) dc |= 1 << c;
    }
    sum_[c] = power_[c] = 0;
  }
  count_ = 0;
  // 只有首个窗口和异常状态变化时才打印。回采通道静音不算故障。
  const bool bad_ref = (db[6] > -6 && db[7] < -120) || (db[7] > -6 && db[6] < -120);
  const int status = zero | (dc << 8) | (bad_ref ? 65536 : 0);
  if (status == last_status_) return;
  std::fprintf(stderr, "[mic ] 8ch 电平: ch0=%.1f ch1=%.1f ch2=%.1f ch3=%.1f "
               "ch4=%.1f ch5=%.1f ch6=%.1f ch7=%.1f dBFS（正式采集流）\n",
               db[0], db[1], db[2], db[3], db[4], db[5], db[6], db[7]);
  if (zero == (1 << microphones_) - 1)
    std::fprintf(stderr, "[mic ] %d 路麦克风连续 1 秒全零，请检查采集链路；不自动复位。\n", microphones_);
  else if (!status && last_status_ > 0)
    std::fprintf(stderr, "[mic ] 采集异常已消失。\n");
  else for (int c = 0; c < microphones_; ++c) {
    if (zero & (1 << c)) std::fprintf(stderr, "[mic ] ch%d 全零。\n", c);
    if (dc & (1 << c)) std::fprintf(stderr, "[mic ] ch%d 直流偏移过大。\n", c);
  }
  if (bad_ref) std::fprintf(stderr, "[mic ] 回采 ch6/ch7 一路近满幅、另一路无交流信号，AEC 参考可能异常。\n");
  last_status_ = status;
}
}  // namespace speech_agent_audio
