# ESP32 板载语音链路

当前硬件链路为：ES7210 双麦（16 kHz 原生）→ 自适应双麦相干合并 / 80 Hz 高通去直流 / 板端自适应底噪 VAD（300 ms 预滚，静默停发）→ ESP32 Opus 编码（60 ms）→ UDP 6000（EAV1）→ 上位机 DeepSeek ASR / Whisper + “牢大”唤醒 + DeepSeek 对话 + Edge-TTS → UDP 6000 → ESP32 Opus 解码 → ES8311（16 kHz 原生直出，首尾 10 ms 防爆音淡入淡出）播放。电脑麦克风和默认扬声器不再参与对话。

板级引脚与小智官方 RLCD-4.2 一致：MCLK=16、BCLK=9、WS=45、DIN=10、DOUT=8、PA=46、I2C=13/14。ES7210 与 ES8311 统一工作在 **16 kHz / 16-bit**，彻底省去 24kHz↔16kHz 重采样失真与 CPU 消耗。

- `components/bsp/bsp_audio.c`：16 kHz I2S 双工、ES7210 双麦输入增益、ES8311 输出和 PA 开关。
- `components/app_core/host_audio.c`：60 ms Opus 帧、UDP 6000、自适应双麦与 80 Hz 高通前端、板端自适应底噪 VAD（300 ms 预滚 + 540 ms 尾挂）、内置 Flash / SD 卡热替换 `wake_man.wav` 0 延迟播报、10 ms 防爆破音淡入淡出，以及 `audio_tx`（36 KB @PSRAM）/ `audio_rx`（32 KB @PSRAM）独立任务。
- `main/main.c`：联网后调用 `host_audio_start(HOST_AUDIO_DEFAULT_PORT)`；播报期间短按 KEY 可立即触发 `host_audio_trigger_barge_in()` 打断。

## EAV1 协议（UDP 6000，兼容扩展 type 6~9）

EAV1 包头固定 12 字节（小端）：`EAV1`、类型、格式（`1`=Opus 16kHz 单声道，控制包为 `0`）、负载长度（16 位）、序号（32 位）。

- `0`（板 → PC）：麦克风 Opus 音频帧（最大 512 字节）
- `1`（PC ↔ 板）：`SessionStart` 会话握手（HMAC-SHA256 签名）
- `2`（PC → 板）：`PlaybackBegin` 开始下行 TTS 播报（HMAC 签名）
- `3`（PC → 板）：`PlaybackFrame` 下行 Opus 播放帧
- `4`（PC → 板）：`PlaybackEnd` 结束下行播报并 10 ms 淡出关 PA（HMAC 签名）
- `5`（PC → 板）：`SessionStop` 结束会话（HMAC 签名）
- `6`（PC ↔ 板）：`WakeEvent`（PC 下发触发板端 0 延迟播报内置/SD 卡 `wake_man.wav` 并回签 ACK；亦预留板端本地唤醒上报）
- `7`（板 → PC）：`SpeechStart` 板端 VAD 检测到人声开始（HMAC 签名）
- `8`（板 → PC）：`SpeechEnd` 板端 VAD 检测到人声结束，上位机可立即送 ASR 免等 750 ms（HMAC 签名）
- `9`（板 → PC）：`BargeIn` 播报打断通知，上位机立即中止当前 `PlayAsync` 与旧对话轮次（HMAC 签名）

控制包（`type 1/2/4/5/6/7/8/9`）均以 64 字节 ASCII 管理令牌对前 12 字节包头计算 32 字节 HMAC-SHA256 附于负载；SHA 计算使用内部 DRAM 缓冲，避免硬件 SHA DMA 触碰 PSRAM。完整上位机契约与下一阶段 ESP-SR 升级说明见 `ESP32_Assistant_Manager/docs/voice_interaction.md` 与 `firmware_voice_upgrade_guide.md`。

## 内存与电源约束

内部 RAM 预算需要同时覆盖 I2S DMA、BLE、Wi-Fi 和网页。`bsp_audio_init()` 在传感器阶段提前分配 DMA；`audio_tx`（36 KB）与 `audio_rx`（32 KB）任务栈及 Opus 编解码/预滚缓冲全放 PSRAM，LVGL 两块 32 KB 绘制缓冲也默认放 PSRAM。不要把 LVGL 缓冲或音频任务栈改回内部 RAM 而不重新做完整启动检查。
