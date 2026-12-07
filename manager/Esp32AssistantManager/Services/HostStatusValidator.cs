using System.Text;
using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.Services;

public static class HostStatusValidator
{
    private static readonly HashSet<string> Views = ["overview", "resources", "quotas", "ai", "media"];
    private static readonly HashSet<string> AiStates = ["idle", "listening", "thinking", "speaking", "error"];
    private static readonly HashSet<string> AgentStates = ["idle", "working", "waiting_approval", "completed"];
    private static readonly HashSet<string> MediaStates = ["playing", "paused", "stopped"];

    public static void ValidateConnection(string connectionMode, string endpoint, string token)
    {
        if (connectionMode == "ble")
        {
            if (!BleHostTransport.IsValidAddress(endpoint))
            {
                throw new ArgumentException("BLE 地址应为 12 位十六进制，例如 28:84:85:AC:8A:0A。");
            }
        }
        else if (connectionMode != "udp" ||
                 !Uri.TryCreate(endpoint.Trim(), UriKind.Absolute, out var uri) ||
                 uri.Scheme != "udp" || string.IsNullOrEmpty(uri.Host) ||
                 uri.Port is < 1 or > 65535 || !string.IsNullOrEmpty(uri.UserInfo))
        {
            throw new ArgumentException("UDP 地址应类似 udp://192.168.3.19:5005。");
        }

        if (token.Length != 64 || !token.All(Uri.IsHexDigit))
        {
            throw new ArgumentException("请输入 64 位十六进制管理令牌，用于数据包 HMAC-SHA256 鉴权。");
        }
    }

    public static void ValidateContent(HostStatusSnapshot snapshot)
    {
        if (snapshot.Version != 1)
        {
            throw new ArgumentException("状态协议版本必须为 1。");
        }

        var hostLength = Encoding.UTF8.GetByteCount(snapshot.Hostname);
        if (hostLength is < 1 or > 31)
        {
            throw new ArgumentException("主机名必须为 1～31 个 UTF-8 字节。");
        }

        if (!Views.Contains(snapshot.View))
        {
            throw new ArgumentException("设备视图无效。");
        }

        ValidatePercent(snapshot.Resources.CpuPercent, "CPU 占用率");
        ValidatePercent(snapshot.Resources.MemoryPercent, "内存占用率");
        if (snapshot.Resources.GpuPercent is double gpu)
        {
            ValidatePercent(gpu, "GPU 占用率");
        }
        ValidateNonNegative(snapshot.Resources.NetUpKbps, "网络上传速率");
        ValidateNonNegative(snapshot.Resources.NetDownKbps, "网络下载速率");

        ValidateProvider(snapshot.Providers.Kimi, "Kimi");
        if (snapshot.Providers.KimiFiveHour is { } kimiFiveHour)
        {
            ValidateProvider(kimiFiveHour, "Kimi 5h");
        }
        ValidateProvider(snapshot.Providers.DeepSeek, "DeepSeek");
        if (snapshot.Providers.Gemini is { } gemini)
        {
            ValidateProvider(gemini, "Gemini");
        }
        if (snapshot.Providers.GeminiFiveHour is { } geminiFiveHour)
        {
            ValidateProvider(geminiFiveHour, "Gemini 5h");
        }

        if (!AiStates.Contains(snapshot.Ai.State))
        {
            throw new ArgumentException("AI 状态无效。");
        }

        if (snapshot.Ai.Message is not null && Encoding.UTF8.GetByteCount(snapshot.Ai.Message) > 96)
        {
            throw new ArgumentException("AI 状态文本不能超过 96 个 UTF-8 字节。");
        }

        if (!MediaStates.Contains(snapshot.Media.State))
        {
            throw new ArgumentException("媒体播放状态无效。");
        }
        ValidateUtf8Length(snapshot.Media.Title, 63, "媒体标题");
        ValidateUtf8Length(snapshot.Media.Artist, 47, "媒体艺术家");
        ValidateUtf8Length(snapshot.Media.Source, 15, "媒体来源");
    }

    private static void ValidateUtf8Length(string value, int maximum, string name)
    {
        if (Encoding.UTF8.GetByteCount(value) > maximum)
        {
            throw new ArgumentException($"{name}不能超过 {maximum} 个 UTF-8 字节。");
        }
    }

    private static void ValidateProvider(ProviderQuota quota, string name)
    {
        ValidateNonNegative(quota.Remaining, $"{name} 剩余额度");
        ValidateNonNegative(quota.Total, $"{name} 总额度");
        if (quota.ResetAt < 0)
        {
            throw new ArgumentException($"{name} 重置时间必须是非负 Unix 秒时间戳。");
        }
        if (quota.Percent is double percent)
        {
            ValidatePercent(percent, $"{name} 剩余百分比");
        }

        var unitLength = Encoding.UTF8.GetByteCount(quota.Unit);
        if (unitLength is < 1 or > 7)
        {
            throw new ArgumentException("额度单位必须为 1～7 个 UTF-8 字节。");
        }

        if (quota.AgentState is not null && !AgentStates.Contains(quota.AgentState))
        {
            throw new ArgumentException($"{name} 的 Agent 状态无效。");
        }
    }

    private static void ValidatePercent(double value, string name)
    {
        if (!double.IsFinite(value) || value is < 0 or > 100)
        {
            throw new ArgumentException($"{name}必须是 0～100 的有限数字。");
        }
    }

    private static void ValidateNonNegative(double? value, string name)
    {
        if (value.HasValue && (!double.IsFinite(value.Value) || value.Value < 0))
        {
            throw new ArgumentException($"{name}必须是非负有限数字。");
        }
    }
}
