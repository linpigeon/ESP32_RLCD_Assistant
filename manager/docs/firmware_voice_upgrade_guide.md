# ESP32-S3 固件端语音升级开发文档（交接至 `ESP32_Assistant_IDF`）

> 本文档面向 `ESP32_Assistant_IDF`（目标板：ESP32-S3-RLCD-4.2，音频编解码：ES7210 双麦 + ES8311 扬声器）的下一阶段固件开发，完整记录当前上位机已生效的接口契约，并给出板端 **ESP-SR（AFE 双麦降噪 / AEC / 本地唤醒“牢大” / 全双工打断）** 的升级方案与验收清单。

---

## 1. 当前上下位机现状与分工

上位机（`ESP32_Assistant_Manager`）已完成第一阶段全部升级，当前链路如下：

```text
[ESP32-S3] ES7210 双麦 → 24kHz PCM → 重采样 16kHz → Opus(60ms) → UDP 6000 (EAV1)
  → [上位机] 去直流/80Hz高通/自动增益归一化 + 自适应底噪 VAD（360ms 预滚）
  → DeepSeek ASR (POST /v1/tools/asr) 或本地 faster-whisper
  → 唤醒词“牢大”（兼容 老大/老达/劳大/捞大/脑大）→ 播报原版 wake_man.wav（“Man!”）
  → DeepSeek 对话（deepseek-flash，内置联网搜索 + 网页读取 + 可选深度思考 + 自动注入本机/设备/近期14天日程上下文）
  → 微软晓晓柔和神经女声（Edge-TTS，离线自动回退本地 OneCore Yaoyao）
  → Opus(16kHz/32kbps/60ms) → UDP 6000 (EAV1)
  → [ESP32-S3] Opus 解码 → 重采样 24kHz → ES8311 扬声器
  → 播报后自动进入 15 秒免唤醒持续对话窗口（说“再见/拜拜/退下”退出，超时自动休眠）
```

### 当前架构的遗留痛点（需要固件端解决）

1. **云端 ASR 空转消耗**：上位机处于持续收音监听状态，环境说话或突发声响一旦过 VAD 仍会调用 DeepSeek ASR 判断是否含“牢大”。
2. **仅支持半双工（不能语音打断）**：播报期间上位机强制关闭收音，且板端无 AEC（回声消除），无法在播报中途喊“牢大”打断。
3. **远场与嘈杂环境收音受限**：ES7210 硬件双麦尚未通过 ESP-SR AFE 做双麦波束成形（BSS）和硬件参考通道回声消除（AEC）。
4. **唤醒回应仍有一次网络往返延迟**：唤醒词识别目前在上位机完成，再把 `wake_man.wav` 推回板端播放；若下沉到板端，可做到本地 0 延迟播放 “Man!”。

---

## 2. 上位机已生效的精确接口契约（改固件必须保持兼容）

### 2.1 EAV1 音频协议（UDP 6000）

所有多字节整数均为**小端序**，固定 12 字节包头：

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 4 | Magic | ASCII `EAV1` |
| 4 | 1 | `type` | `0`=麦克风上行帧，`1`=SessionStart，`2`=PlaybackBegin，`3`=PlaybackFrame，`4`=PlaybackEnd，`5`=SessionStop |
| 5 | 1 | `format` | `1`=Opus 16kHz 单声道（`type=0,3`）；控制包写 `0` |
| 6 | 2 | `payload_len` | 音频帧 ≤ 512 字节；签名控制包固定为 `32` |
| 8 | 4 | `seq` | 控制包为严格递增防重放序号（从当前 Unix 秒起递增）；音频帧为帧序号 |
| 12 | N | `payload` | Opus 数据（`type=0,3`）或 32 字节 HMAC-SHA256 签名（`type=1,2,4,5`） |

**控制包 HMAC-SHA256 鉴权规则**（对照 `Esp32AudioService.CreateSignedControlPacket`）：

```text
key     = 64 位十六进制管理令牌的 ASCII 字节（64 bytes，与 EAH1/HTTP 共用）
message = packet[0..12]
tag     = HMAC-SHA256(key, message)  // 写入 packet[12..44]，总长 44 字节
```

**音频帧参数**：
- 采样率：`16000 Hz`，单声道，16-bit PCM；
- 帧长：`60 ms`（`960` 个采样点）；
- 下行 Opus 编码：VOIP 模式，`32 kbps`，复杂度 `5`，上位机每 `~58 ms` 定速发送一帧；
- 播放结束时序：末帧后等待 `100 ms` → 发送 `PlaybackEnd(4)` → 上位机再静默 `260 ms` 后清空录音缓冲并重新接收语音。

### 2.2 EAH1 AI 状态同步（UDP 5005 / BLE）

- `ai.state`：`idle` / `listening` / `thinking` / `speaking` / `error`
- `ai.message`：最多 `96` 字节 UTF-8（上位机已做截断保护，固件屏幕直接渲染即可）
- 语音触发时的典型状态序列：
  1. `listening`：`板载麦克风已就绪（DeepSeek ASR），请说“牢大”`
  2. `speaking`：`man`（唤醒瞬间）
  3. `thinking`：`识别：<用户指令>`
  4. `speaking`：`<DeepSeek 回答>`
  5. `listening`：`持续对话中（15秒内可直接追问，说“再见”结束）`
  6. `listening`：`对话已自动休眠，等待下一次“牢大”`

### 2.3 HTTP 实时上下文依赖接口（TCP 80）

上位机每次语音提问前会自动收集设备实时数据注入 DeepSeek：
- `GET /api/state`：提供 `weather`、`indoor`、`power`、`electricity`、`sched`（`today/tomorrow/total`）。
- `GET /api/sched?all=1`：返回日程 JSON（上位机支持 `{"items":[...]}` 或根数组；每个元素支持 `date` + `time`/`end_time` 或 `start`/`end` ISO 时间、`all_day`、`title`/`summary`、`location`）。只要 `GET /api/state` 的日程计数变化或距离上次拉取超过 60 秒，上位机即自动刷新并缓存。

---

## 3. 固件端分阶段升级方案

### 阶段一：ES7210 硬件增益与收音质量核对（优先验证）

在引入 ESP-SR 之前，先借助上位机现有的录音诊断功能确认硬件音频链没有失真或增益过小：

1. 打开上位机「电脑资源监控 → 运行日志」，对着开发板 30cm / 1m 正常说话，观察日志：
   ```text
   语音诊断：收到板载语音 1.80s（原始 RMS 0.0420，峰值 0.412，底噪 0.0045，增益 ×2.0）
   ```
2. 直接试听上位机自动保存的送识样本：`%LOCALAPPDATA%\Esp32AssistantManager\last_utterance.wav`。
3. **ES7210 调校目标**：
   - 正常 50cm 说话：`RawRms` 落在 **`0.03 ~ 0.15`**，`RawPeak` 落在 **`0.30 ~ 0.85`**；
   - 环境安静时：`NoiseFloor < 0.008`；
   - 避免 `RawPeak >= 0.98`（削波爆音会严重破坏 ASR）或 `RawRms < 0.008`（被底噪淹没）；
   - 若目前 `24kHz → 16kHz` 重采样只是简单线性插值，建议改为带低通抗混叠滤波的 3:2 抽取（或直接将 ES7210/ES8311 I2S 时钟统一配为 `16kHz`，彻底省去双端重采样损耗和 CPU 占用！）。

### 阶段二：集成 `esp-sr` AFE（双麦降噪 + 回声消除 + 板端 VAD）

引入乐鑫官方组件 `espressif/esp-sr`（通过 `idf_component.yml`）：

1. **输入通道布局（推荐 `MMR` 或 `MM`）**：
   - ES7210 通道 1/2 接板载双麦（`M`, `M`）；
   - 若硬件把 ES8311 扬声器信号回采到了 ES7210 通道 3（或软件环回下行播放 PCM 作为参考通道 `R`），配置 AFE 输入格式为 **`"MMR"`** 以启用 **硬件/软件 AEC（回声消除）**；若暂无参考通道，先配 **`"MM"`** 启用双麦波束成形（BSS）与降噪（NS）。
2. **AFE 推荐配置（ESP32-S3 + PSRAM）**：
   - `afe_type = AFE_TYPE_SR`，`afe_mode = AFE_MODE_LOW_COST`（或 `HIGH_PERF`，视 PSRAM/CPU 裕量）
   - `aec_init = true`（有参考通道时）
   - `se_init = true`（双麦语音增强/降噪）
   - `vad_init = true`，`vad_mode = VAD_MODE_3`（可先从 `VAD_MODE_2` 起调）
   - `wakenet_init = true` / `mn_init = true`（见阶段三）
   - `pcm_config.sample_rate = 16000`
3. **AFE 输出接入 Opus 编码**：
   - `afe->fetch()` 吐出经过降噪+回声消除后的干净 16kHz 单声道帧（通常 512 samples = 32ms），在环形缓冲攒够 `960 samples (60ms)` 后送现有 Opus 编码器发出。

### 阶段三：板端离线唤醒“牢大” + 本地 0 延迟播放 “Man!”

#### 3.1 唤醒词实现选型（针对自定义中文词“牢大”）

| 方案 | 原理 | 优点 | 注意点 |
|---|---|---|---|
| **方案 1（最实用）：ESP-SR `MultiNet7` 中文拼音自定义词** | 用 `esp_mn_commands_add(1, "lao da")` 注册短语，常驻监听（或配 WakeNet/VAD 门控） | **无需重新训练模型**，直接支持任意中文拼音（如 `lao da`、`ni hao lao da`），还能顺手加“闭嘴/停下/下一首”等本地快捷指令 | 需调高触发阈值避免日常聊天误唤醒；建议加“你好牢大”或限定 VAD 能量门限 |
| **方案 2：定制 WakeNet9 模型** | 向乐鑫提交自定义唤醒词训练 | 抗误触发率最高、功耗最低 | 需要训练流程与周期，不能随时改词 |
| **方案 3（过渡方案）：板端 AFE 降噪 + 板端 VAD 门控，唤醒判定仍留上位机** | 仅在 AFE 检测到 `VAD_SPEECH` 时才发 UDP Opus 包，静默期停发 | 改动最小、立刻大幅降带宽与上位机 CPU，但环境说话仍会调云端 ASR | 适合先验证 AFE 音质再上本地唤醒 |

> **推荐路线**：先按 **方案 3** 调通 AFE 降噪与 AEC 音质，再启用 **方案 1（MultiNet7 `lao da`）** 实现板端本地唤醒。

#### 3.2 板端本地 0 延迟播放 “Man!”

- 将上位机已处理好的 [wake_man.wav](file:///d:/Project/ESP32_Assistant/ESP32_Assistant_Manager/Esp32AssistantManager/tools/wake_man.wav)（16kHz / 16-bit / 单声道，仅 `36 KB`！）放到固件分区（SPIFFS / LittleFS / 嵌入 `EMBED_FILES` 只读 Flash，或直接放 SD 卡 `/sdcard/audio/wake_man.wav`）。
- 板端检测到“牢大”后：
  1. 立即通过 ES8311 本地播放 `wake_man.wav`（**0 网络延迟**）；
  2. 同步向主机发 EAV1 `WakeEvent` 控制包（见第 4 节），并开启向主机上传后续指令 Opus 流；
  3. 上位机收到 `WakeEvent` 后直接进入“已唤醒等指令”状态，**不再重复回播 “Man!”**，也不再要求这段指令里包含“牢大”。

---

## 4. 建议的 EAV1 协议扩展（向后兼容 V1）

保持现有 `Magic = EAV1` 与 12 字节包头完全不变，仅扩展 `type` 枚举（所有新增控制包继续使用 `type=1..5` 相同的 **32 字节 HMAC-SHA256 签名**，保证安全且老版本可直接忽略未知 type）：

| `type` | 方向 | 名称 | 语义 |
|---:|---|---|---|
| `0` | 板 → PC | `MicrophoneFrame` | 现有：16kHz Opus 音频帧（升级后为 AFE 降噪后音频） |
| `1` | PC ↔ 板 | `SessionStart` | 现有：建立音频会话（HMAC 鉴权） |
| `2` | PC → 板 | `PlaybackBegin` | 现有：开始下行 TTS 播报（HMAC 鉴权） |
| `3` | PC → 板 | `PlaybackFrame` | 现有：下行 Opus 播报帧 |
| `4` | PC → 板 | `PlaybackEnd` | 现有：结束下行 TTS 播报（HMAC 鉴权） |
| `5` | PC → 板 | `SessionStop` | 现有：结束音频会话（HMAC 鉴权） |
| `6` | **板 → PC** | **`WakeEvent`（新增）** | 板端已本地识别“牢大”并播放了本地 `Man!`，上位机直接开启指令窗口并免重复播 `Man!` |
| `7` | **板 → PC** | **`SpeechStart`（新增，可选）** | 板端 AFE VAD 检测到人声开始 |
| `8` | **板 → PC** | **`SpeechEnd`（新增，可选）** | 板端 AFE VAD 检测到人声结束，上位机可立即截断送 ASR（无需再等 750ms） |
| `9` | **板 → PC** | **`BargeIn`（新增）** | 播报期间板端检测到唤醒词/打断，板端已立即停播，通知上位机立刻中止当前 `PlayAsync` 与旧对话轮次 |

> **兼容策略**：固件实现 `type 6~9` 时，先保持对现有 `type 0~5` 的完整支持；等固件侧跑通后，上位机只需在 `Esp32AudioService.ReceiveLoopAsync` 与 `VoiceAssistantService` 中增加这 4 个事件的分支处理，即可无缝升级到端云全双工。

---

## 5. 全双工与语音打断（Barge-In）状态机建议

开启 AEC 后，板端 `host_audio` 任务可按以下状态机运行：

```text
[IDLE_WAKE] ──(MultiNet 识别 "lao da")──► 播放本地 wake_man.wav + 发 WakeEvent(6) ──► [STREAMING_CMD]
                                                                                           │
[IDLE_WAKE] ◄──(持续窗口 15s 超时 / 上位机发休眠或结束)─── [LISTENING_FOLLOWUP] ◄──(PlaybackEnd)── [PLAYING_TTS]
                                                                │                                  │
                                                                ├─(AFE VAD 检测到追问)──► [STREAMING_CMD]
                                                                │                                  │
                                                                └──────────(AEC 下检测到 "lao da" 打断)──► 停播+清队列+发 BargeIn(9)+播 wake_man.wav ──► [STREAMING_CMD]
```

**播报打断关键点**：
1. 处于 `PLAYING_TTS` 时，AFE 必须持续喂入 **麦克风双通道 + 当前送往 ES8311 的参考通道 PCM**（对齐延迟建议实测校准在 1~2 帧内）。
2. 触发打断瞬间：立即清空 I2S/Opus 下行播放队列、静音淡出（10ms 防爆破音）、发 `BargeIn(9)`、播放 `wake_man.wav` 并切回 `STREAMING_CMD`。

---

## 6. ESP32-S3 资源预算与任务规划建议

| 项目 | 建议配置 | 说明 |
|---|---|---|
| **Flash 模型分区** | 在 `partitions.csv` 新增 `model` 分区（约 `3 ~ 5 MB`，视 MultiNet7 + AFE 选型） | `esp-sr` 要求模型存放于独立 `model` 数据分区 |
| **PSRAM** | 启用 Octal PSRAM + `CONFIG_SPIRAM_USE_MALLOC` | AFE + MultiNet7 约占 `1.5 ~ 3 MB` PSRAM |
| **CPU 核绑定** | `afe_feed` / `afe_fetch` 绑 **Core 1**；Wi-Fi / LWIP / LVGL 留在 **Core 0** | 避免 RLCD 刷新与网络中断导致 I2S/AFE 掉帧 |
| **任务栈** | `afe_feed` `4 KB`；`afe_fetch` `6~8 KB`；`opus_enc/dec` `16~24 KB`（Opus 栈占用大，优先放 PSRAM 或静态堆） | 可通过上位机「诊断与日志 → FreeRTOS 任务栈 %」实时监控 |
| **音频时钟** | 优先将 ES7210 与 ES8311 统一设为 `16kHz` | 消除 24kHz↔16kHz 重采样失真与 CPU 消耗 |

---

## 7. 固件改造验收清单

- [ ] **收音基线**：50cm 说话时上位机日志 `RawRms` 在 `0.03~0.15`、`RawPeak < 0.90`，试听 `last_utterance.wav` 人声清晰无底噪/爆音。
- [ ] **AFE 生效**：开启电风扇或背景音乐时，人声转写准确率明显高于直采。
- [ ] **AEC 生效**：ES8311 播放长回答期间，AFE 输出波形中扬声器回声被显著抑制，不会误触发自激。
- [ ] **本地唤醒“牢大”**：安静与轻微背景音环境下喊“牢大”，板端 `< 200ms` 播放本地 `Man!`，不说话时不向电脑发音频包。
- [ ] **持续对话衔接**：播报结束后 15 秒内直接追问可连续对话，说“再见”后立即回到仅本地唤醒待机。
- [ ] **语音打断（Barge-In）**：播报中途喊“牢大”，扬声器立即停播并响应新指令，无 I2S 卡死或 Opus 解码报错。
- [ ] **稳定性**：通过上位机「诊断与日志」观察连续对话 10 轮后，内部 RAM / PSRAM 无持续泄漏，各 FreeRTOS 任务栈使用率 `< 80%`。
