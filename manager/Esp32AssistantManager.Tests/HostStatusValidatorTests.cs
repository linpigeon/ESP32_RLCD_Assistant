using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class HostStatusValidatorTests
{
    [Theory]
    [InlineData(-0.1)]
    [InlineData(100.1)]
    [InlineData(double.NaN)]
    [InlineData(double.PositiveInfinity)]
    public void ValidateContent_RejectsInvalidFiveHourPercent(double percent)
    {
        var snapshot = CreateValidSnapshot();
        snapshot.Providers.KimiFiveHour = new ProviderQuota { Percent = percent, Unit = "%" };

        Assert.Throws<ArgumentException>(() => HostStatusValidator.ValidateContent(snapshot));
    }

    [Fact]
    public void ValidateContent_RejectsNegativeResetTime()
    {
        var snapshot = CreateValidSnapshot();
        snapshot.Providers.KimiFiveHour = new ProviderQuota { Percent = 50, Unit = "%", ResetAt = -1 };

        Assert.Throws<ArgumentException>(() => HostStatusValidator.ValidateContent(snapshot));
    }

    [Fact]
    public void ValidateContent_AcceptsUnknownFiveHourQuota()
    {
        var snapshot = CreateValidSnapshot();
        snapshot.Providers.KimiFiveHour = null;

        HostStatusValidator.ValidateContent(snapshot);
    }

    [Theory]
    [InlineData("http://192.168.1.50:5005")]
    [InlineData("udp://192.168.1.50:0")]
    [InlineData("udp://user@192.168.1.50:5005")]
    public void ValidateConnection_RejectsInvalidUdpEndpoint(string endpoint)
    {
        Assert.Throws<ArgumentException>(() => HostStatusValidator.ValidateConnection(
            "udp", endpoint, new string('a', 64)));
    }

    [Fact]
    public void ValidateContent_AcceptsValidNetworkSpeedsAndRejectsNegative()
    {
        var valid = CreateValidSnapshot();
        valid.Resources.NetUpKbps = 128.5;
        valid.Resources.NetDownKbps = 2048.0;
        HostStatusValidator.ValidateContent(valid);

        var badUp = CreateValidSnapshot();
        badUp.Resources.NetUpKbps = -1;
        Assert.Throws<ArgumentException>(() => HostStatusValidator.ValidateContent(badUp));

        var badDown = CreateValidSnapshot();
        badDown.Resources.NetDownKbps = double.PositiveInfinity;
        Assert.Throws<ArgumentException>(() => HostStatusValidator.ValidateContent(badDown));
    }

    [Theory]
    [InlineData(0, "0.0 KB/s")]
    [InlineData(15360, "15.0 KB/s")]
    [InlineData(524288, "512 KB/s")]
    [InlineData(2621440, "2.50 MB/s")]
    [InlineData(52428800, "50.0 MB/s")]
    public void FormatNetworkSpeed_FormatsExpectedUnits(double bytesPerSec, string expected)
    {
        Assert.Equal(expected, SystemPerformanceMonitor.FormatNetworkSpeed(bytesPerSec));
    }

    private static HostStatusSnapshot CreateValidSnapshot() => new()
    {
        Hostname = "TEST-PC",
        View = "overview",
        Resources = new ResourceStatus { CpuPercent = 10, MemoryPercent = 20 },
        Providers = new ProviderStatus
        {
            Kimi = new ProviderQuota { Percent = 75, Unit = "%" },
            DeepSeek = new ProviderQuota { Remaining = 10, Unit = "CNY" }
        },
        Ai = new AiStatus { State = "idle", Message = string.Empty }
    };
}
