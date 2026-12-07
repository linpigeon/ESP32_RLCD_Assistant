using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class ProviderQuotaServiceTests
{
    [Fact]
    public async Task FetchKimiAsync_RejectsPlainHttpBeforeSendingCredentials()
    {
        using var service = new ProviderQuotaService();

        var exception = await Assert.ThrowsAsync<ArgumentException>(() =>
            service.FetchKimiAsync("http://127.0.0.1/usages", "secret"));

        Assert.Contains("HTTPS", exception.Message);
    }

    [Fact]
    public async Task FetchDeepSeekAsync_RejectsPlainHttpBeforeSendingCredentials()
    {
        using var service = new ProviderQuotaService();

        var exception = await Assert.ThrowsAsync<ArgumentException>(() =>
            service.FetchDeepSeekAsync("http://127.0.0.1/balance", "secret"));

        Assert.Contains("HTTPS", exception.Message);
    }
}
