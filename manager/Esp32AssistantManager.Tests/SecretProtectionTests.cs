using System.Text.Json;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class SecretProtectionTests
{
    [Fact]
    public void ProtectAndUnprotect_RoundTripsCurrentUserSecret()
    {
        const string secret = "test-admin-token-123";

        var encrypted = SecretProtection.Protect(secret);

        Assert.NotEmpty(encrypted);
        Assert.NotEqual(secret, encrypted);
        Assert.Equal(secret, SecretProtection.Unprotect(encrypted));
    }

    [Fact]
    public void ProfileJson_ContainsOnlyProtectedSecretFields()
    {
        var profile = new DeviceProfileSettings
        {
            AdminToken = "plain-admin-token",
            WeatherKey = "plain-weather-key",
            MqttPassword = "plain-mqtt-password"
        };
        SettingsService.EncryptProfile(profile);

        var json = JsonSerializer.Serialize(profile);

        Assert.DoesNotContain("plain-admin-token", json);
        Assert.DoesNotContain("plain-weather-key", json);
        Assert.DoesNotContain("plain-mqtt-password", json);
        Assert.Contains("ProtectedAdminToken", json);
        Assert.Contains("ProtectedWeatherKey", json);
        Assert.Contains("ProtectedMqttPassword", json);
    }

    [Fact]
    public void Unprotect_InvalidValueReturnsEmptyInsteadOfLosingProfile()
    {
        Assert.Equal(string.Empty, SecretProtection.Unprotect("not-encrypted"));
    }
}
