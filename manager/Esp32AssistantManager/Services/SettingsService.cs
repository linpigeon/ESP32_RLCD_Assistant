using System.IO;
using System.Text.Json;
using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.Services;

public sealed class SettingsService
{
    private static readonly JsonSerializerOptions JsonOptions = new() { WriteIndented = true };
    private readonly string _settingsPath;

    public SettingsService(string? settingsPath = null)
    {
        _settingsPath = settingsPath ?? Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "Esp32AssistantManager",
            "settings.json");
    }

    public string SettingsPath => _settingsPath;

    public AppSettings Load()
    {
        AppSettings settings;
        try
        {
            settings = File.Exists(_settingsPath)
                ? JsonSerializer.Deserialize<AppSettings>(File.ReadAllText(_settingsPath), JsonOptions) ?? new AppSettings()
                : new AppSettings();
        }
        catch (Exception exception) when (exception is IOException or UnauthorizedAccessException or JsonException)
        {
            settings = new AppSettings();
        }

        settings.LocalKimiApiKey = SecretProtection.Unprotect(settings.ProtectedKimiApiKey);
        settings.LocalDeepSeekApiKey = SecretProtection.Unprotect(settings.ProtectedDeepSeekApiKey);
        foreach (var profile in settings.DeviceProfiles)
        {
            DecryptProfile(profile);
        }

        if (settings.DeviceProfiles.Count == 0)
        {
            var profile = CreateLegacyProfile(settings);
            settings.DeviceProfiles.Add(profile);
            settings.ActiveDeviceProfileId = profile.Id;
        }
        if (settings.DeviceProfiles.All(profile => profile.Id != settings.ActiveDeviceProfileId))
        {
            settings.ActiveDeviceProfileId = settings.DeviceProfiles[0].Id;
        }
        return settings;
    }

    public void Save(AppSettings settings)
    {
        settings.ProtectedKimiApiKey = SecretProtection.Protect(settings.LocalKimiApiKey);
        settings.ProtectedDeepSeekApiKey = SecretProtection.Protect(settings.LocalDeepSeekApiKey);
        foreach (var profile in settings.DeviceProfiles)
        {
            EncryptProfile(profile);
        }

        var directory = Path.GetDirectoryName(_settingsPath)!;
        Directory.CreateDirectory(directory);
        var temporaryPath = _settingsPath + ".tmp";
        File.WriteAllText(temporaryPath, JsonSerializer.Serialize(settings, JsonOptions));
        File.Move(temporaryPath, _settingsPath, true);
    }

    public static void EncryptProfile(DeviceProfileSettings profile)
    {
        profile.ProtectedAdminToken = SecretProtection.Protect(profile.AdminToken);
        profile.ProtectedWeatherKey = SecretProtection.Protect(profile.WeatherKey);
        profile.ProtectedMqttPassword = SecretProtection.Protect(profile.MqttPassword);
        profile.ProtectedDeviceKimiKey = SecretProtection.Protect(profile.DeviceKimiKey);
        profile.ProtectedDeviceDeepSeekKey = SecretProtection.Protect(profile.DeviceDeepSeekKey);
    }

    public static void DecryptProfile(DeviceProfileSettings profile)
    {
        profile.AdminToken = SecretProtection.Unprotect(profile.ProtectedAdminToken);
        profile.WeatherKey = SecretProtection.Unprotect(profile.ProtectedWeatherKey);
        profile.MqttPassword = SecretProtection.Unprotect(profile.ProtectedMqttPassword);
        profile.DeviceKimiKey = SecretProtection.Unprotect(profile.ProtectedDeviceKimiKey);
        profile.DeviceDeepSeekKey = SecretProtection.Unprotect(profile.ProtectedDeviceDeepSeekKey);
    }

    private static DeviceProfileSettings CreateLegacyProfile(AppSettings settings)
    {
        var httpUrl = "http://192.168.1.50/";
        if (Uri.TryCreate(settings.DeviceUrl, UriKind.Absolute, out var uri) && !string.IsNullOrEmpty(uri.Host))
        {
            httpUrl = new UriBuilder(uri) { Scheme = "http", Port = 80, Path = "/", Query = string.Empty, Fragment = string.Empty }.Uri.AbsoluteUri;
        }
        return new DeviceProfileSettings
        {
            Name = "默认设备",
            HttpUrl = httpUrl,
            DeviceUrl = settings.DeviceUrl,
            ConnectionMode = settings.ConnectionMode,
            BleDeviceAddress = settings.BleDeviceAddress,
            Hostname = settings.Hostname,
            PushIntervalMs = settings.PushIntervalMs > 0 ? settings.PushIntervalMs : settings.PushIntervalSeconds * 1000,
            ResourceSampleIntervalMs = settings.ResourceSampleIntervalMs > 0 ? settings.ResourceSampleIntervalMs : 100,
            SelectedView = settings.SelectedView,
            AdminToken = Environment.GetEnvironmentVariable("ESP32_ADMIN_TOKEN") ?? string.Empty,
            DeviceKimiEndpoint = settings.KimiApiEndpoint,
            DeviceDeepSeekEndpoint = settings.DeepSeekApiEndpoint,
            DeviceDeepSeekInitial = settings.DeepSeekInitial
        };
    }
}
