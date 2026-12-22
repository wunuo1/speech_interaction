# 语音对话助手 · 使用手册

> 适用硬件：RDK X5 ｜ 对应版本：v1.0.13

**断句设置**：网页显示后端实际断句模式。讯飞 VAD 模式只调停顿；指定 `--vad-eos` 时按命令行数值锁定。仅能量模式显示断句能量和门限线。4mic 免唤醒连续采集在定位后恢复原有波束，唤醒后 1 秒内保留较长预录，忽略旧段结束对新预录的清理。

**唤醒与识别分离**：不论是否开启唤醒门控，VTN 确认唤醒时，旧识别段、排队音频及预录立即作废，网页仅提示唤醒。新的 VAD BOS 可直接开始下一句；若未断句，等待后续持续人声 MID 再起句，pause 和 FINISH 不触发识别。

**不间断连说**：如“土豆土豆现在几点了”。4mic、免唤醒、VAD 和连续 REC 输入时，通过最终唤醒事件的 `end_ms` 与 REC 累计采样估算可补回的句首（80–320 ms），只保留通过静音与播报保护的音频。补回时 MID 接续等待缩短为 240 ms；没有可靠边界、发生长断流或使用其他输入时不回补，保留 480 ms 保护。日志 `wake cut` 的 `retained` 是补回毫秒数，0 表示未补回。未触发 VTN 的文本识别仍使用原有句首剥离。

对着麦克风说一句话，板子在本地完成唤醒、降噪和识别，把文字发给大模型，再把回答合成语音播出来；
整个过程在一个内置网页上可视化——实时识别文字、声源方向、每一句的识别 / 大模型 / 语音三段耗时。

整条链路只跑**一个进程**，不需要 ROS 2，也不需要 `source /opt/tros`：

```
麦克风阵列 ──► VTN 音频前端（波束成形 / AEC / 降噪 / DOA）
                   ├─► 唤醒词、命令词
                   └─► VAD 断句 ──► 离线 ASR ──► 大模型（网络）──► 离线 TTS ──► 扬声器
                                                        └─► 内置网页（对话 / 罗盘 / 设置）
```

| 硬件要求 | 板端语音模型 | 大模型 | 实测性能（8 核 CPU） |
| :--- | :--- | :--- | :--- |
| RDK X5<br>6mic 环形阵列 或 4mic 线性阵列<br>音频板扬声器<br>同一网段的电脑（看网页） | ASR：`speech_agent_asr v1.2.0`（约 600 MB）<br>TTS：`speech_agent_tts v1.0.0`（约 64 MB）<br>唤醒 / 命令词：IVW 3.17.12<br>音频前端：VTN（随包发布） | deepseek-flash<br>OpenAI 兼容接口<br>需要网络与 API Key | ASR 模型加载约 28 s（含创建会话 27 s）<br>ASR 尾延迟 约 1.3~1.6 s（1.3~3 s 短句实测，finish 约 0.9 s）<br>TTS 合成 0.97 s（生成 1.95 s 音频）<br>采集缓冲 1.02 s（抗 CPU 抖动） |

**目录**

1. [快速开始](#1-快速开始) · 2. [硬件连接](#2-硬件连接) · 3. [环境准备](#3-环境准备) · 4. [配置大模型](#4-配置大模型)
5. [启动与启动日志](#5-启动与启动日志) · 6. [网页界面](#6-网页界面) · 7. [交互规则](#7-交互规则)
8. [关闭与重启](#8-关闭与重启) · 9. [常见问题](#9-常见问题) · 10. [附录](#10-附录)

---

## 1 快速开始

> 环境已经准备好（ASR/TTS 资源就位、`build/` 已编译）时，只需下面三步。
> 空板请先看第 3 章。

```bash
cd /root/speech_interaction

# 1) 起服务：6mic 环形阵列；4mic 线性阵列改成 --mic-type 4mic
bash scripts/run.sh --mic-type 6mic

# 2) 等约 30 秒，看到这一行再说话
#      asr      : 就绪（VAD BOS/SPEECH_FINISH 断句，停顿 300ms）

# 3) 启动日志里 web 那两行就是访问地址，用同一网段的电脑打开
#      web      : http://192.168.128.10:8080/
```

VAD 亮起只说明检测到了声音。请等终端 `asr : 就绪`，再根据提示先唤醒或直接说话。免唤醒运行可加 `--wake-gate 0`。如果 VAD 亮但不出字，查看 `[ASR] VAD BOS 未立即起句` 后的原因。初始化完成前已经结束的话不会回放；跨越就绪时刻的语音只识别就绪后的部分。

然后对着麦克风说：

> **「你好，介绍一下你自己」**

- 说完停顿约 0.3 秒（网页「停顿判定」可调），程序自动断句，页面中间出现你的话；
- 1~3 秒后回答逐字出现，同时从扬声器读出来；
- 每条回答下方标着 `识别 0.8s · 大模型 1.4s · 语音 1.1s`，可以直接看出慢在哪一环。

停止：在跑程序的终端里按 **Ctrl-C**（见第 8 章，不要 `kill -9`）。

---

## 2 硬件连接

| 连接 | 位置 | 注意 |
| :--- | :--- | :--- |
| 麦克风阵列 | 音频板 MIC 排线座 | 环形阵列 **MIC 面朝上**（页面罗盘按俯视图显示）；线性阵列注意 1 号麦朝前 |
| 扬声器 | 音频板 SPK 座 | 板载 ES8156 DAC → `plughw:0,0` 播放 |
| 网络 | 网口 / WiFi | 大模型在云端；断网只能识别，不能回答 |
| 供电 | 板载 DC 电源口 | 8 核跑 ASR/TTS，供电不足会降频甚至重启 |

确认声卡被认出来：

```bash
cat /proc/asound/cards     # 应能看到 duplex-audio-i2s1（card 0）
arecord -l                 # 采集设备：8 通道 16 kHz
aplay -l                   # 播放设备
```

**注意**：采集和播放都是独占的——同一时刻只能有一个程序用麦克风阵列（`plughw:0,1`）。

跑本案例前先确认没别的录音程序占着：

```bash
pgrep -af "speech_chat_demo|arecord"
```

---

## 3 环境准备

> 空板从零开始。本包自带编译好的 VTN 音频前端库和 `res/` 里的模型/资源，
> 只有 ASR/TTS 资源（模型太大）需要单独下载。

### 3.1 系统依赖

```bash
sudo apt update
sudo apt install -y cmake g++ libasound2-dev libcurl4-openssl-dev libjsoncpp-dev
```

### 3.2 安装 ASR / TTS 资源

```bash
sudo mkdir -p /opt/speech_agent && cd /opt/speech_agent

sudo wget https://archive.d-robotics.cc/TogetheROS/files/speech_solution/speech_agent_asr/speech_agent_asr_v1.2.0.tar.gz
sudo wget https://archive.d-robotics.cc/TogetheROS/files/speech_solution/speech_agent_tts/speech_agent_tts_v1.0.0.tar.gz
sudo tar -zxf speech_agent_asr_v1.2.0.tar.gz
sudo tar -zxf speech_agent_tts_v1.0.0.tar.gz
```

接回本包（软链，省磁盘；资源目录搬家后要重建）：

```bash
cd /root/speech_interaction
bash scripts/setup_asr_res.sh /opt/speech_agent/speech_agent_asr
bash scripts/setup_tts_res.sh --from /opt/speech_agent/speech_agent_tts
```

也可以直接拷进包内（之后不依赖外部目录）：

```bash
bash scripts/setup_asr_res.sh --copy /opt/speech_agent/speech_agent_asr
bash scripts/setup_tts_res.sh --copy
```

验证：

```bash
ls -l asr_res tts_res     # 两个软链都指向真实目录
```

**说明**

- 首次运行会联网做设备授权，授权文件写在资源的 `logs/device_license`；
- **换一块板子要重新授权**，授权文件不要跨机器拷贝，否则 TTS 启动失败；
- TTS 资源里没有 `logs/` 目录时，`scripts/setup_tts_res.sh` 会自动补建。

### 3.3 板级修正：第二颗 ES7210 的 PGA 增益

X5 音频板上两颗 ES7210 组成 TDM 8 slot：`0x40` 管 ch0~ch3，`0x42` 管 ch4~ch7。
驱动只给第一颗写了 PGA = 14（42 dB），第二颗留在 0（0 dB），于是 ch4~ch7 比其它路低 42 dB，
看起来像「这几路麦没插」。

驱动每次 `snd_pcm_start` 都会重写初始化表，所以修法是一个**常驻轮询服务**（不在应用代码里）：

```bash
sudo bash scripts/es7210_gain.sh install    # 装 systemd 服务（常驻、开机自启）
sudo bash scripts/es7210_gain.sh status     # 看服务状态 + 两颗芯片的 PGA 寄存器
sudo bash scripts/es7210_gain.sh uninstall  # 需要时卸载
```

装好后，启动日志里的开机自检应该是六路同一量级：

```
[mic ] 8ch 电平: ch0=-45 ch1=-44 ch2=-44 ch3=-43 ch4=-45 ch5=-46 ch6=-73 ch7=-73 dB
```

ch6/ch7 是 2 路回采（AEC 参考），不播音时本来就低，属正常。
应用侧只**量**电平并告警，不做任何 I2C 写入。

### 3.4 编译并自检

```bash
bash scripts/build.sh
```

第一次约 1~2 分钟，成功时最后一行是：

```
构建完成：/root/speech_interaction/build/speech_chat_demo
```

可选的全链路自检（不占麦克风，需要先配好第 4 章的 Key）：

```bash
bash scripts/selftest.sh
```

```
PASS: 动态依赖里没有 ROS2 库
PASS: 自检通过           # TTS 合成 → ASR 识别 → 大模型回答
PASS: /healthz -> ok
PASS: SSE 收到完整回复
== 全部通过 ==
```

---

## 4 配置大模型

三种方式，任选一种：

**① 网页填写（推荐）** — 右下「大模型」卡片填地址 / 模型名 / Key，
先点 **测试连接** 确认通不通（不用保存，成功会显示往返耗时和模型的回复），再点 **保存模型设置**。

**② 配置文件**

```bash
cp config/llm.example.json config/llm.json
vi config/llm.json
```

**③ 环境变量**

```bash
export DEEPSEEK_API_KEY=sk-xxxx
# 等价写法（优先级更高）：export SPEECH_AGENT_LLM_KEY=sk-xxxx
```

`config/llm.json` 字段：

| 字段 | 作用 | 示例 |
| :--- | :--- | :--- |
| `base_url` | OpenAI 兼容地址（带 `/v1`） | `https://ai-api.d-robotics.cc/v1` |
| `model` | 模型名 | `deepseek-flash` |
| `api_key` | API Key | `sk-...` |
| `system_prompt` | 系统提示词（决定人设和说话风格） | 「你是一台 RDK 语音交互机器人的助手…」 |
| `timeout_ms` | 单次请求超时 | `120000` |
| `history_turns` | 带几轮上下文 | `4` |
| `max_tokens` | 单次回答长度上限 | `300` |

**注意**：`llm.json` 里有明文 Key（权限 600），不要提交到仓库或外传。
系统提示词里建议明确「回答简短、口语化、不要 Markdown」——回答要直接朗读出来，格式符号会被一起念出来。

---

## 5 启动与启动日志

### 5.1 启动命令

```bash
bash scripts/run.sh --mic-type 6mic      # 6mic 环形阵列
bash scripts/run.sh --mic-type 4mic      # 4mic 线性阵列
./build/speech_chat_demo --help          # 全部参数
```

`scripts/run.sh` 只是设好三个资源环境变量（`SPEECH_AGENT_AUDIO_RES` / `ASR_RES` / `TTS_RES`）
再 `exec` 二进制；直接跑 `build/speech_chat_demo` 也行（这时靠自动探测找资源）。

### 5.2 启动日志怎么看

正常启动的关键行（前后穿插的 `I/V3_*` 是厂商 SDK 的日志，可以忽略）：

```
[web] listening on 0.0.0.0:8080（页面目录 /root/speech_interaction/web/）
[mic] 已取消 4 个 ADC 静音开关（card 0）
[wake] 唤醒词：土豆土豆（tdtd，重启后生效）
[mic ] 8ch 电平: ch0=-45 ch1=-44 ch2=-44 ch3=-43 ch4=-45 ch5=-46 ch6=-73 ch7=-73 dB
[cmd] 命令词 6 个：ASR 命中只当命令，不送对话
  tts      : /root/speech_interaction/tts_res，音色 x3_yifei，软件音量 65
  llm      : https://ai-api.d-robotics.cc/v1 / deepseek-flash
  asr      : 初始化中（约 30 秒：模型加载 + 会话预创建）...
  asr      : 就绪（VAD BOS/SPEECH_FINISH 断句，停顿 300ms）        ← 到这里才能开始说话
```

| 日志 | 含义 | 不正常时 |
| :--- | :--- | :--- |
| `[web] listening on` | 网页端口起来了 | 打不开网页 → 第 9 章 |
| `[mic ] 8ch 电平:` | 正式采集流每秒统计，首个窗口和状态变化时报告 | 4mic 看 ch0~3，6mic 看 ch0~5；ch6/7 是回采，静音时可无声 |
| `[wake] / [cmd]` | 唤醒词与命令词加载数量 | 数量为 0 → `res/` 不完整 |
| `tts : ... 音色` | TTS 资源与当前音色 | 报错 → 授权或资源路径 |
| `asr : 初始化中 → 就绪` | ASR 预热约 30 秒（含会话预创建 27 s） | 一直不 ready → 资源没接好 |

### 5.3 常用参数

| 参数 | 作用 | 默认 |
| :--- | :--- | :--- |
| `--mic-type 6mic\|4mic` | 阵列形态 | `6mic` |
| `--mic plughw:0,1` | 采集设备 | `plughw:0,1` |
| `--wake-gate 0\|1` | 1 = 必须先喊唤醒词 | `0`（免唤醒） |
| `--wake-window SEC` | 唤醒后连续对话窗口，5~600 | `10` |
| `--wake-word ID` | 唤醒词资源 id，重启生效 | `tdtd` |
| `--vad-endpoint` | 实时麦克风由 VAD BOS 起句、SPEECH_FINISH 收句 | 默认启用 |
| `--energy-endpoint` | 改回按能量判断起止；离线 WAV 始终按能量 | 关闭 |
| `--asr-silence MS` | 停顿多久断句，200~3000（网页滑块同款） | `500`（`settings.json`） |
| `--asr-threshold DB` | 高于底噪多少 dB 算人声，3~20 | `9` |
| `--tts-voice NAME` | 音色 | `x3_yifei`（`settings.json`） |
| `--volume N` | 软件音量 0~100（网页可调） | `65`（`settings.json`） |
| `--dac-volume N` | 硬件 DAC 音量 0~255（192 = 0 dB） | 不改 |
| `--web-port PORT` | 网页端口，0 关闭 | `8080` |
| `--duration SEC` | 跑 N 秒自动退出 | — |
| `--no-asr` / `--no-tts` | 只跑音频前端 / 只出文字 | — |
| `--wav FILE` | 把 wav（16k/mono/PCM16）当麦克风输入 | — |
| `--selftest` | 全链路自检，不占麦克风 | — |
| `--list-devices` / `--list-voices` | 列采集设备 / 列音色 | — |

命令行参数只影响**本次运行**；网页上改的设置（音色、语速、音调、断句能量、唤醒开关、系统提示词等）
会写回 `config/settings.json`，下次启动继续生效。标着 `settings.json` 的默认值就是从这里读的，
命令行给了就以命令行为准。

---

## 6 网页界面

![界面](screenshot.png)

| 区域 | 内容 | 怎么用 |
| :--- | :--- | :--- |
| 顶部 | 麦克风类型、ASR / TTS 状态灯、模型名、连接状态、⚙ | ASR 灯灭 = 还在预热，此时说话没反应 |
| 左·声源定位 | 6mic 环形罗盘（0~360°）/ 4mic 扇形（0~180°），可「旋转 90°」校准朝向 | **只有**说到唤醒词或命中命令词时才更新角度，普通闲聊不刷新 |
| 左·实时识别 | 音量条、断句门限竖线、VAD 状态、实时识别文本 | 竖线 = 底噪 + 断句能量，仅能量模式使用 |
| 左·唤醒词 / 命令词 | 当前生效的词表 | 命中时对应 chip 会亮；改 `res/cmd_word/cmd_word.json` 后重启生效 |
| 中·对话 | 气泡、分段耗时、重播，「打断」「清空对话」 | 底部输入框也能直接打字（Enter 发送 / Shift+Enter 换行） |
| 右·语音合成 | 音色、语速、音调、软件音量、硬件音量（DAC）、试听、自动朗读 | 「0 dB」把 DAC 拉到 192；「试听」不用说话就能确认喇叭通 |
| 右·对话 | 唤醒词触发对话、停顿判定、断句能量、唤醒词打断 | 停顿在空闲时应用；断句能量仅限能量模式 |
| 右·大模型 | 地址 / 模型名 / Key / 系统提示词、测试连接、保存 | 先测再存 |
| 右·统计 | 提问、回复、错误、首字耗时 | 「错误」一直涨，基本是 Key 或网络 |

### 一次对话发生了什么

1. 你说「今天天气怎么样」；
2. VTN 检测到开口 → 音量条越过门限竖线，状态变「聆听中」；
3. VAD 检测到句尾，确认停顿后让离线 ASR 定稿；
4. 送大模型（流式）→ 回答逐字出现；
5. 按句切分送 TTS → **合成一句播一句**，首句先响，不用等整段生成完；
6. 播放期间自动闭麦，避免把自己的声音当成输入（回采通道做 AEC 参考）。

---

## 7 交互规则

### 7.1 免唤醒（默认）

v1.0.10：启动脚本只查占用，正式采集只打开一次。驱动管理 ADC 静音，程序不自动复位芯片。不额外录音或落盘，首 400 ms 仅跳过统计。全零、直流异常或回采严重不平衡会告警，不中断识别。请正常 Ctrl+C，等退出后再启动。独立的 es7210-gain 服务不受程序控制。实测本板正常工作时两颗 ES7210 的 0x08 均为 0x10，不能仅凭该值判故障或强制改写。

v1.0.8：实时默认按 VAD 事件控制识别。只缓存最近 240 ms 的 REC，BOS 补送缓存并开始识别，MID、短停顿 EOS 和重复 BOS 继续当前句，SPEECH_FINISH 才正常收句。保留 10 秒上限及播放、命令词和唤醒保护。默认不再用 RAW 电平筛选，不叠加软件增益。`--asr-preroll MS` 和 `--asr-gain-db DB` 可覆盖。`--energy-endpoint` 可切换至能量模式；离线 WAV 使用能量模式。

网页「停顿判定」在语句间更新板端 VAD 超时（`--vad-eos MS` 显式指定时优先），没有额外的应用层等待。验证日志应见 `VAD BOS: preroll`、`voice end (VAD SPEECH_FINISH)`。

v1.0.6：4mic 免唤醒时主动设置 VTN 波束 1，持续输出 `AUDIO_REC` 和 `AUDIO_VAD`。默认 `--asr-source auto` 用 REC 做识别、VAD 做端点检测，不将两路重复送入 ASR。REC 缺失 500 ms 后优先用 `AUDIO_AEC0`，再无 AEC0 时回退原始混音。任一路断流超过 1 秒会尝试恢复波束，两次设置至少间隔 3 秒（切换模式除外）。开启唤醒门控时释放主动波束，恢复 SDK 唤醒选束。6mic 和手动 `--asr-source raw` 不主动设置波束。

验证：访问 `/api/state`，免唤醒 auto 模式应显示 `stats.asr_source=engine`，`stats.asr_engine_bytes` 和 `stats.asr_vad_bytes` 均持续增加。波束方向会影响拾音，请从正面及两侧验证。

`--wake-gate 0`，或网页把「唤醒词触发对话」关掉：随时说话，随时对话。

### 7.2 唤醒词模式

打开「唤醒词触发对话」后：先说 **「土豆土豆」**，页面亮一下并更新罗盘角度；
之后 **10 秒内**可以连续对话，每问一句重新计时。窗口过了要重新喊。

### 7.3 换唤醒词

资源在 `res/ivw_3.17.12/<id>/`，出厂带 `tdtd`（土豆土豆）、`xbxb`、`xsxs`、`jdgj` 等几套：

```bash
bash scripts/run.sh --mic-type 6mic --wake-word xsxs   # 重启生效
```

### 7.4 命令词

出厂 6 个：**向前走** · **向后退** · **向左转** · **向右转** · **停止运动** · **地瓜地瓜**

命中后：页面对应 chip 高亮、终端打印 `[hh:mm:ss] CMD 向前走（命令词，不送对话）`，
并且**这一句不会送大模型**——命令词后面紧跟的那条 ASR 结果也只做界面提示，
避免「向前走」被再当成一句问话。

本案例没有底盘执行机构，命中命令词只做提示；要接动作，可以在 `src/main.cpp` 的
`ET::kCommandWord` 分支里加。

新增命令词：编辑 `res/cmd_word/cmd_word.json`（`text` + `pinyin`），重启生效。

### 7.5 打断

- **■ 打断** 按钮：立即停止当前朗读；
- **唤醒词打断**（默认开）：朗读过程中喊「土豆土豆」会立刻停；普通说话、噪声、咳嗽都不会打断。

---

## 8 关闭与重启

```bash
# 前台跑着：终端里 Ctrl-C，等它打印退出信息（释放声卡要 1~2 秒）
# 后台跑着：
pkill -TERM -f "speech_chat_dem[o]"
```

**注意**：不要 `kill -9`。SIGKILL 不走 ALSA / VTN 的关闭流程，codec 可能停在半开状态，
下一次启动会报 `Device or resource busy`，或者采到全 0。真遇到了就重启板子。

后台常驻（关掉终端也不退出）：

```bash
setsid nohup bash scripts/run.sh --mic-type 6mic > /tmp/speech.log 2>&1 &
tail -f /tmp/speech.log
```

重启前确认端口和声卡都放掉了：

```bash
ss -ltnp | grep 8080
fuser -v /dev/snd/pcmC0D1c 2>/dev/null || echo "采集设备空闲"
```

---

## 9 常见问题

| 现象 | 处理 |
| :--- | :--- |
| `micphone device init failed` / `Device or resource busy` | 声卡被别的程序占着：`pgrep -af "speech_chat_demo\|arecord"`，先停掉 |
| 网页能开但一直没识别 | ASR 还在预热（约 30 s，看顶部 ASR 灯）；或 `--mic-type` 与硬件不符 |
| 网页打不开 | 电脑与板子是否同网段；`--web-port` 是否被改。板上 `curl 127.0.0.1:8080/healthz` 返回 `ok` 说明服务正常，问题在网络 |
| 没人说话却识别出字 | 看启动日志 `[mic ]` 那行：只有 4 路有信号却用了 `--mic-type 6mic`，波束 / DOA 会算错 |
| `[mic ] ⚠ 只有 N 路有信号` | 麦阵没接全，或第二颗 ES7210 的 PGA 没修 → 3.3 |
| `[mic ] ⚠ 8 路都是数字静音（全 0）` | 整条采集链没出声，`arecord` 也全 0 → 重启板子 |
| `plughw:0,1 overrun occurred` / `read failed:-32` | CPU 被别的进程抢满；采集缓冲已开到约 1 s，把占用 CPU 的进程停掉 |
| 说话被切碎 | 调低「断句能量」（如 10 → 8 dB）或调大「停顿判定」 |
| 噪声大时句子不结束 | 调高「断句能量」；默认由模型判停，最长 10 秒强制收句；能量门限仅能量模式有效 |
| 有文字但没声音 | 看右侧「硬件音量（DAC）」是否太低，点「0 dB」；或 `bash scripts/audio_volume.sh` 查 / 设 DAC 音量 |
| 回答很慢 / 错误数一直涨 | 「大模型」卡片点**测试连接**，分清是 Key、地址还是网络 |
| 说唤醒词没反应 | 唤醒窗口过了要重新喊；或 `--wake-word` 指定的资源不存在 |
| 回答刚结束就开口，前半句没识别到 | 4mic 默认 auto 模式下，查看 `/api/state` 的 `stats.asr_source`。免唤醒为 `engine` 或 `aec` 时，回复结束后保护 160 ms，不再额外等静音；若回退 `raw`，仍有 800 ms 保护并等待静音。播放中请用唤醒词打断。 |
| 罗盘角度不更新 | 正常行为：只有唤醒词 / 命令词命中才重新定位，普通对话不刷新 |

---

## 10 附录

### 10.1 逐通道电平：`mic_levels`

网页上只有一个「最大电平」，看不出是哪一路麦在响。查麦阵（哪几路有线、哪几路是死的、
有没有串扰）用这个工具（会占用麦克风，先停掉主程序）：

```bash
./build/mic_levels                  # Ctrl-C 退出
./build/mic_levels --duration 10    # 录 10 秒自动退出并打汇总表
./build/mic_levels --list           # 列出采集设备
```

### 10.2 只跑一部分

```bash
bash scripts/run.sh --mic-type 6mic --no-tts    # 只出文字，不出声
bash scripts/run.sh --mic-type 6mic --no-asr    # 只跑音频前端 + 网页（看波形/罗盘）
./build/speech_chat_demo --selftest             # TTS → ASR → 大模型，不占麦克风
./build/speech_chat_demo --wav test.wav         # 用录音文件跑一遍完整对话
```

### 10.3 HTTP 接口

| 接口 | 用途 |
| :--- | :--- |
| `GET /healthz` | 存活检查，返回 `ok` |
| `GET /api/state` | 当前状态：角度、识别、对话、统计 |
| `GET /api/events` | SSE 事件流（页面就是靠它实时刷新） |
| `POST /api/chat` | `{"text":"..."}` 直接提问，不占麦克风 |
| `POST /api/speak` | 朗读一段文本 |

```bash
curl -s http://127.0.0.1:8080/api/state | head -c 300
curl -s -X POST http://127.0.0.1:8080/api/chat -H 'Content-Type: application/json' -d '{"text":"用一句话介绍你自己"}'
```
