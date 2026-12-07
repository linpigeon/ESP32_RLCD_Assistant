# ESP32 Assistant 上位机 UDP / BLE 接口开发文档

## 1. 当前协议栈

实时遥测已经从 TCP 迁移为两种低连接开销通道：

| 通道 | 用途 | 端口 / 服务 | 鉴权 |
|---|---|---|---|
| UDP | 局域网高频资源、额度、视图和 AI 状态 | UDP `5005` | 每包 HMAC-SHA256 |
| BLE GATT | 无 Wi-Fi 或近距离直连 | Nordic UART 风格服务 | 同一 HMAC 数据包 |
| HTTP/TCP | 网页管理、日程、日志、配置和 OTA | TCP `80` | Bearer 管理令牌 |

旧版 `POST /api/host/status` 暂时保留用于过渡，新上位机应使用 UDP 或 BLE。HTTP 不再是实时遥测的推荐通道。

两种新通道共享：

- CPU、内存、GPU 百分比和长条视图。
- Kimi、DeepSeek 剩余额度、总额度、剩余百分比。
- `overview`、`resources`、`quotas`、`ai`、`media` 五种视图；媒体页显示电脑当前播放的标题、艺术家、来源和状态。
- `idle`、`listening`、`thinking`、`speaking`、`error` AI 状态及文本。
- 32 位会话序号、防重放、接收 ACK、30 秒离线过期。

固件相关文件：

- `components/app_core/host_protocol.c`：二进制包验证、HMAC、JSON 增量合并。
- `components/app_core/host_udp.c`：UDP socket 和 ACK。
- `components/app_core/host_ble.c`：GATT 连接、RX 写入、TX 通知、断线重广播。
- `tools/host_packet.py`：上位机共享编解码。
- `tools/host_client.py`：标准库 UDP 客户端。
- `tools/host_ble_client.py`：可选 BLE 客户端，依赖 `bleak`。

## 2. 二进制数据包 v1

UDP 和 BLE 使用同一格式，最大 1024 字节。整数均为小端。

| 偏移 | 长度 | 内容 |
|---:|---:|---|
| 0 | 4 | Magic：`EAH1` |
| 4 | 1 | 协议版本：`1` |
| 5 | 1 | Flags：当前为 `0` |
| 6 | 2 | 头长度：固定 `64` |
| 8 | 16 | 会话 ID 原始字节；对应上位机 UUID4 hex |
| 24 | 4 | `seq`，从 1 开始严格递增 |
| 28 | 2 | JSON 负载长度 |
| 30 | 1 | 视图：0=不变，1=overview，2=resources，3=quotas，4=ai，5=media |
| 31 | 1 | 保留，写 0 |
| 32 | 32 | HMAC-SHA256 |
| 64 | N | UTF-8 JSON 负载 |

HMAC 计算：

```text
key = 64 位十六进制管理令牌的 ASCII 字节
message = packet[0:32] + packet[64:64+payload_len]
tag = HMAC-SHA256(key, message)
```

管理令牌不会出现在数据包中。`version/session_id/seq/view` 已移到二进制头，不再需要在 JSON 中重复发送。

## 3. JSON 负载

示例：

```json
{
  "sent_at": 1761900000,
  "hostname": "DESKTOP-PC",
  "resources": {
    "cpu_percent": 23.4,
    "memory_percent": 61.2,
    "gpu_percent": 18.0
  },
  "providers": {
    "kimi": {"remaining": 18.50, "total": 25.00, "unit": "CNY"},
    "deepseek": {"remaining": 7.25, "percent": 36.25, "unit": "CNY"}
  },
  "ai": {"state": "listening", "message": "正在聆听"},
  "media": {"title": "歌曲名", "artist": "艺术家", "source": "网易云音乐", "state": "playing"}
}
```

规则与旧协议兼容：

- 对象或字段缺省表示保持原值，`null` 表示清除。
- 百分比范围 0～100；额度和总额度为非负有限数字；`unit` 为 1～7 字节。
- 提供 `remaining + total` 时自动计算 `remaining / total * 100`，也可直接给 `percent`。
- `hostname` 为 1～31 字节，`ai.message` 最多 96 UTF-8 字节。
- `media.title`、`media.artist`、`media.source` 分别最多 63、47、15 UTF-8 字节；`media.state` 为 `playing`、`paused` 或 `stopped`。
- 未知字段忽略，便于后续扩展。
- 离线判定使用 ESP32 单调时钟，不依赖电脑与设备时间一致。

## 4. ACK 与重传

UDP 和 BLE TX 通知使用同一个 12 字节 ACK：

| 偏移 | 长度 | 内容 |
|---:|---:|---|
| 0 | 4 | Magic：`EAK1` |
| 4 | 4 | 与请求对应的 `seq` |
| 8 | 1 | 状态码 |
| 9 | 3 | 保留 |

状态码：

- `0`：成功。
- `1`：包格式或 JSON 字段错误。
- `2`：HMAC 鉴权失败。
- `3`：重复或乱序序号。
- `4`：设备状态锁忙，可稍后重试。
- `5`：设备内部错误。

UDP 客户端超时后用**相同 seq**重传一次。若设备已提交第一包但 ACK 丢失，第二包会返回重复状态，客户端将其视为幂等成功。上位机重启时创建新会话 ID，因此序号可以从 1 重新开始。

## 5. UDP 客户端

只依赖 Python 3.10+ 标准库：

```powershell
$env:ESP32_ADMIN_TOKEN = '<64 位管理令牌>'
python tools/host_client.py --url udp://192.168.3.19:5005 `
  --view resources --cpu 23.4 --memory 61.2 --gpu 18
```

额度视图：

```powershell
python tools/host_client.py --url udp://192.168.3.19:5005 `
  --view quotas `
  --kimi 18.50 --kimi-total 25 `
  --deepseek-percent 36.25 --unit CNY
```

程序集成：

```python
import os
import time
from tools.host_client import HostClient

client = HostClient("udp://192.168.3.19:5005", os.environ["ESP32_ADMIN_TOKEN"])
try:
    while True:
        client.publish(
            view="resources",
            resources={"cpu_percent": cpu, "memory_percent": memory, "gpu_percent": gpu},
        )
        time.sleep(0.1)
finally:
    client.close()
```

UDP 不保证网络层送达，因此应使用 ACK 和超时重传，不要无等待地高速发包。100ms 推送已做真机验证；实际间隔仍应根据无线环境调整。

## 6. BLE GATT

设备名：`RLCD-Assistant`。

服务与特征：

```text
Service: 6e400001-b5a3-f393-e0a9-e50e24dcca9e
RX:      6e400002-b5a3-f393-e0a9-e50e24dcca9e  Write / Write Without Response
TX:      6e400003-b5a3-f393-e0a9-e50e24dcca9e  Notify
```

流程：

1. 扫描并连接设备。
2. 订阅 TX 通知。
3. 将第 2 节的完整二进制包写入 RX。
4. 从 TX 接收相同 `seq` 的 ACK。
5. 单包必须不超过当前 MTU 的 `MTU - 3` 字节；大字段应拆分或减少，不要依赖应用层隐式分片。
6. 断开后固件自动恢复广播。

当前 GATT **免配对**，安全性来自包级 HMAC 和序号，而不是链路配对。这样可以避免 Windows 对无输入输出设备的配对兼容问题。若后续要传输秘密音频或用户隐私，应另行启用加密配对和 MITM 策略，不要只依赖当前通道。

Python BLE 客户端需要显式安装可选依赖：

```powershell
python -m pip install bleak
$env:ESP32_ADMIN_TOKEN = '<64 位管理令牌>'
python tools/host_ble_client.py --address 28:84:85:AC:8A:0A `
  --view resources --cpu 42 --memory 63 --gpu 18
```

Windows 若曾配对过旧版本服务，可能出现地址找不到或订阅被取消。先在系统蓝牙设置中删除旧设备，或调用 `BleakClient.unpair()` 清除旧缓存，再扫描连接。当前客户端会先扫描获取设备对象，不依赖已有配对记录。

## 7. 视图与刷新

- 预留区独立 100ms 定时器，只复制轻量 host 快照。
- 遥测包不触发全局全屏重绘。
- 数据流期间暂时关闭 Wi-Fi modem sleep，停止后约 1 秒恢复原省电档。
- BLE 连接后控制器会持有高频电源锁，开启 BLE 会增加耗电。
- 上位机停止推送 30 秒后显示 `HOST OFFLINE`，不保留旧数值。

## 8. 验证与迁移检查

```bash
python tools/check_host_client.py
python tools/check_security_config.py
python -m py_compile tools/host_packet.py tools/host_client.py tools/host_ble_client.py
idf.py build
```

已完成的真机验证：

- UDP 连续 20 包全部 ACK，平均往返约 15.5ms、最大约 46.7ms。
- BLE 扫描、GATT 连接、RX 写入、TX ACK、连续 5 包和断线重连。
- BLE 与 UDP 同时工作。

后续采集层只需输出相同字段，不需要关心 UDP/BLE 编解码细节。供应商密钥只保留在电脑端，不应写入遥测 JSON。

## 9. C# 上位机实时性设置

`Esp32AssistantManager` 已支持 50～25000ms 的推送周期和 100ms 资源采样。实时资源页建议：

- `ResourceSampleIntervalMs = 100`
- `PushIntervalMs = 100`
- 普通心跳可降为 5000ms，减少耗电。

自动循环把采集、发送和 ACK 时间计入周期，不再采用“发送耗时 + 固定等待”的叠加方式。UDP socket 按设备地址复用；ACK 超时为 250ms，同序号最多重传一次。BLE ACK 超时为 500ms。失败时仍使用 1、2、5、10 秒退避，避免设备离线时 busy-loop。

旧配置中的 `PushIntervalSeconds` 会换算成毫秒；新配置使用 `PushIntervalMs`。如果界面仍显示秒级数据，先检查是否运行了旧二进制，以及自动推送是否已启动。

## 10. Kimi Code 订阅额度查询

Kimi 已改为使用 Code API 的 `GET https://api.kimi.com/coding/v1/usages`，不再读取开放平台的 `/users/me/balance`。

- `usages.limit_month_total.used_ratio`：Kimi 与 Code 共享的月度总额度已用比例；显示为 `(1 - used_ratio) * 100%`。
- `usages.limit_5h.used_ratio`：滚动 5 小时窗口已用比例；同样换算成剩余百分比。
- `reset_time`：对应窗口的 UTC 重置时间。
- `limit_month_code` 是月总额度中的 Code 部分，不能与 `limit_month_total` 相加，以免重复计算。

需要使用 **Kimi Code Console 创建的 Code API Key**，并设置 `KIMI_API_KEY`；开放平台 API Key 与 Code API Key 不通用。额度响应只有比例，没有绝对 token 总数，因此 ESP32 显示月剩余百分比和 5h 剩余百分比，不显示人民币余额。

## 11. 额度视图精修

Kimi 在 AI 额度页拆分为两条独立进度条：月度限额和 5 小时限额，分别显示剩余百分比与重置倒计时。倒计时来自 Code API 的 `reset_time`，上位机每秒更新显示。

遥测协议新增：

- `providers.kimi`：月度剩余百分比，`reset_at` 为月度重置 Unix 秒时间戳。
- `providers.kimi_5h`：5 小时剩余百分比，`reset_at` 为对应重置时间。
- `providers.deepseek`：只保留 `remaining` 和 `unit`，不强制提供百分比。

ESP32 额度页使用三行：`M`（月度）、`5H`（5 小时）、`D`（DeepSeek 余额），前两行显示百分比与重置倒计时，DeepSeek 仅显示余额。设备端本地额度只在总览或额度视图下优先显示；上位机显式选择资源、AI 或媒体视图时，不再被本地额度页覆盖。

## 12. 板载音频

语音输入与输出使用独立 EAV1 / UDP `6000`，不进入 EAH1 遥测。ESP32 负责 ES7210 采集、ES8311 播放、重采样和 Opus；上位机负责 Whisper、Kimi 与中文合成。音频帧为 60ms、16kHz、单声道 Opus，播放队列最多两帧，满载丢最旧帧，避免延迟持续累积。

上位机先用类型 1 控制包建立会话，开发板向该来源发送类型 0 麦克风帧；播放使用类型 2/3/4，停止为类型 5。包头共 12 字节：`EAV1`、类型、格式、小端负载长度、小端序号。BLE 不传实时音频。当前音频包未加密、未鉴权，仅限可信局域网；完整协议及半双工限制见 `docs/voice_interaction.md`。
