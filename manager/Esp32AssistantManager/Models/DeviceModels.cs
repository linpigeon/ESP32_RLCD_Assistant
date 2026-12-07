using System.Text.Json.Serialization;

namespace Esp32AssistantManager.Models;

public sealed class DeviceConfig
{
    [JsonPropertyName("weather")] public WeatherConfig Weather { get; set; } = new();
    [JsonPropertyName("mqtt")] public MqttConfig Mqtt { get; set; } = new();
    [JsonPropertyName("ntp")] public NtpConfig Ntp { get; set; } = new();
}

public sealed class WeatherConfig
{
    [JsonPropertyName("host")] public string Host { get; set; } = string.Empty;
    [JsonPropertyName("key")] public string? Key { get; set; }
    [JsonPropertyName("key_set")] public bool KeySet { get; set; }
    [JsonPropertyName("location")] public string Location { get; set; } = string.Empty;
    [JsonPropertyName("city")] public string City { get; set; } = string.Empty;
    [JsonPropertyName("interval_min")] public int IntervalMin { get; set; } = 30;
}

public sealed class MqttConfig
{
    [JsonPropertyName("host")] public string Host { get; set; } = string.Empty;
    [JsonPropertyName("port")] public int Port { get; set; } = 1883;
    [JsonPropertyName("topic")] public string Topic { get; set; } = string.Empty;
    [JsonPropertyName("command_topic")] public string CommandTopic { get; set; } = "electricity/reminder/command";
    [JsonPropertyName("response_topic")] public string ResponseTopic { get; set; } = "electricity/reminder/response";
    [JsonPropertyName("query_interval_min")] public int QueryIntervalMin { get; set; } = 5;
    [JsonPropertyName("user")] public string User { get; set; } = string.Empty;
    [JsonPropertyName("pass")] public string? Password { get; set; }
    [JsonPropertyName("pass_set")] public bool PasswordSet { get; set; }
}

public sealed class NtpConfig
{
    [JsonPropertyName("s1")] public string Server1 { get; set; } = string.Empty;
    [JsonPropertyName("s2")] public string Server2 { get; set; } = string.Empty;
    [JsonPropertyName("s3")] public string Server3 { get; set; } = string.Empty;
}

public sealed class DeviceQuotaConfig
{
    [JsonPropertyName("kimi_endpoint")] public string KimiEndpoint { get; set; } = string.Empty;
    [JsonPropertyName("kimi_key")] public string? KimiKey { get; set; }
    [JsonPropertyName("kimi_key_set")] public bool KimiKeySet { get; set; }
    [JsonPropertyName("deepseek_endpoint")] public string DeepSeekEndpoint { get; set; } = string.Empty;
    [JsonPropertyName("deepseek_key")] public string? DeepSeekKey { get; set; }
    [JsonPropertyName("deepseek_key_set")] public bool DeepSeekKeySet { get; set; }
    [JsonPropertyName("deepseek_initial")] public double DeepSeekInitial { get; set; } = 10;
    [JsonPropertyName("interval_min")] public int IntervalMin { get; set; } = 30;
}

public sealed class DeviceState
{
    [JsonPropertyName("time")] public string Time { get; set; } = "--";
    [JsonPropertyName("date")] public string Date { get; set; } = "--";
    [JsonPropertyName("weekday")] public string Weekday { get; set; } = string.Empty;
    [JsonPropertyName("uptime_s")] public long UptimeSeconds { get; set; }
    [JsonPropertyName("wifi")] public DeviceWifi Wifi { get; set; } = new();
    [JsonPropertyName("power")] public DevicePower Power { get; set; } = new();
    [JsonPropertyName("indoor")] public DeviceIndoor Indoor { get; set; } = new();
    [JsonPropertyName("weather")] public DeviceWeather Weather { get; set; } = new();
    [JsonPropertyName("elec")] public DeviceElectricity Electricity { get; set; } = new();
    [JsonPropertyName("sched")] public DeviceScheduleCount Schedule { get; set; } = new();
    [JsonPropertyName("svc")] public DeviceServices Services { get; set; } = new();
    [JsonPropertyName("tm")] public DeviceTaskManager TaskManager { get; set; } = new();
    [JsonPropertyName("pwr")] public DevicePowerModel PowerModel { get; set; } = new();
    [JsonPropertyName("ota")] public DeviceOtaState Ota { get; set; } = new();
    [JsonPropertyName("voice")] public DeviceVoiceRuntime Voice { get; set; } = new();
}

public sealed class DeviceVoiceConfig
{
    [JsonPropertyName("enabled")] public bool Enabled { get; set; } = true;
    [JsonPropertyName("wake_mode")] public string WakeMode { get; set; } = "esp_sr";
    [JsonPropertyName("asr_endpoint")] public string AsrEndpoint { get; set; } = "https://api.deepseek.com/v1/tools/asr";
    [JsonPropertyName("chat_endpoint")] public string ChatEndpoint { get; set; } = "https://api.deepseek.com/chat/completions";
    [JsonPropertyName("chat_model")] public string ChatModel { get; set; } = "deepseek-flash";
    [JsonPropertyName("api_key")] public string? ApiKey { get; set; }
    [JsonPropertyName("api_key_set")] public bool ApiKeySet { get; set; }
    [JsonPropertyName("api_key_dedicated")] public bool ApiKeyDedicated { get; set; }
    [JsonPropertyName("web_search")] public bool WebSearch { get; set; } = true;
    [JsonPropertyName("thinking")] public bool Thinking { get; set; }
    [JsonPropertyName("continuous")] public bool Continuous { get; set; } = true;
    [JsonPropertyName("tts_endpoint")] public string TtsEndpoint { get; set; } = string.Empty;
    [JsonPropertyName("tts_key")] public string? TtsKey { get; set; }
    [JsonPropertyName("tts_key_set")] public bool TtsKeySet { get; set; }
    [JsonPropertyName("tts_model")] public string TtsModel { get; set; } = "tts-1";
    [JsonPropertyName("tts_voice")] public string TtsVoice { get; set; } = "alloy";
    [JsonPropertyName("volume")] public int Volume { get; set; } = 75;
    [JsonPropertyName("runtime")] public DeviceVoiceRuntime Runtime { get; set; } = new();
}

public sealed class DeviceVoiceRuntime
{
    [JsonPropertyName("running")] public bool Running { get; set; }
    [JsonPropertyName("sr_ready")] public bool SrReady { get; set; }
    [JsonPropertyName("awake")] public bool Awake { get; set; }
    [JsonPropertyName("state")] public string State { get; set; } = string.Empty;
    [JsonPropertyName("message")] public string Message { get; set; } = string.Empty;
    [JsonPropertyName("last_transcript")] public string LastTranscript { get; set; } = string.Empty;
    [JsonPropertyName("last_reply")] public string LastReply { get; set; } = string.Empty;
    [JsonPropertyName("turns")] public long Turns { get; set; }
}

public sealed class DeviceWifi
{
    [JsonPropertyName("state")] public string State { get; set; } = "offline";
    [JsonPropertyName("ip")] public string Ip { get; set; } = string.Empty;
    [JsonPropertyName("ssid")] public string Ssid { get; set; } = string.Empty;
    [JsonPropertyName("rssi")] public int Rssi { get; set; }
    [JsonPropertyName("ntp")] public bool NtpSynced { get; set; }
}

public sealed class DevicePower
{
    [JsonPropertyName("v")] public double Voltage { get; set; }
    [JsonPropertyName("pct")] public double Percent { get; set; }
    [JsonPropertyName("chg")] public bool Charging { get; set; }
    [JsonPropertyName("valid")] public bool Valid { get; set; }
}

public sealed class DeviceIndoor
{
    [JsonPropertyName("t")] public double Temperature { get; set; }
    [JsonPropertyName("h")] public double Humidity { get; set; }
    [JsonPropertyName("valid")] public bool Valid { get; set; }
}

public sealed class DeviceWeather
{
    [JsonPropertyName("temp")] public double Temperature { get; set; }
    [JsonPropertyName("text")] public string Text { get; set; } = string.Empty;
    [JsonPropertyName("city")] public string City { get; set; } = string.Empty;
    [JsonPropertyName("alerts")] public int Alerts { get; set; }
    [JsonPropertyName("valid")] public bool Valid { get; set; }
    [JsonPropertyName("fetching")] public bool Fetching { get; set; }
}

public sealed class DeviceElectricity
{
    [JsonPropertyName("valid")] public bool Valid { get; set; }
    [JsonPropertyName("low")] public bool Low { get; set; }
    [JsonPropertyName("balance")] public double Balance { get; set; }
    [JsonPropertyName("usage")] public double Usage { get; set; }
    [JsonPropertyName("status")] public string Status { get; set; } = string.Empty;
}

public sealed class DeviceScheduleCount
{
    [JsonPropertyName("today")] public int Today { get; set; }
    [JsonPropertyName("tomorrow")] public int Tomorrow { get; set; }
    [JsonPropertyName("total")] public int Total { get; set; }
}

public sealed class DeviceServices
{
    [JsonPropertyName("weather")] public DeviceServiceStatus Weather { get; set; } = new();
    [JsonPropertyName("mqtt")] public DeviceServiceStatus Mqtt { get; set; } = new();
    [JsonPropertyName("ntp")] public DeviceServiceStatus Ntp { get; set; } = new();
}

public sealed class DeviceServiceStatus
{
    [JsonPropertyName("attempted")] public bool Attempted { get; set; }
    [JsonPropertyName("ok")] public bool Ok { get; set; }
    [JsonPropertyName("latency_ms")] public int LatencyMs { get; set; }
    [JsonPropertyName("code")] public int Code { get; set; }
    [JsonPropertyName("reason")] public string Reason { get; set; } = string.Empty;
    [JsonPropertyName("age_s")] public double AgeSeconds { get; set; }
}

public sealed class DeviceTaskManager
{
    [JsonPropertyName("cores")] public List<DeviceCore> Cores { get; set; } = [];
    [JsonPropertyName("mem")] public DeviceMemory Memory { get; set; } = new();
    [JsonPropertyName("tasks")] public List<DeviceTask> Tasks { get; set; } = [];
}

public sealed class DeviceCore
{
    [JsonPropertyName("pct")] public double Percent { get; set; }
}

public sealed class DeviceMemory
{
    [JsonPropertyName("int_free_kb")] public double InternalFreeKb { get; set; }
    [JsonPropertyName("int_min_kb")] public double InternalMinimumKb { get; set; }
    [JsonPropertyName("int_big_kb")] public double InternalLargestKb { get; set; }
    [JsonPropertyName("psram_free_kb")] public double PsramFreeKb { get; set; }
    [JsonPropertyName("int_total_kb")] public double InternalTotalKb { get; set; }
    [JsonPropertyName("psram_total_kb")] public double PsramTotalKb { get; set; }
}

public sealed class DeviceTask
{
    [JsonPropertyName("n")] public string Name { get; set; } = string.Empty;
    [JsonPropertyName("p")] public double CpuPercent { get; set; }
    [JsonPropertyName("sf")] public double StackFree { get; set; }
    [JsonPropertyName("st")] public double StackTotal { get; set; }
    public double StackUsedPercent => StackTotal > 0 ? Math.Clamp((StackTotal - StackFree) * 100 / StackTotal, 0, 100) : 0;
}

public sealed class DevicePowerModel
{
    [JsonPropertyName("src")] public string Source { get; set; } = "unknown";
    [JsonPropertyName("save_mode")] public bool SaveMode { get; set; }
}

public sealed class DeviceOtaState
{
    [JsonPropertyName("running")] public string Running { get; set; } = "--";
    [JsonPropertyName("next")] public string Next { get; set; } = "--";
}

public sealed class DeviceSdInfo
{
    [JsonPropertyName("mounted")] public bool Mounted { get; set; }
    [JsonPropertyName("mount")] public string Mount { get; set; } = string.Empty;
    [JsonPropertyName("total")] public long Total { get; set; }
    [JsonPropertyName("used")] public long Used { get; set; }
    [JsonPropertyName("free")] public long Free { get; set; }
    [JsonPropertyName("files")] public List<DeviceSdFile> Files { get; set; } = [];
    [JsonPropertyName("truncated")] public bool Truncated { get; set; }
}

public sealed class DeviceSdFile
{
    [JsonPropertyName("name")] public string Name { get; set; } = string.Empty;
    [JsonPropertyName("size")] public long Size { get; set; }
    public string SizeText => Size >= 1024 * 1024 ? $"{Size / 1048576d:F1} MB" : $"{Size / 1024d:F1} KB";
}
