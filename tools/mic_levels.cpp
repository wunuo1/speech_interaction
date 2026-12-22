// Copyright (c) 2024，D-Robotics.
//
// mic_levels：麦克风阵列「逐通道电平」可视化小工具。
//
// 为什么要单独一个程序：
//   speech_chat_demo 只往网页上推一个「最大电平」，看不出是哪一路麦在响。
//   排查 6mic 阵列（哪几路有信号、哪几路是死的）时，需要看到 ch0~ch7
//   每一路自己的电平和峰值。这个工具直接读 ALSA 采集设备，画成终端条形图，
//   退出时再打一张表（底噪 / 峰值 / 是否响应），方便判断麦阵接线。
//
// 用法：
//   ./build/mic_levels                       # 默认 plughw:0,1，8ch / 16k
//   ./build/mic_levels -d plughw:0,1 -c 8    # 指定设备/通道
//   ./build/mic_levels --duration 10         # 录 10 秒后自动退出并打表
//   ./build/mic_levels --no-clear > log.txt  # 不打清屏控制符，方便存日志
//   ./build/mic_levels --list                # 列出采集设备
//
// 注意：采集设备是独占的，跑这个之前先 Ctrl-C 停掉 speech_chat_demo。
//
// 通道约定（6mic 环形阵列）：ch0~ch5 = 6 颗麦，ch6/ch7 = 2 路回采（AEC 参考）。
// 4mic 线性阵列：ch0~ch3 = 4 颗麦，ch6/ch7 = 回采。

#include <alsa/asoundlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};

void OnSignal(int /*sig*/) { g_stop = true; }

// -90..-10 dB 映射到 0..width 的条
int DbToCells(double db, int width) {
  const double lo = -90.0, hi = -10.0;
  if (db <= lo) return 0;
  if (db >= hi) return width;
  return static_cast<int>((db - lo) / (hi - lo) * width + 0.5);
}

const char* ColorFor(double db) {
  if (db > -20.0) return "\033[1;31m";   // 红：很响
  if (db > -35.0) return "\033[1;33m";   // 黄：正常说话
  if (db > -55.0) return "\033[1;32m";   // 绿：有信号
  return "\033[0;90m";                   // 灰：接近底噪
}

std::string MakeBar(double db, int width, bool color) {
  const int cells = DbToCells(db, width);
  std::string s;
  if (color) s += ColorFor(db);
  for (int i = 0; i < cells; ++i) s += "\u2588";          // █
  if (color) s += "\033[0m";
  for (int i = cells; i < width; ++i) s += "\u2591";      // ░
  return s;
}

double ToDb(double mean_sq) { return 10.0 * std::log10(mean_sq + 1e-18); }

int ListDevices() {
  int card = -1;
  std::printf("== 采集设备 ==\n");
  while (snd_card_next(&card) >= 0 && card >= 0) {
    char* name = nullptr;
    if (snd_card_get_name(card, &name) == 0 && name != nullptr) {
      std::printf("  card %d: %s\n", card, name);
      std::free(name);
    }
    snd_ctl_t* ctl = nullptr;
    char devname[32];
    std::snprintf(devname, sizeof(devname), "hw:%d", card);
    if (snd_ctl_open(&ctl, devname, 0) != 0) continue;
    int dev = -1;
    while (snd_ctl_pcm_next_device(ctl, &dev) >= 0 && dev >= 0) {
      snd_pcm_info_t* info;
      snd_pcm_info_alloca(&info);
      snd_pcm_info_set_device(info, static_cast<unsigned>(dev));
      snd_pcm_info_set_subdevice(info, 0);
      snd_pcm_info_set_stream(info, SND_PCM_STREAM_CAPTURE);
      if (snd_ctl_pcm_info(ctl, info) != 0) continue;
      std::printf("    采集: plughw:%d,%d  %s\n", card, dev,
                  snd_pcm_info_get_name(info));
    }
    snd_ctl_close(ctl);
  }
  return 0;
}

struct Options {
  std::string device = "plughw:0,1";
  int channels = 8;
  int rate = 16000;
  int period = 1024;
  double duration = 0.0;   // 0 = 一直跑到 Ctrl-C
  int bar_width = 36;
  bool color = true;
  bool clear = true;
  bool list = false;
};

void PrintUsage() {
  std::printf(
      "用法: mic_levels [选项]\n"
      "  -d, --device DEV   采集设备（默认 plughw:0,1）\n"
      "  -c, --channels N   通道数（默认 8）\n"
      "  -r, --rate HZ      采样率（默认 16000）\n"
      "      --duration S   录 S 秒后退出并打表（默认一直跑到 Ctrl-C）\n"
      "      --bars N       条形图格数（默认 36）\n"
      "      --no-color     关掉颜色（存日志时用）\n"
      "      --no-clear     不清屏（每帧追加，存日志时用）\n"
      "      --list         列出采集设备\n"
      "  -h, --help         显示本帮助\n");
}

bool ParseArgs(int argc, char** argv, Options* o) {
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&](const char* what) -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s 后面缺少参数\n", what);
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "-d" || a == "--device") {
      o->device = next("--device");
    } else if (a == "-c" || a == "--channels") {
      o->channels = std::atoi(next("--channels").c_str());
    } else if (a == "-r" || a == "--rate") {
      o->rate = std::atoi(next("--rate").c_str());
    } else if (a == "--duration") {
      o->duration = std::atof(next("--duration").c_str());
    } else if (a == "--bars") {
      o->bar_width = std::atoi(next("--bars").c_str());
    } else if (a == "--no-color") {
      o->color = false;
    } else if (a == "--no-clear") {
      o->clear = false;
    } else if (a == "--list") {
      o->list = true;
    } else if (a == "-h" || a == "--help") {
      PrintUsage();
      std::exit(0);
    } else {
      std::fprintf(stderr, "未知参数: %s（--help 看用法）\n", a.c_str());
      return false;
    }
  }
  if (o->channels <= 0 || o->channels > 64) return false;
  if (o->rate < 8000 || o->rate > 192000) return false;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!ParseArgs(argc, argv, &opt)) return 2;
  if (opt.list) return ListDevices();

  std::signal(SIGINT, OnSignal);
  std::signal(SIGTERM, OnSignal);

  snd_pcm_t* pcm = nullptr;
  int err = snd_pcm_open(&pcm, opt.device.c_str(), SND_PCM_STREAM_CAPTURE, 0);
  if (err < 0) {
    std::fprintf(stderr, "打不开采集设备 %s: %s\n", opt.device.c_str(),
                 snd_strerror(err));
    if (err == -EBUSY) {
      std::fprintf(stderr,
                   "设备被占用了。先停掉正在采集的程序（例如 speech_chat_demo）再跑：\n"
                   "    pkill -TERM -f speech_chat_demo    # 别用 -9，codec 会卡住\n");
    }
    return 1;
  }

  snd_pcm_hw_params_t* hw;
  snd_pcm_hw_params_alloca(&hw);
  do {
    if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0) break;
    if ((err = snd_pcm_hw_params_set_access(pcm, hw,
                                            SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) break;
    if ((err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0) break;
    if ((err = snd_pcm_hw_params_set_channels(pcm, hw,
                                              static_cast<unsigned>(opt.channels))) < 0) break;
    if ((err = snd_pcm_hw_params_set_rate_near(pcm, hw,
                                               reinterpret_cast<unsigned*>(&opt.rate), 0)) < 0) break;
    snd_pcm_uframes_t period = static_cast<snd_pcm_uframes_t>(opt.period);
    if ((err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, 0)) < 0) break;
    opt.period = static_cast<int>(period);
    if ((err = snd_pcm_hw_params(pcm, hw)) < 0) break;
  } while (false);
  if (err < 0) {
    std::fprintf(stderr, "设置采集参数失败: %s\n", snd_strerror(err));
    snd_pcm_close(pcm);
    return 1;
  }

  unsigned int actual_rate = 0;
  snd_pcm_hw_params_get_rate(hw, &actual_rate, nullptr);

  const int ch = opt.channels;
  std::vector<int16_t> buf(static_cast<size_t>(opt.period) * static_cast<size_t>(ch));

  // 每通道统计
  std::vector<double> peak_hold(ch, -200.0);   // 慢衰减的峰值
  std::vector<double> session_max(ch, -200.0); // 整段最大值
  std::vector<double> floor_db(ch, 99.0);      // 底噪（最小值做平滑）
  std::vector<char> floor_valid(static_cast<size_t>(ch), 0);  // 还没收到过数据
  std::vector<double> last_db(ch, -200.0);

  // 留一段历史采样，退出时算「和最大声那路的相关性」：
  // ch4~ch7 如果只是总线串扰（第二颗 ADC 没在驱动），它们和 ch0 强相关、
  // 但电平低 30 dB 以上——这种“假通道”单看电平是看不出来的。
  const size_t kHistMax = static_cast<size_t>(opt.rate) * 20;   // 最多留 20 秒
  std::vector<std::vector<int16_t>> hist(static_cast<size_t>(ch));

  const bool tty = isatty(STDOUT_FILENO) != 0;
  const bool color = opt.color && tty;
  if (opt.clear && tty) std::printf("\033[2J");

  std::printf("mic_levels  %s  %u Hz  %d ch    [Ctrl-C 退出]\n", opt.device.c_str(),
              actual_rate, ch);
  if (ch == 8) {
    std::printf("通道约定: ch0~ch5 = 6 颗麦，ch6/ch7 = 回采（AEC 参考）\n");
  }
  std::printf("\n");
  std::fflush(stdout);

  const long long total_game = 0;  // 占位，保持格式整齐
  (void)total_game;

  long long frames_total = 0;
  long xruns = 0;
  const auto t0 = std::chrono::steady_clock::now();
  int line = 0;

  while (!g_stop.load()) {
    const snd_pcm_sframes_t got = snd_pcm_readi(pcm, buf.data(), opt.period);
    if (got == -EPIPE) {
      ++xruns;
      snd_pcm_prepare(pcm);
      continue;
    }
    if (got < 0) {
      std::fprintf(stderr, "\n读采集数据失败: %s\n", snd_strerror(static_cast<int>(got)));
      if (got == -EBADFD || got == -ENODEV) break;
      snd_pcm_prepare(pcm);
      continue;
    }
    const int n = static_cast<int>(got);
    frames_total += n;

    for (int c = 0; c < ch; ++c) {
      if (hist[c].size() >= kHistMax) continue;
      const size_t room = std::min(kHistMax - hist[c].size(), static_cast<size_t>(n));
      hist[c].reserve(hist[c].size() + room);
      for (size_t i = 0; i < room; ++i) {
        hist[c].push_back(buf[i * static_cast<size_t>(ch) + static_cast<size_t>(c)]);
      }
    }

    // 本帧每通道 RMS
    std::vector<double> sum(static_cast<size_t>(ch), 0.0);
    for (int i = 0; i < n; ++i) {
      const int16_t* f = &buf[static_cast<size_t>(i) * ch];
      for (int c = 0; c < ch; ++c) {
        const double v = static_cast<double>(f[c]) / 32768.0;
        sum[c] += v * v;
      }
    }

    for (int c = 0; c < ch; ++c) {
      const double db = ToDb(sum[c] / std::max(1, n));
      last_db[c] = db;
      if (db > peak_hold[c]) peak_hold[c] = db;
      peak_hold[c] -= 1.5;                      // 约 -1.5 dB / 帧（≈ -23 dB/s）慢慢回落
      if (peak_hold[c] < -200.0) peak_hold[c] = -200.0;
      if (db > session_max[c]) session_max[c] = db;
      if (!floor_valid[c]) {
        // 开头那几十毫秒 ADC 还没出数，是纯数字静音，不能当底噪
        if (db > -170.0) {
          floor_db[c] = db;
          floor_valid[c] = 1;
        }
      } else if (db < floor_db[c]) {
        floor_db[c] += (db - floor_db[c]) * 0.5;   // 静下来：快速跟到底
      } else {
        floor_db[c] += (db - floor_db[c]) * 0.002; // 变吵：上升极慢
        // 底噪整体换了一档（比如刚开 ADC / 换了增益），别拿旧值算动态范围
        if (db > floor_db[c] + 60.0) floor_db[c] = db;
      }
    }

    // 渲染
    const double elapsed = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - t0).count();
    if (opt.clear && tty) std::printf("\033[H\033[2J");
    std::printf("mic_levels  %s  %u Hz  %d ch    %6.1f s    [Ctrl-C 退出]\n",
                opt.device.c_str(), actual_rate, ch, elapsed);
    std::printf("-------------------------------------------------------------------------------\n");
    for (int c = 0; c < ch; ++c) {
      const bool silent = (!floor_valid[c]) ||
                          (session_max[c] < floor_db[c] + 8.0);
      const char* tag = silent ? "○ 无信号" : "● 有信号";
      std::string tail;
      if (color) {
        tail += silent ? "\033[0;90m" : "\033[0;36m";
        tail += tag;
        tail += "\033[0m";
      } else {
        tail = tag;
      }
      std::printf(" ch%-2d  %6.1f dB  %s 峰值 %6.1f  %s\n", c, last_db[c],
                  MakeBar(last_db[c], opt.bar_width, color).c_str(), peak_hold[c],
                  tail.c_str());
    }
    std::printf("-------------------------------------------------------------------------------\n");
    std::printf("采样 %lldk 帧    xrun %ld    峰值条每秒回落 ~23 dB（顶到红条就是爆音）\n",
                frames_total / 1000, xruns);
    std::fflush(stdout);
    ++line;

    if (opt.duration > 0.0 && elapsed >= opt.duration) break;
  }

  snd_pcm_drop(pcm);
  snd_pcm_close(pcm);

  // 收尾：打一张表，看哪几路真的收到声音
  // 找最响的一路当参考
  int ref = 0;
  for (int c = 1; c < ch; ++c) {
    if (session_max[c] > session_max[ref]) ref = c;
  }
  const size_t ncmp = hist[static_cast<size_t>(ref)].size();
  auto pearson = [&](int a, int b) -> double {
    if (ncmp < 1000) return 0.0;
    double ma = 0.0, mb = 0.0;
    for (size_t i = 0; i < ncmp; ++i) {
      ma += hist[static_cast<size_t>(a)][i];
      mb += hist[static_cast<size_t>(b)][i];
    }
    ma /= static_cast<double>(ncmp);
    mb /= static_cast<double>(ncmp);
    double sab = 0.0, saa = 0.0, sbb = 0.0;
    for (size_t i = 0; i < ncmp; ++i) {
      const double x = hist[static_cast<size_t>(a)][i] - ma;
      const double y = hist[static_cast<size_t>(b)][i] - mb;
      sab += x * y;
      saa += x * x;
      sbb += y * y;
    }
    if (saa < 1e-9 || sbb < 1e-9) return 0.0;
    return sab / std::sqrt(saa * sbb);
  };

  int live = 0, fake = 0;
  std::printf("\n== 本次采集汇总（%.1f 秒，%lld 帧，xrun %ld）==\n",
              std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
              frames_total, xruns);
  std::printf(" 通道   底噪       峰值     动态范围   与ch%d相关   结论\n", ref);
  for (int c = 0; c < ch; ++c) {
    const double floor_v = floor_valid[c] ? floor_db[c] : -200.0;
    const double range = session_max[c] - floor_v;
    const double r = (c == ref) ? 1.0 : pearson(c, ref);
    const bool has_signal = range >= 8.0;
    const bool copy = has_signal && std::fabs(r) > 0.6 && c != ref &&
                      (session_max[c] < session_max[ref] - 10.0);
    const bool weak = has_signal && !copy && c != ref &&
                      (session_max[c] < session_max[ref] - 25.0);
    std::printf(" ch%-3d %6.1f dB  %6.1f dB  %6.1f dB   %+7.3f    ", c, floor_v,
                session_max[c], range, r);
    if (!has_signal) {
      std::printf("没收到声音\n");
    } else if (copy) {
      std::printf("串扰（复制 ch%d，不是独立麦克风）\n", ref);
      ++fake;
    } else if (weak) {
      std::printf("信号极弱（比 ch%d 低 %.0f dB）\n", ref,
                  session_max[ref] - session_max[c]);
    } else {
      std::printf("独立麦克风\n");
      ++live;
    }
  }
  std::printf("=> %d/%d 路是独立麦克风", live, ch);
  if (fake > 0) std::printf("，%d 路是串扰复制", fake);
  const int none = ch - live - fake;
  if (none > 0) std::printf("，%d 路完全没信号", none);
  std::printf("\n");
  return 0;
}
