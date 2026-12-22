# speech_interaction · RDK X5 语音交互案例

麦克风阵列 → 唤醒词/命令词/降噪 → 免唤醒 ASR → 大模型对话 → 离线 TTS 播报。
**一个进程 + 一个网页**，音频前端、唤醒、ASR、TTS 全部跑在板端，只有大模型走网络。

```
麦克风阵列 ──► VTN 音频前端（波束 / AEC / 降噪 / DOA）
                   ├─► 唤醒词、命令词
                   └─► VAD 断句 ──► 离线 ASR ──► 大模型 ──► 离线 TTS ──► 播放
                                                        └─► 网页（对话 / 声源罗盘 / 设置）
```

支持 **6mic 环形阵列** 和 **4mic 线性阵列**，一套代码切换。
不需要 ROS 2，也不需要 `source /opt/tros`。本仓库以 v1.0.13 为基线，包含唤醒后连续提问的实验性修复。

> **从 Git 克隆后**：仓库只提供源码，不含发布包中的板端动态库和算法资源。请从对应的授权发布包补齐 `lib/` 和 `res/`，再按手册配置 `asr_res`、`tts_res` 并构建。首次运行可用 `cp -n config/settings.example.json config/settings.json` 初始化设置。私有 `config/llm.json` 不要提交。

> 分步使用手册（空板 → 说话，含启动日志解读与常见问题）：**[docs/usage.md](docs/usage.md)**

![界面](docs/screenshot.png)

## 1. 硬件

| 项 | 要求 |
|---|---|
| 板子 | RDK X5 |
| 麦克风 | 6mic 环形阵列 或 4mic 线性阵列（8 通道采集，`plughw:0,1`） |
| 扬声器 | 音频板带的扬声器 |

采集和播放都是独占的，不能和其他音频程序同时跑。

> **板级坑：第二颗 ES7210 的 PGA 增益是 0 dB（用系统服务修，不在应用代码里）**
> X5 音频板两颗 ES7210（i2c-5 的 `0x40` = ch0~ch3、`0x42` = ch4~ch7），驱动把它们都配成
> TDM 8 slot，但只给 `0x40` 写了 PGA = 14（寄存器 `0x43~0x46` = `0x1e`，14 × 3 dB = **42 dB**），
> `0x42` 那颗留在 0（`0x10`，**0 dB**）。差 42 dB，于是 ch4~ch7 看着像"没信号"，
> 其实麦是接好的——实测把 `0x42` 写到 14 后，ch4/ch5 立刻从 -76 dB 抬到 -34 dB，
> 和 ch0~ch3 的相关性也从 ±0.9（串扰复制）掉到 ±0.55（独立的麦）。
>
> 驱动每次 `snd_pcm_start` 都会重写初始化表，所以修法是一个**系统层常驻服务**（不是应用代码）：
>
> ```bash
> sudo bash scripts/es7210_gain.sh install    # 装 /usr/local/sbin/es7210-gain + systemd 服务
> sudo bash scripts/es7210_gain.sh status     # 看服务状态和两颗芯片的 PGA 寄存器
> sudo bash scripts/es7210_gain.sh uninstall  # 卸载
> ```
>
> 它每 0.3 s 检查一次 `i2c-5 0x42` 的 `0x43~0x46`，被驱动改回 0 就重新写成 14。装好之后
> 开机日志里 `[mic ] 8ch 电平:` 应该是六路同一量级：
>
> ```
> [mic ] 8ch 电平: ch0=-45 ch1=-44 ch2=-44 ch3=-44 ch4=-47 ch5=-47 ch6=-73 ch7=-75 dB
> ```
>
> ch6/ch7 是 2 路回采（AEC 参考），不播音时本来就低，属正常。应用侧只是**量**电平并告警，
> 不做任何 I2C 写入（`--no-codec-gain` 这类参数已经去掉）。

## 2. 空板从零准备

> 下面的步骤假设板子上**什么都没装**：没有 ROS 2、没有官方语音资源、没有编译环境。
> 本包自带编译好的 VTN 音频前端库和 `res/` 模型，唯一需要额外装的是 **ASR/TTS 的官方语音资源**（模型太大，不随包发布）。

### 2.1 编译依赖

```bash
sudo apt update
sudo apt install -y cmake g++ libasound2-dev libcurl4-openssl-dev libjsoncpp-dev
```

### 2.2 下载并安装官方语音资源

ASR 约 **600 MB**（解压约 700 MB）、TTS 约 **64 MB**，装到哪儿都行，这里用 `/opt/speech_agent`：

```bash
sudo mkdir -p /opt/speech_agent && cd /opt/speech_agent

# ASR（约 600 MB）
sudo wget https://archive.d-robotics.cc/TogetheROS/files/speech_solution/speech_agent_asr/speech_agent_asr_v1.2.0.tar.gz
sudo tar -zxf speech_agent_asr_v1.2.0.tar.gz

# TTS（约 64 MB）
sudo wget https://archive.d-robotics.cc/TogetheROS/files/speech_solution/speech_agent_tts/speech_agent_tts_v1.0.0.tar.gz
sudo tar -zxf speech_agent_tts_v1.0.0.tar.gz

ls          # 确认解压出 speech_agent_asr / speech_agent_tts 两个目录
```

### 2.3 让本包找到它们

```bash
cd <本包目录>          # 例如 /root/audio_pkg/speech_interaction

# 建软链（推荐，省磁盘；资源目录挪走了要重建）
bash scripts/setup_asr_res.sh /opt/speech_agent/speech_agent_asr
bash scripts/setup_tts_res.sh --from /opt/speech_agent/speech_agent_tts

# 或者直接拷进包内（各 ~700 MB / 64 MB，之后完全不依赖外部目录）
# bash scripts/setup_asr_res.sh --copy /opt/speech_agent/speech_agent_asr
# bash scripts/setup_tts_res.sh --copy
```

验证（能列出音色就说明 TTS 资源通了）：

```bash
ls -l asr_res tts_res
```

说明

- 第一次运行会联网做设备授权，把授权文件写到资源的 `logs/device_license`（TTS 资源里没带 `logs/` 时，`scripts/setup_tts_res.sh` 会自动补建）；
- 换一块板子要重新授权，所以授权文件不要跨机器拷贝；
- 资源包不在开源仓库里，上面两个链接就是官方下载地址（`scripts/setup_*_res.sh` 找不到资源时也会打印）。

## 3. 配大模型 Key

```bash
cp config/llm.example.json config/llm.json
vi config/llm.json          # 填 api_key
# 或者：export DEEPSEEK_API_KEY=sk-xxxx
```

也可以在网页右下「大模型」卡片里填地址 / 模型名 / Key，点**测试连接**先确认通不通（不用先保存，成功会显示往返耗时和模型的回复），再点**保存模型设置**。

## 4. 编译 + 运行

```bash
bash scripts/build.sh                       # 约 1~2 分钟
bash scripts/run.sh --mic-type 6mic         # 4mic 线性阵列写 4mic
```

浏览器打开 `http://<板子IP>:8080`。

- **ASR 需要约 30 秒预热**（新模型：启动时一次性创建会话约 27 s），页面右上角显示“就绪”后再说话；
- 启动和播放设备失败，先看是不是有别的程序占着声卡：`pgrep -a speech_chat_demo`。

## 5. 网页上能做什么

| 区域 | 内容 |
|---|---|
| 对话 | 用户气泡 + 助手流式回答；每个回答显示识别/大模型/语音三段耗时，可重播 |
| 声源定位 | 6mic 环形罗盘（0~360°）/ 4mic 线性扇形（0~180°），唤醒词或命令词命中时更新 |
| 音量 | 降噪后音量条（相对底噪）、断句能量竖线、VAD 状态、实时识别文本 |
| 设置 | 断句能量、停顿判定、唤醒开关与窗口、音色/语速/音调/音量、系统提示词；「大模型」卡片可先测试连接再保存 |

默认**免唤醒**：直接说话就能对话。想改成先说唤醒词，打开「唤醒词触发对话」（或 `--wake-gate 1`），
说完「土豆土豆」后 10 秒内可连续对话，每问一句重新计时。

## 6. 常用参数

| 参数 | 作用 | 默认 |
|---|---|---|
| `--mic-type 6mic\|4mic` | 阵列形态 | 6mic |
| `--mic plughw:0,1` | 采集设备 | `plughw:0,1` |
| `--wake-gate 0\|1` | 是否必须先唤醒 | `0`（免唤醒） |
| `--wake-window SEC` | 唤醒后免唤醒窗口 | 10 |
| `--wake-word ID` | 唤醒词：`tdtd`/`xbxb`/`xsxs`/`jdgj` | `tdtd` |
| `--asr-threshold DB` | 高于底噪多少 dB 算人声 | 9 |
| `--asr-silence MS` | 停顿多久断句 | 500（`config/settings.json` 可改） |
| `--web-port PORT` | 网页端口（0 关闭） | 8080 |
| `--no-asr` / `--no-tts` | 只跑音频前端 / 只出文字 | — |
| `--selftest` | 自检（不占麦克风） | — |
| `--list-devices` / `--list-voices` | 列设备 / 列音色 | — |

参数改了之后也可以直接改网页，设置会存到 `config/settings.json`。

## 6.5 逐通道电平：`mic_levels`

网页上只有一个「最大电平」，看不出是哪一路麦在响。查麦阵（哪几路有线、哪几路是死的、有没有串扰）用这个：

```bash
sudo pkill -TERM -f speech_chat_demo   # 采集设备是独占的，先停掉主程序（别用 -9）
./build/mic_levels                     # 默认 plughw:0,1 / 8ch / 16k，Ctrl-C 退出
./build/mic_levels --duration 10       # 录 10 秒自动退出，并打一张汇总表
./build/mic_levels --no-color --no-clear > /tmp/lv.txt   # 存日志
./build/mic_levels --list              # 列出采集设备
```

画面（每路一条电平条 + 峰值保持）：

![mic_levels](docs/mic_levels.png)

```
mic_levels  plughw:0,1  16000 Hz  8 ch    3.2 s    [Ctrl-C 退出]
 ch0    -38.4 dB  ███████████████░░░░░░░░░░░░░░░ 峰值 -30.1  ● 有信号
 ch4    -75.1 dB  ██░░░░░░░░░░░░░░░░░░░░░░░░░░░░ 峰值 -70.3  ● 有信号
```

退出时打汇总表，除了底噪/峰值/动态范围，还会算**每一路和最大声那路的相关性**——因为“死的”通道常常表现为串扰：电平比正常通道低 30 dB 以上，但波形和它高度相关（`|r|>0.6`），这种会被标成“串扰（复制 chN）”，不会被误当成真的麦克风。

## 7. 常见问题

| 现象 | 处理 |
|---|---|
| `micphone device init failed` / `Device or resource busy` | 声卡被占用，先停掉别的音频程序 |
| 网页能开但一直没识别 | ASR 还在预热（约 30 s）；或 `--mic-type` 与硬件不符 |
| 没人说话却识别出字 | 先看开机日志 `[mic ]` 那行电平：**只有 4 路有信号却用了 `--mic-type 6mic`** 时波束/DOA 会算错。若 ch4/ch5 比 ch0~ch3 低 30 dB 以上，是第二颗 ES7210 的 PGA 没配 → `sudo bash scripts/es7210_gain.sh status` 看看服务在不在 |
| `[mic ] ⚠ ... 只有 N 路有信号` | 开机自检发现麦阵没接全：先 `sudo bash scripts/es7210_gain.sh status` 确认两颗芯片 PGA 都是 `0x1e`；都是还报，就是排线/硬件问题 |
| `[mic ] ⚠ 8 路都是数字静音（全 0）` | 整条采集链没出声（codec 卡住/被静音），`arecord` 也是全 0：重启板子；收程序用 Ctrl-C，别 `kill -9` |
| `plughw:0,1 overrun occurred` / `alsa device read failed:-32` | 采集缓冲被 VTN 的同步调用拖爆（ASR 解码、TTS 播报时 CPU 被抢）。现在采集缓冲已开到 1 s（[`audio_engine.h`](include/speech_agent/audio/audio_engine.h) 里 `nperiods = 64`，设备 period 256 帧 × 64 ≈ 16384 帧）；还报就是 CPU 被别的进程占满了 |
| 说话被切碎 | 调低「断句能量」（如 10 → 8 dB）或调大「停顿判定」 |
| 噪声大时句子不结束 | 调高「断句能量」；程序已有“1.2 s 无人声强制收句”兜底 |
| 说唤醒词没反应 | 唤醒窗口过了（默认 10 s）要重新唤醒 |

### 6mic 误识别的两个成因（已处理）

1. **只混了 4 路麦**：6mic 环形阵列是 6 麦 + 2 回采，旧代码只把前 4 路降混成单声道喂 ASR，外侧说话人（落在第 5/6 路）的声音被直接丢掉、只剩 4 路阵列的残响→ 识别成乱七八糟的字。现在按 `--mic-type` 混 6 路。
2. **免唤醒时把 AGC 底噪喂进了 ASR**：VTN 从开机起就持续输出 AGC 后的 `AUDIO_REC`，安静时也有 -54~-56 dB，正好压在 ASR 能量门限附近，于是“没人说话也出句子”。仅能量回退模式在 ASR 前面加了一道原始电平预门（高于自测底噪 4 dB、连续两帧才放行，保持 2 s），安静时 ASR 完全不收数据。
3. **开机自检**：复用正式采集流，每秒统计一次，首个窗口与异常状态变化时，把 8 路真实电平打出来（`[mic ] 8ch 电平: ch0=... ch7=... dB`），全零、直流异常或回采严重不平衡会告警——省得对着一个算错的阵列调参数。
4. **第 5/6 颗麦的增益是 0 dB**：第二颗 ES7210（`0x42`）的 PGA 被驱动留在 0 dB，这两路比其它路低 42 dB，等于半个阵列失效；见 §1，用 `scripts/es7210_gain.sh` 装成系统服务来纠正。


## 8. 性能实测（板端）

| 环节 | 数据 |
|---|---|
| ASR 模型加载 | 约 28 s（其中创建识别会话 27 s，一次性；之后每句 finish+reset 复用） |
| ASR 尾延迟（说话结束→出文本） | 1.3~3 s 短句实测约 1.3~1.6 s（其中 finish 约 0.9 s，final 在 finish 内返回） |
| TTS 合成 | 「你好我是地瓜机器人」0.97 s（生成 1.95 s 音频）；约 0.5 s + 0.22×音频时长 |
| 大模型 | 取决于网络，网页气泡内有分段耗时 |

## 9. 自检 / 打包

```bash
sudo bash scripts/es7210_gain.sh install   # 一次性：修第二颗 ES7210 的 PGA（见 §1）
bash scripts/selftest.sh      # TTS → ASR → 大模型 全链路自检，不占麦克风
bash scripts/package.sh       # 出交付包 dist/speech_interaction-<版本>.tar.gz
```

## 目录

```
src/                     C++ 源码，按层分目录
  main.cpp               参数解析 + 组装 + 主循环
  app/                   --help 用法、--list-devices
  audio/                 ALSA 采集 / 播放 / 混音、VTN 前端引擎、开机麦阵自检
  asr/                   免唤醒 ASR 引擎
  tts/                   TTS 合成与播放入口
  dialog/                对话状态机（ASR → LLM → 分句 → TTS）+ SSE 客户端
  core/                  设置读写、唤醒词资源扫描
  common/                纯文本/时间小工具（文本规整、JSON 转义、时间戳）
  web/                   内置 HTTP + SSE + 网页
include/speech_agent/    唯一头文件根，按同样的层分目录
  app/ audio/ asr/ tts/ dialog/ core/ common/ web/    与 src/ 一一对应
  sdk/                   VTN/ASR/TTS 厂商 SDK 头（vtn_api / vtn_param / bootstrap / dl loader）
  common/                通用小工具（utils / error_code / general_macros / system_info）
tools/                   调试小工具（mic_levels：逐通道电平可视化）
web/                     网页（随进程发布）
res/                     VTN 前端模型、唤醒词/命令词资源
lib/                     VTN/SDK 动态库
config/                  settings.json（默认设置）、llm.json（大模型，含 Key，不随包发布）
scripts/                 build / run / selftest / package / 音频资源软链 / es7210_gain（板级增益服务）
asr_res, tts_res         软链 → 官方 ASR/TTS 资源（空板上按第 2 步建，没建好会启动失败）
```

头文件只有一个根 `include/`（CMake 里只加了这一个 `-I`），所以任何地方的引用都写成
全路径，一眼能看出属于哪层：

```cpp
#include "speech_agent/audio/alsa_capture.h"   // 采集
#include "speech_agent/audio/alsa_playback.h"  // 播放（原 tts/alsa_device.h，与采集版同名不同 API）
#include "speech_agent/sdk/vtn_api.h"          // 厂商 SDK
#include "speech_agent/dialog/dialogue_engine.h"
```

早期版本为了跟官方 `speech_agent_audio / audio_asr / audio_tts` 三个 ROS 包对齐，
`include/` 下也放着四个同名目录，结果同一份 `speech_agent_bootstrap.h` 抄了三份、
`dynamic_lib_loader.h` 两份、`utils.h` 两份（其中一份的 include guard 还写着
`__USB_CAMERA_UTILS_H__`），两个 `alsa_device.h` 同名但一个是采集、一个是播放。
现在统一成一套：公共件只留一份，采集/播放两个 ALSA 头按用途改名。
