# ESP32 Assistant Manager

Windows WPF 上位机，用于集中管理 ESP32 Assistant 的设备功能、电脑遥测和板载语音。

## 设备管理

- 总览：时间、Wi-Fi、电池、室内环境、天气、电费、日程和外部服务健康状态。
- 服务配置：和风天气、MQTT、NTP，以及设备端 Kimi/DeepSeek 额度查询。
- 日程日历：选择 ICS 后本地预览日期、时间、标题和地点，支持常见重复规则、设备 ICS 读取、上传下载和确认后解析导入。
- SD 存储：容量和文件列表、上传、下载、删除、SD 日志。
- 诊断日志：双核 CPU、内存、任务栈、电源策略和电源管理测试，不显示功耗估算。
- 设备日志：内存/SD 日志切换、2.5 秒自动刷新、暂停、关键字过滤、自动滚动和导出；轮询仅在日志页面打开时运行。
- 固件维护：带上传进度的应用 OTA、运行分区信息和设备重启。
- 电脑监控：EAH1 UDP/BLE 遥测、独立资源采样和自动推送。
- AI 交互：EAV1 板载语音、Whisper、Kimi 对话、中文合成和额度显示。
- 正在播放：通过 Windows 系统媒体会话读取浏览器、网易云音乐等应用的标题、艺术家、来源和播放状态，使用 EAH1 `media` 字段同步到 ESP32 预留区媒体视图。设备必须刷入支持 `media=5` 的固件，旧固件会返回 ACK 1。

管理功能使用固件现有 HTTP API，不需要另开网页。HTTP 管理接口和 EAV1 音频仅适合可信局域网；供应商额度 API 强制使用 HTTPS。

## 本机配置档案

可创建多个设备档案，每个档案保存 HTTP/UDP/BLE 地址、管理令牌、天气/MQTT/NTP 和设备端额度配置。切换档案只改变本机上下文，不会自动覆盖设备配置。

配置文件位于：

```text
%LOCALAPPDATA%\Esp32AssistantManager\settings.json
```

管理令牌、天气 Key、MQTT 密码和供应商 Key 使用 Windows DPAPI 的 `CurrentUser` 范围加密后写入 JSON，不保存明文。加密数据只能由同一 Windows 用户解密；复制到其他用户或电脑后需要重新填写秘密。旧版配置会自动迁移为“默认设备”。

环境变量仍可作为首次运行时的默认值：

```powershell
$env:ESP32_ADMIN_TOKEN = '<64 位十六进制管理令牌>'
$env:KIMI_API_KEY = '<Kimi Code API Key>'
$env:DEEPSEEK_API_KEY = '<DeepSeek API Key>'
$env:WHISPER_PYTHON = '<隔离环境 Python 路径>'
$env:WHISPER_MODEL = '<faster-whisper 模型目录>'
```

## 首次配置

1. 打开“本机与连接设置”，新增或选择设备档案。
2. 填写设备 HTTP 管理地址和 64 位十六进制管理令牌。HTTP 用于总览、服务配置、日程、SD、日志和 OTA。
3. 遥测选择 UDP 或 BLE：
   - UDP 地址格式为 `udp://192.168.3.19:5005`。
   - BLE 扫描名称为 `RLCD-Assistant`，选择设备后使用 Nordic UART 风格 GATT 服务。
4. 分别设置资源采样和自动推送间隔，当前范围均为 50～25000ms，两项独立配置。
5. 保存本机档案。切换档案只切换本机配置，不会自动写入设备；服务配置需要在“服务配置”页显式保存并应用。
6. 打开“电脑资源监控”，先执行单次推送，确认 ACK 后再启动自动推送。设备最后一次成功接收超过 30 秒会显示离线。

## 电脑资源与媒体协议

EAH1 遥测使用 64 字节二进制头和 UTF-8 JSON，UDP 5005 与 BLE 共用同一数据包。管理令牌的 64 位十六进制文本作为 HMAC-SHA256 密钥，令牌本身不进入数据包。

- 会话 ID 在每次上位机进程启动时生成，序号从 1 开始递增。
- UDP 每包等待 ACK，超时以相同序号重传一次；重传后的重复序号响应按幂等成功处理。
- BLE 先订阅 TX 通知，再写入 RX；单包不能超过当前 `MTU - 3`，完整包过大时按内容分包发送。
- 支持 `overview`、`resources`、`quotas`、`ai` 和 `media` 视图。`media=5` 需要对应的新固件。
- GPU 当前不采集，遥测中省略该字段，不把未知值伪装成 0%。

完整字段和固件侧说明见 `host_interface.md`。

## AI 额度

电脑端额度查询在“本机与连接设置”中配置，与“服务配置”页的设备端额度任务相互独立。

| 供应商 | 默认接口 | 当前计算方式 |
|---|---|---|
| Kimi Code | `https://api.kimi.com/coding/v1/usages` | 月度和 5 小时剩余百分比均为 `(1 - used_ratio) × 100`，同时显示重置倒计时 |
| DeepSeek | `https://api.deepseek.com/user/balance` | 读取 `total_balance`；百分比以“百分比基准余额”计算，优先使用 CNY 余额 |

DeepSeek 基准余额不是官方总充值金额。默认值为 10 CNY，可在设置中修改；检测到余额增加时，上位机把新余额作为 100% 基准。这是本地显示策略，不代表供应商账单结论。

两家本机查询都强制 HTTPS。Kimi Key 同时用于电脑端语音对话，DeepSeek Key 只用于余额查询。Key 通过本机 DPAPI 加密保存，不进入 EAH1 遥测包。设备端若独立查询额度，需在“服务配置”中另行保存对应 Key。

## 板载语音

语音音频固定使用 EAV1 UDP 6000，不能通过 BLE 传输。电脑负责 faster-whisper 识别、Kimi Code 对话和 Windows 中文语音合成，开发板负责麦克风与扬声器。

可选依赖安装示例：

```powershell
python -m pip install faster-whisper
```

建议将 Python 和模型放在隔离环境中，并通过 `WHISPER_PYTHON`、`WHISPER_MODEL` 指定。默认模型为 `small`，使用 CPU `int8`。唤醒词支持“你好小智”等常见识别变体；当前是半双工，识别和播报期间不支持语音打断。

详细协议、安全边界和真机验证记录见 `docs/voice_interaction.md`。

## 构建与测试

需要 Windows 10 19041 或更新版本，以及 .NET SDK 10.0。目标框架为 .NET 8 Windows。

```powershell
dotnet restore Esp32AssistantManager.sln
dotnet build Esp32AssistantManager.sln --configuration Release
dotnet test Esp32AssistantManager.sln --configuration Release
```

本次审查执行测试项目，结果为 **46 个通过、0 个失败、0 个跳过**。测试覆盖协议编解码、字段校验、DPAPI、HTTP 请求、ICS、媒体、日志和基础语音生命周期；真实供应商账户、弱网、BLE 分包和完整语音链路仍需按验收清单复测。

审查发现、源码位置和建议修复顺序见 `CODE_REVIEW.md`。该报告用于后续改进，不表示这些问题已在本次文档任务中修复。

运行：

```powershell
dotnet run --project Esp32AssistantManager --configuration Release
```

## IDE 项目加载

请打开根目录的 `Esp32AssistantManager.sln`，或将本目录作为工作区打开。`.vscode/settings.json` 已固定默认解决方案并排除 `bin`、`obj` 和 `*_wpftmp.csproj`。

不要在 XAML 中直接引用同项目自定义控件。WPF 会因此生成并删除 `*_wpftmp.csproj`，IDE 的文件监视器可能误加载它；.NET 10 设计时构建还可能出现重复 `Compile` 项。电脑资源页已改为内置 WPF 控件，当前构建不再生成临时项目。不要直接加载 `obj` 下的任何项目文件。

## 目录

- `Esp32AssistantManager/Services/DeviceHttpClient.cs`：设备 HTTP 管理 API
- `Esp32AssistantManager/Services/SettingsService.cs`：本机配置迁移和原子保存
- `Esp32AssistantManager/Services/SecretProtection.cs`：Windows 当前用户秘密加密
- `Esp32AssistantManager/ViewModels/DeviceManagementViewModel.cs`：设备管理操作
- `Esp32AssistantManager/ViewModels/MainViewModel.Profiles.cs`：多设备档案切换
- `Esp32AssistantManager/Models/DeviceModels.cs`：设备配置、状态、任务和 SD 模型
- `Esp32AssistantManager.Tests`：协议、配置安全和 HTTP 请求测试
- `host_interface.md`：EAH1 UDP/BLE 协议
- `docs/voice_interaction.md`：EAV1 音频协议和语音架构
- `CODE_REVIEW.md`：当前源码审查发现、测试边界和修复建议
