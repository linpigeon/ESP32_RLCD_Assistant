using System.Text.Json.Serialization;

namespace Esp32AssistantManager.Models;

public sealed class AppSettings
{
    public string DeviceUrl { get; set; } = "udp://192.168.1.50:5005";
    public string ConnectionMode { get; set; } = "udp";
    public string BleDeviceAddress { get; set; } = string.Empty;
    public string Hostname { get; set; } = Environment.MachineName;
    public int PushIntervalSeconds { get; set; } = 5;
    public int PushIntervalMs { get; set; }
    public int ResourceSampleIntervalMs { get; set; }
    public string SelectedView { get; set; } = "overview";
    public string QuotaUnit { get; set; } = "CNY";
    public string KimiUnit { get; set; } = "CNY";
    public string DeepSeekUnit { get; set; } = "CNY";
    public string KimiApiEndpoint { get; set; } = "https://api.kimi.com/coding/v1/usages";
    public string DeepSeekApiEndpoint { get; set; } = "https://api.deepseek.com/user/balance";
    public double DeepSeekInitial { get; set; } = 10;
    public string KimiRemaining { get; set; } = string.Empty;
    public string KimiTotal { get; set; } = string.Empty;
    public string KimiPercent { get; set; } = string.Empty;
    public string DeepSeekRemaining { get; set; } = string.Empty;
    public string DeepSeekTotal { get; set; } = string.Empty;
    public string DeepSeekPercent { get; set; } = string.Empty;
    public string GeminiPercent { get; set; } = string.Empty;
    public string GeminiFiveHourPercent { get; set; } = string.Empty;
    public string PreferredQuotaProvider { get; set; } = "gemini";
    public string AgyCliPath { get; set; } = "agy";
    public bool GeminiAutoPollEnabled { get; set; } = true;
    public int GeminiPollIntervalMin { get; set; } = 15;
    public string AiState { get; set; } = "idle";
    public string AiMessage { get; set; } = string.Empty;
    public string AsrProvider { get; set; } = "deepseek";
    public string DeepSeekChatModel { get; set; } = "deepseek-flash";
    public bool DeepSeekWebSearchEnabled { get; set; } = true;
    public bool DeepSeekThinkingEnabled { get; set; } = false;
    public bool ContinuousConversationEnabled { get; set; } = true;
    public string TtsVoicePreset { get; set; } = "xiaoxiao";
    public bool CloseToTray { get; set; } = true;

    public string ProtectedKimiApiKey { get; set; } = string.Empty;
    [JsonIgnore] public string LocalKimiApiKey { get; set; } = string.Empty;
    public string ProtectedDeepSeekApiKey { get; set; } = string.Empty;
    [JsonIgnore] public string LocalDeepSeekApiKey { get; set; } = string.Empty;

    public string ActiveDeviceProfileId { get; set; } = string.Empty;
    public List<DeviceProfileSettings> DeviceProfiles { get; set; } = [];
}
