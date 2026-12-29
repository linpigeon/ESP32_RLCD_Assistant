using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;
using Esp32AssistantManager.ViewModels;

namespace Esp32AssistantManager.Tests;

public sealed class SettingsServiceTests
{
    [Fact]
    public void SaveAndLoad_PersistsProfilesAndEncryptedSecrets()
    {
        var directory = Path.Combine(Path.GetTempPath(), $"esp32-manager-test-{Guid.NewGuid():N}");
        var path = Path.Combine(directory, "settings.json");
        try
        {
            var profile = new DeviceProfileSettings
            {
                Name = "实验室设备",
                HttpUrl = "http://192.168.3.19/",
                SelectedView = "resources",
                AdminToken = "admin-secret",
                WeatherKey = "weather-secret",
                DeviceKimiKey = "kimi-secret"
            };
            var settings = new AppSettings
            {
                ActiveDeviceProfileId = profile.Id,
                DeviceProfiles = [profile],
                LocalKimiApiKey = "local-kimi-secret",
                CloseToTray = false
            };
            var service = new SettingsService(path);
            service.Save(settings);

            var rawJson = File.ReadAllText(path);
            Assert.DoesNotContain("admin-secret", rawJson);
            Assert.DoesNotContain("weather-secret", rawJson);
            Assert.DoesNotContain("kimi-secret", rawJson);
            Assert.DoesNotContain("local-kimi-secret", rawJson);

            var loaded = new SettingsService(path).Load();
            Assert.Equal("实验室设备", loaded.DeviceProfiles[0].Name);
            Assert.Equal("resources", loaded.DeviceProfiles[0].SelectedView);
            Assert.Equal(profile.Id, loaded.ActiveDeviceProfileId);
            Assert.Equal("admin-secret", loaded.DeviceProfiles[0].AdminToken);
            Assert.Equal("weather-secret", loaded.DeviceProfiles[0].WeatherKey);
            Assert.Equal("kimi-secret", loaded.DeviceProfiles[0].DeviceKimiKey);
            Assert.Equal("local-kimi-secret", loaded.LocalKimiApiKey);
            Assert.False(loaded.CloseToTray);
        }
        finally
        {
            if (Directory.Exists(directory))
            {
                Directory.Delete(directory, true);
            }
        }
    }

    [Fact]
    public void Load_EmptyFileCreatesLegacyDefaultProfile()
    {
        var path = Path.Combine(Path.GetTempPath(), $"esp32-manager-test-{Guid.NewGuid():N}", "settings.json");
        try
        {
            var settings = new SettingsService(path).Load();

            var profile = Assert.Single(settings.DeviceProfiles);
            Assert.Equal("默认设备", profile.Name);
            Assert.Equal(profile.Id, settings.ActiveDeviceProfileId);
            Assert.True(settings.GeminiAutoPollEnabled);
            Assert.Equal(15, settings.GeminiPollIntervalMin);
            Assert.True(settings.CloseToTray);
        }
        finally
        {
            var directory = Path.GetDirectoryName(path);
            if (Directory.Exists(directory))
            {
                Directory.Delete(directory, true);
            }
        }
    }

    [Theory]
    [InlineData(0, 15)]
    [InlineData(-5, 15)]
    [InlineData(2, 5)]
    [InlineData(15, 15)]
    [InlineData(60, 60)]
    [InlineData(2000, 1440)]
    public void ClampGeminiPollIntervalMin_EnforcesBounds(int input, int expected)
    {
        Assert.Equal(expected, MainViewModel.ClampGeminiPollIntervalMin(input));
    }
}
