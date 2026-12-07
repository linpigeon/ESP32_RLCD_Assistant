# 板载语音交互开发说明

## 当前架构

语音输入、输出硬件位于 ESP32-S3-RLCD-4.2（ES7210 双麦 + ES8311 扬声器）。语音预处理、VAD、ASR、DeepSeek 对话与神经语音合成目前在上位机执行，模型密钥仅加密保存在本机，不下发给开发板。

```text
ES7210 双麦 → 24kHz PCM → ESP32 重采样 16kHz → Opus(60ms) → UDP 6000 (EAV1)
  → 上位机去直流 / 80Hz 高通 / 自动增益归一化 + 自适应底噪 VAD（360ms 预滚）
  → DeepSeek ASR（默认）或本地 faster-whisper 识别
  → “牢大”唤醒检查（兼容 老大/老达/劳大/捞大/脑大）→ 播报原版 wake_man.wav（“Man!”）
  → DeepSeek 对话（deepseek-flash，内置联网搜索/网页读取/可选深度思考 + 实时设备/电脑/日程上下文）
  → 微软晓晓柔和神经女声（Edge-TTS，离线自动回退本地 OneCore Yaoyao / SAPI）
  → Opus(16kHz/32kbps/60ms) → UDP 6000 → ESP32 重采样 24kHz → ES8311 扬声器
  → 播报结束后自动保持 15 秒持续对话窗口（支持“再见/拜拜/退下”退出）
```

现有 EAH1 UDP 5005 / BLE GATT 只同步 AI 状态（`idle / listening / thinking / speaking / error`）和不超过 96 字节 UTF-8 的字幕文本，不传音频或密钥。

> 面向下一阶段 **ESP32-S3 固件端升级（ESP-SR AFE 双麦降噪 / AEC / 本地唤醒 / 语音打断）** 的详细交接文档，见 [firmware_voice_upgrade_guide.md](firmware_voice_upgrade_guide.md)。

## 使用方式

1. 烧录支持板载音频与 EAV1 签名控制包的 `ESP32_Assistant_IDF` 固件。
2. 在「本机与连接设置」填写 64 位管理令牌、ESP32 UDP 地址和 **DeepSeek API Key**（语音识别与对话共用该密钥，不再依赖 Kimi Key）。
3. 打开「AI 语音交互」，在「板载语音」卡片中可配置：
   - **语音识别引擎**：`DeepSeek ASR（云端，默认）` / `本地 Whisper（离线，自动发现 .venv-whisper）`
   - **DeepSeek 对话模型**：`deepseek-flash`（默认，原生支持服务端联网搜索）/ `deepseek-v4-pro` / `deepseek-chat`
   - **能力开关**：`内置联网搜索（Web Search）`、`深度思考（Thinking）`、`持续对话（播报后 15 秒免唤醒）`
   - **播报音色**：`晓晓（柔和自然女声，默认）` / `晓伊（轻柔甜美女声）` / `本地 Yaoyao（离线女声）`
4. 点击「启动语音交互」，对开发板说 **“牢大”**，开发板会先回应一声原版 **“Man!”**，随后可直接说出问题或连说“牢大，今天天气怎么样”。
5. 每次回复结束后 15 秒内可直接追问；说出“再见 / 拜拜 / 退下 / 结束对话 / 不用了”可立即结束持续对话；也可点击「清空对话记忆」开始新话题。

语音传输固定使用 UDP，即使 EAH1 遥测选择 BLE 也一样。电脑和开发板需位于同一局域网，防火墙需允许上位机临时 UDP 端口及开发板 UDP 6000。

## 实时上下文注入

每次向 DeepSeek 发起语音对话时，上位机会自动把以下实时上下文写入 `system` 提示词：
- 当前本地日期、时间与星期；
- 电脑名称、CPU / 内存占用与当前播放媒体；
- 设备配置城市、天气、室内温湿度、电池、电费；
- 设备日程概况与**今日及未来 14 天内最多 15 条具体日程**（自动拉取缓存 `GET /api/sched?all=1`，离线时回退本机 `IcsEvents` 预览）。

## 音频协议 EAV1

音频与 EAH1 完全分离，使用 UDP 6000。所有整数小端，包头 12 字节：

| 偏移 | 长度 | 内容 |
|---:|---:|---|
| 0 | 4 | Magic `EAV1` |
| 4 | 1 | 类型：`0` 麦克风，`1` 会话开始，`2` 播放开始，`3` 播放帧，`4` 播放结束，`5` 会话停止 |
| 5 | 1 | 格式：`1` = Opus / 16kHz / 单声道，控制包为 `0` |
| 6 | 2 | 负载长度：音频帧最大 512 字节，签名控制包固定 32 字节 |
| 8 | 4 | 音频帧序号或控制包递增防重放序号 |
| 12 | N | Opus 负载（`type=0,3`）或 HMAC-SHA256 签名（`type=1,2,4,5`） |

控制包（`type=1,2,4,5`）使用 64 位管理令牌的 ASCII 字节对前 12 字节包头计算 HMAC-SHA256 附在 `packet[12..44]`。每帧是 60ms、960 个 16kHz 采样。音频帧负载本身不加密，仍仅适合可信局域网使用。

## 音频前端与排障

- **前端预处理**：每段送识 WAV 经过去直流偏置 → 80Hz 高通滤波 → 自动增益归一化（最高 ×12 并防削波）；自适应底噪滞回 VAD，360ms 预滚动，至少 2 帧有效语音才提交。
- **排障日志与录音样本**：每次收到语音会在「电脑资源监控 → 运行日志」输出时长、原始 RMS、峰值、底噪与增益倍数，并自动将最近一段送识音频写入 `%LOCALAPPDATA%\Esp32AssistantManager\last_utterance.wav`。
- **自定义唤醒音效**：内置原版 `tools/wake_man.wav`；如需自定义，替换 `%LOCALAPPDATA%\Esp32AssistantManager\wake_man.wav` 即可热重载生效。

## 代码位置

- `Services/Esp32AudioService.cs`：EAV1 UDP、HMAC 控制包、Opus 编解码、自适应 VAD 与音频预处理。
- `Services/DeepSeekAsrService.cs`：DeepSeek 官方 ASR（`POST https://api.deepseek.com/v1/tools/asr`）。
- `Services/WhisperCommandService.cs` + `tools/whisper_worker.py`：本地离线 faster-whisper（自动发现 `.venv-whisper`）。
- `Services/DeepSeekChatService.cs`：DeepSeek 对话（`deepseek-flash` + 内置联网搜索/网页读取/深度思考 + 口语文本清理 + 多轮上下文）。
- `Services/VoiceTtsService.cs` + `tools/tts_worker.py` + `tools/wake_man.wav`：Edge-TTS 柔和神经女声、Windows OneCore Yaoyao 离线兜底与“Man!”唤醒音效缓存。
- `Services/VoiceAssistantService.cs`：“牢大”唤醒、持续对话状态机、自动休眠与语音退出。
- `ViewModels/DeviceManagementViewModel.Calendar.cs`：设备日程缓存拉取与近期 14 天上下文格式化。
- 固件侧：`components/bsp/bsp_audio.c`（ES7210 / ES8311 / I2S）、`components/app_core/host_audio.c`（板端采集、重采样、Opus 和 UDP）。
