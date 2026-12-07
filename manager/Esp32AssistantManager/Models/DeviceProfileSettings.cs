using System.Text.Json.Serialization;

namespace Esp32AssistantManager.Models;

public sealed class DeviceProfileSettings
{
    public string Id { get; set; } = Guid.NewGuid().ToString("N");
    public string Name { get; set; } = "默认设备";
    public string HttpUrl { get; set; } = "http://192.168.1.50/";
    public string DeviceUrl { get; set; } = "udp://192.168.1.50:5005";
    public string ConnectionMode { get; set; } = "udp";
    public string BleDeviceAddress { get; set; } = string.Empty;
    public string Hostname { get; set; } = Environment.MachineName;
    public int PushIntervalMs { get; set; } = 5000;
    public int ResourceSampleIntervalMs { get; set; } = 100;
    public string SelectedView { get; set; } = "overview";

    public string ProtectedAdminToken { get; set; } = string.Empty;
    [JsonIgnore] public string AdminToken { get; set; } = string.Empty;

    public string WeatherHost { get; set; } = string.Empty;
    public string WeatherLocation { get; set; } = string.Empty;
    public string WeatherCity { get; set; } = string.Empty;
    public int WeatherIntervalMin { get; set; } = 30;
    public string ProtectedWeatherKey { get; set; } = string.Empty;
    [JsonIgnore] public string WeatherKey { get; set; } = string.Empty;

    public string MqttHost { get; set; } = string.Empty;
    public int MqttPort { get; set; } = 1883;
    public string MqttTopic { get; set; } = string.Empty;
    public string MqttCommandTopic { get; set; } = "electricity/reminder/command";
    public string MqttResponseTopic { get; set; } = "electricity/reminder/response";
    public int MqttQueryIntervalMin { get; set; } = 5;
    public string MqttUser { get; set; } = string.Empty;
    public string ProtectedMqttPassword { get; set; } = string.Empty;
    [JsonIgnore] public string MqttPassword { get; set; } = string.Empty;

    public string NtpServer1 { get; set; } = "pool.ntp.org";
    public string NtpServer2 { get; set; } = "ntp.aliyun.com";
    public string NtpServer3 { get; set; } = string.Empty;

    public string DeviceKimiEndpoint { get; set; } = "https://api.kimi.com/coding/v1/usages";
    public string ProtectedDeviceKimiKey { get; set; } = string.Empty;
    [JsonIgnore] public string DeviceKimiKey { get; set; } = string.Empty;
    public string DeviceDeepSeekEndpoint { get; set; } = "https://api.deepseek.com/user/balance";
    public string ProtectedDeviceDeepSeekKey { get; set; } = string.Empty;
    [JsonIgnore] public string DeviceDeepSeekKey { get; set; } = string.Empty;
    public double DeviceDeepSeekInitial { get; set; } = 10;
    public int DeviceQuotaIntervalMin { get; set; } = 30;
}
