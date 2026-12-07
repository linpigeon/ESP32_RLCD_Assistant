# 上位机代码审查记录

## 范围与结论

本次审查覆盖当前工作区中的 WPF 界面、EAH1 UDP/BLE 遥测、设备 HTTP 管理、本机配置加密、Kimi/DeepSeek 额度、ICS 日程、媒体同步和板载语音链路。审查只读业务源码，未在本次任务中修改实现。

整体结构清晰，传输、采集、供应商 API、配置和界面状态已有分层。协议校验、秘密保护和危险操作确认机制较完整。当前主要改进点集中在后台并发、超时覆盖、异常数据保留和测试边界，而不是基础协议格式。

验证命令：

```powershell
dotnet test Esp32AssistantManager.Tests/Esp32AssistantManager.Tests.csproj -c Release
```

本次结果：**46 个通过，0 个失败，0 个跳过**。测试项目同时完成主程序 Release 构建。

## 已确认的优点

- `HostPacket` 使用固定 64 字节头、小端整数、标准 UUID 字节序和 HMAC-SHA256；JSON 不重复携带会话、序号和视图。
- UDP ACK 匹配序号，超时使用相同包和序号重传一次；仅重传后的重复序号 ACK 被视为幂等成功。
- BLE 检查 `MTU - 3`，超出时按资源、额度、AI、媒体拆分增量包。
- 管理令牌、天气 Key、MQTT 密码和供应商 Key 使用 Windows DPAPI `CurrentUser` 加密；运行时明文字段通过 `[JsonIgnore]` 避免进入设置 JSON。
- 本机供应商余额 API 强制 HTTPS，且不把 API Key 放进遥测模型。
- SD 删除、ICS 覆盖导入、OTA 和设备重启均有确认步骤。
- 日志轮询只在日志页激活时运行，并已有独立重入保护。
- 语音停止与重复释放有基础自动化覆盖。

## 发现的问题

### 1. 中等：设备状态自动刷新可能重入

位置：

- `Esp32AssistantManager/ViewModels/DeviceManagementViewModel.cs:127`
- `Esp32AssistantManager/ViewModels/DeviceManagementViewModel.cs:296`

状态定时器每 2 秒触发一次，但 `RefreshStateSafelyAsync()` 只检查 `AutoRefresh`、`IsBusy` 和释放状态，没有类似日志模块 `_logRefreshInProgress` 的独立保护。设备响应超过 2 秒时，多个 `/api/state` 请求会重叠，可能造成连接堆积、旧响应覆盖新状态以及设备端并发压力。

建议：增加 `_stateRefreshInProgress` 或等效的异步锁，并在 `finally` 中复位。验收时模拟一个超过 2 秒的响应，断言任意时刻最多存在一个状态请求。

### 2. 中等：HTTP 超时没有完整覆盖响应体读取

位置：

- `Esp32AssistantManager/Services/DeviceHttpClient.cs:207`
- `Esp32AssistantManager/Services/DeviceHttpClient.cs:216`
- `Esp32AssistantManager/Services/DeviceHttpClient.cs:229`

`SendCoreAsync()` 创建了 20 秒或 5 分钟的链接超时令牌，但它只用于 `SendAsync(...ResponseHeadersRead...)`。响应头到达后，日志、文件、JSON 和错误响应体读取使用原始 `cancellationToken`，不再受该超时控制。设备若只返回响应头后停止发送正文，操作会长期挂起。

建议：让正文读取也使用同一个链接超时令牌，或在方法返回前统一管理响应与正文读取生命周期。大文件和 OTA 应分别验证正常完成及中途停顿。

### 3. 中等：语音状态与其他推送重叠时可能丢失

位置：

- `Esp32AssistantManager/ViewModels/MainViewModel.Voice.cs:37`
- `Esp32AssistantManager/ViewModels/MainViewModel.Voice.cs:55`
- `Esp32AssistantManager/ViewModels/MainViewModel.cs:809`

未开启自动推送时，语音状态变化会触发一次发送；如果此时手动推送或其他语音状态正在发送，`SendAsync()` 因 `IsSending` 直接返回 `false`，`SendVoiceStateAsync()` 不检查该返回值，也没有补发机制。界面状态已经变化，但设备可能停留在上一个 AI 状态。

建议：保存最新待发送状态，在当前发送结束后合并补发一次，避免逐事件排队造成突发流量。测试应覆盖连续 `listening → thinking → speaking` 与手动推送重叠。

### 4. 中等：非重复 ICS 事件不受预览时间窗口限制

位置：`Esp32AssistantManager/Services/IcsPreviewService.cs:96`

重复事件会按 `rangeStart` 和 `rangeEnd` 过滤，但没有 RRULE 的普通事件直接加入结果。因此用户选择 7～180 天预览窗口后，窗口外的普通日程仍会出现，和界面预期不一致。

建议：普通事件也按与预览窗口一致的重叠规则过滤，并明确全天事件的结束边界。补充窗口前、窗口后、跨边界和全天事件测试。

### 5. 较低：损坏配置静默恢复默认值，存在后续覆盖风险

位置：`Esp32AssistantManager/Services/SettingsService.cs:22`

配置读取遇到 JSON 损坏或 I/O 错误时直接返回新配置，没有日志、用户提示或备份。用户随后保存时，原配置可能被默认配置替换。

建议：区分“首次运行不存在配置”和“已有配置读取失败”；读取失败时保留原文件、生成备份并提示用户，不要立即自动覆盖。秘密解密失败也应至少给出非敏感提示。

### 6. 较低：余额 API 非成功响应未及时释放

位置：`Esp32AssistantManager/Services/ProviderQuotaService.cs:106`

`SendAsync()` 在返回非成功响应前抛出异常，但局部 `HttpResponseMessage` 未由 `using` 管理。反复查询失败时会产生不必要的资源占用。

建议：在非成功分支使用 `using var response`，同时保持错误正文不包含密钥。可配合重复 401/500 响应测试检查资源释放。

### 7. 较低：忙碌状态没有刷新全部设备命令

位置：`Esp32AssistantManager/ViewModels/DeviceManagementViewModel.cs:543`

`RaiseBusyChanged()` 只通知部分命令。ICS、SD 刷新、日志和电源测试等按钮在忙碌时可能仍显示可点击，尽管 `RunExclusiveAsync()` 最终会忽略操作，用户会得到“点击无反应”的体验。

建议：统一通知所有依赖 `IsBusy` 的命令，或让命令基类订阅统一的忙碌状态变化。

## 测试缺口与真机验收

现有 46 项测试适合作为回归基线，但不能替代以下验收：

1. 使用真实 Kimi Code Key 验证月度、5 小时 `used_ratio`、重置时间及账户类型兼容性。
2. 使用真实 DeepSeek Key 验证 CNY/USD 响应、余额增加后的百分比基准重置。
3. 在弱网 UDP 下验证 250ms ACK 超时、丢包、重复包和重连。
4. 在不同 Windows 蓝牙栈上验证 BLE MTU、分包、断线和重新扫描。
5. 验证支持 `media=5` 的固件，以及旧固件 ACK 1 提示。
6. 配置 Whisper 和 Kimi 后执行真实语音的唤醒、对话、合成和板端回播。
7. 对 OTA、SD 大文件和设备慢响应执行取消、超时及退出测试。

本次审查未访问真实供应商账户，也未重新执行固件构建或真机操作。

## 建议修复顺序

1. 状态刷新重入与响应体超时。
2. 语音状态合并补发。
3. ICS 窗口一致性与配置损坏保护。
4. 响应资源释放和命令忙碌状态。
5. 将上述场景纳入现有 xUnit 测试，再做真实账户与真机验收。
