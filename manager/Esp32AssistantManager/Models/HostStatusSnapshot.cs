using System.Text.Json.Serialization;

namespace Esp32AssistantManager.Models;

public sealed class HostStatusSnapshot
{
    [JsonPropertyName("version")] public int Version { get; set; } = 1;
    [JsonPropertyName("session_id")] public string SessionId { get; set; } = string.Empty;
    [JsonPropertyName("seq")] public uint Sequence { get; set; }
    [JsonPropertyName("sent_at")] public long SentAt { get; set; }
    [JsonPropertyName("hostname")] public string Hostname { get; set; } = "PC";
    [JsonPropertyName("view")] public string View { get; set; } = "overview";
    [JsonPropertyName("resources")] public ResourceStatus Resources { get; set; } = new();
    [JsonPropertyName("providers")] public ProviderStatus Providers { get; set; } = new();
    [JsonPropertyName("ai")] public AiStatus Ai { get; set; } = new();
    [JsonPropertyName("agent")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public AgentStatus? Agent { get; set; }
    [JsonPropertyName("media")] public MediaStatus Media { get; set; } = new();
}

public sealed class ResourceStatus
{
    [JsonPropertyName("cpu_percent")] public double CpuPercent { get; set; }
    [JsonPropertyName("memory_percent")] public double MemoryPercent { get; set; }
    [JsonPropertyName("gpu_percent")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public double? GpuPercent { get; set; }
    [JsonPropertyName("net_up_kbps")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public double? NetUpKbps { get; set; }
    [JsonPropertyName("net_down_kbps")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public double? NetDownKbps { get; set; }
}

public sealed class ProviderStatus
{
    [JsonPropertyName("preferred")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public string? Preferred { get; set; }
    [JsonPropertyName("kimi")] public ProviderQuota Kimi { get; set; } = new();
    [JsonPropertyName("kimi_5h")] public ProviderQuota? KimiFiveHour { get; set; }
    [JsonPropertyName("deepseek")] public ProviderQuota DeepSeek { get; set; } = new();
    [JsonPropertyName("gemini")] public ProviderQuota? Gemini { get; set; }
    [JsonPropertyName("gemini_5h")] public ProviderQuota? GeminiFiveHour { get; set; }
}

public sealed class ProviderQuota
{
    [JsonPropertyName("remaining")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public double? Remaining { get; set; }
    [JsonPropertyName("total")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public double? Total { get; set; }
    [JsonPropertyName("percent")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public double? Percent { get; set; }
    [JsonPropertyName("unit")] public string Unit { get; set; } = "CNY";
    [JsonPropertyName("reset_at")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public long? ResetAt { get; set; }
    [JsonPropertyName("agent_state")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public string? AgentState { get; set; }
    [JsonPropertyName("agent_detail")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public string? AgentDetail { get; set; }
}

public sealed class AiStatus
{
    [JsonPropertyName("state")] public string State { get; set; } = "idle";
    [JsonPropertyName("message")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public string? Message { get; set; }
}

public sealed class AgentStatus
{
    [JsonPropertyName("name")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public string? Name { get; set; }
    [JsonPropertyName("state")] public string State { get; set; } = "idle";
    [JsonPropertyName("detail")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public string? Detail { get; set; }
}

public sealed class MediaStatus
{
    [JsonPropertyName("title")] public string Title { get; set; } = string.Empty;
    [JsonPropertyName("artist")] public string Artist { get; set; } = string.Empty;
    [JsonPropertyName("source")] public string Source { get; set; } = string.Empty;
    [JsonPropertyName("state")] public string State { get; set; } = "stopped";
}

public sealed class HostTelemetryPayload
{
    [JsonPropertyName("sent_at")] public long SentAt { get; set; }
    [JsonPropertyName("hostname")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public string? Hostname { get; set; }
    [JsonPropertyName("resources")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public ResourceStatus? Resources { get; set; }
    [JsonPropertyName("providers")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public ProviderStatus? Providers { get; set; }
    [JsonPropertyName("ai")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public AiStatus? Ai { get; set; }
    [JsonPropertyName("agent")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public AgentStatus? Agent { get; set; }
    [JsonPropertyName("media")][JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] public MediaStatus? Media { get; set; }
}

public sealed class HostStatusResponse
{
    [JsonPropertyName("ok")] public bool Ok { get; set; }
    [JsonPropertyName("seq")] public uint Sequence { get; set; }
    [JsonPropertyName("stale_after_ms")] public int StaleAfterMilliseconds { get; set; }
}
