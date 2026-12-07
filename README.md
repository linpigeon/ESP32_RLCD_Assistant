# ESP32_RLCD_Assistant

基于 **ESP32-S3-RLCD-4.2**（4.2 英寸 400×300 全反射单色屏，16MB Flash + 8MB Octal PSRAM）的桌面智能助手，包含原生 **ESP-IDF v6.1 固件** 与 **Windows WPF (.NET 8) 桌面管理上位机**。

## 仓库结构

```text
ESP32_RLCD_Assistant/
├── firmware/   # ESP-IDF v6.1 + LVGL v9.3 + ESP-SR 板端固件（见 firmware/README.md）
└── manager/    # Windows WPF (.NET 8) 桌面管理与遥测上位机（见 manager/README.md）
```

## 核心特性

- **极简三栏反射屏 UI（400×300 1bpp）**
  - **顶栏状态带**：Wi-Fi、蓝牙、温湿度（SHTC3）、电费余额（MQTT）、麦克风/语音状态、电量百分比。
  - **左上时钟与实况天气**：46px 大时钟 + 日期/星期 + 和风天气实况、风力、温差湿度，以及和风官方气象预警胶囊（支持多预警轮播与与日期同屏共存）。
  - **左下 AI 额度与主机监控双卡**：
    - 左卡（50/50 对半布局）：Gemini / Kimi 与 DeepSeek 额度进度条、并行 Agent 工作状态徽标（空闲/工作中/待审批/已完成），以及基于官方定价与缓存命中率推算的 DeepSeek 剩余可用 Token 估算。
    - 右卡：PC CPU/内存/GPU/网速实时监控（EAH1 UDP/BLE 协议）与 Windows 正在播放媒体卡片自动切换。
  - **右栏日程与整月日历**：
    - 标题带优化圆角年月徽章（`2026年12月`，展开月历时反色突出）与完整当天农历（干支年 + 月 + 日）及二十四节气/节日倒计时。
    - 周条 + 课程/日程卡片（支持 `.ics` 导入与滚动查看）。
    - 长按 `BOOT` 展开 6×7 整月日历，带周一到周日表头、内置 9px 微字库每日农历/节气/节日标注、今日细框与日程标记点。
- **离线语音唤醒与多轮对话**
  - 内置 **ESP-SR AFE + MultiNet7** 离线唤醒与退出词识别（含 ESP-SR 2.6.1 MultiNet7 `rnnt_beams` 跨核 UAF 链接器补丁，已通过长时连续挂机稳定性验证）。
  - 支持本地语音回复与云端语音对话（DeepSeek / Kimi），并在板端弹窗实时展示识别与回复状态。
- **内置 Web 控制台 & Windows 上位机**
  - 局域网 Web 控制台支持配置管理、日程 `.ics` 导入、气象预警测试、SD 卡文件管理、实时日志查看与在线 OTA 升级。
  - `manager/` 提供 WPF 桌面管理工具，支持多设备档案（DPAPI 加密凭据）、EAH1 电脑遥测与媒体同步、Agent 状态上报、语音链路与一键 OTA。

## 快速烧录（使用 Release 预编译固件）

从本仓库 **Releases** 页面下载对应版本产物：

1. **首次整机烧录**（解压 `esp32_rlcd_assistant-v1.0.0-full-flash.zip`）：
   ```bash
   python -m esptool --chip esp32s3 -p COMx -b 460800 \
     --before default-reset --after hard-reset write-flash \
     --flash-mode dio --flash-size 16MB --flash-freq 80m \
     0x0      bootloader.bin \
     0x8000   partition-table.bin \
     0xf000   ota_data_initial.bin \
     0x40000  esp32_rlcd_assistant.bin \
     0xa40000 srmodels.bin
   ```
2. **SD 卡外置字体**（可选，推荐）：将 `esp32_rlcd_assistant-v1.0.0-sd-fonts.zip` 解压到 FAT32 SD 卡根目录（保证存在 `/data/cn_*.bin`），开机自动加载 `cn_11/14/16/18b`。
3. **日常升级（OTA）**：直接在设备 Web 控制台或 `manager` 固件维护页上传 `esp32_rlcd_assistant-v1.0.0-ota.bin`。

## 从源码构建

### 1. 固件 (`firmware/`)
环境要求：**ESP-IDF v6.1**（目标芯片 `esp32s3`）。

```bash
cd firmware
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

更多细节、分区表与开发工具见 [firmware/README.md](firmware/README.md)。

### 2. Windows 上位机 (`manager/`)
环境要求：**.NET 8 SDK**（Windows）。

```bash
cd manager
dotnet build Esp32AssistantManager.sln -c Release
dotnet test Esp32AssistantManager.Tests/Esp32AssistantManager.Tests.csproj -c Release
```

更多说明见 [manager/README.md](manager/README.md)。
