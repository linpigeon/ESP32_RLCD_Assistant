using System.Net;
using System.Net.Sockets;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class ServicePingServiceTests
{
    [Theory]
    [InlineData("devapi.qweather.com", "devapi.qweather.com")]
    [InlineData("https://abc.re.qweatherapi.com/v7/weather/now", "abc.re.qweatherapi.com")]
    [InlineData("  http://weather.example.com/  ", "weather.example.com")]
    [InlineData("", "")]
    [InlineData("   ", "")]
    public void NormalizeWeatherHost_ExtractsHost(string input, string expected)
    {
        Assert.Equal(expected, ServicePingService.NormalizeWeatherHost(input));
    }

    [Theory]
    [InlineData("broker.emqx.io", 1883, "broker.emqx.io", 1883)]
    [InlineData("mqtt://192.168.1.10:8883", 1883, "192.168.1.10", 8883)]
    [InlineData("192.168.1.10:1884", 1883, "192.168.1.10", 1884)]
    [InlineData("", 1883, "", 1883)]
    public void NormalizeMqttEndpoint_ParsesHostAndPort(string host, int defaultPort, string expectedHost, int expectedPort)
    {
        var (resolvedHost, resolvedPort) = ServicePingService.NormalizeMqttEndpoint(host, defaultPort);
        Assert.Equal(expectedHost, resolvedHost);
        Assert.Equal(expectedPort, resolvedPort);
    }

    [Theory]
    [InlineData("ntp.aliyun.com", "ntp.aliyun.com", 123)]
    [InlineData("ntp://127.0.0.1:12345", "127.0.0.1", 12345)]
    [InlineData("  ", "", 123)]
    public void NormalizeNtpEndpoint_ParsesHostAndPort(string input, string expectedHost, int expectedPort)
    {
        var (host, port) = ServicePingService.NormalizeNtpEndpoint(input);
        Assert.Equal(expectedHost, host);
        Assert.Equal(expectedPort, port);
    }

    [Fact]
    public async Task EmptyConfigs_ReturnErrorImmediately()
    {
        using var service = new ServicePingService();

        var weather = await service.TestWeatherAsync("", "101010100", "");
        var mqtt = await service.TestMqttAsync("", 1883);
        var ntp = await service.TestNtpAsync(["", "   ", null]);

        Assert.Equal("error", weather.State);
        Assert.Equal("error", mqtt.State);
        Assert.Equal("error", ntp.State);
    }

    [Fact]
    public async Task TestMqttAsync_ConnectsToLocalTcpListener()
    {
        using var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        var port = ((IPEndPoint)listener.LocalEndpoint).Port;
        var acceptTask = listener.AcceptTcpClientAsync();

        using var service = new ServicePingService();
        var result = await service.TestMqttAsync("127.0.0.1", port);

        using var accepted = await acceptTask.WaitAsync(TimeSpan.FromSeconds(2));
        Assert.Equal("ok", result.State);
        Assert.NotNull(result.LatencyMs);
        Assert.Contains($"{port}", result.Summary);
    }

    [Fact]
    public async Task TestNtpAsync_ProbesLocalUdpSntpMockServer()
    {
        using var server = new UdpClient(new IPEndPoint(IPAddress.Loopback, 0));
        var port = ((IPEndPoint)server.Client.LocalEndPoint!).Port;
        var replyTask = Task.Run(async () =>
        {
            var received = await server.ReceiveAsync();
            var response = new byte[48];
            response[0] = 0x1C; // VN=3, Mode=4 (Server)
            response[40] = 0xEA; // Non-zero transmit timestamp
            await server.SendAsync(response, received.RemoteEndPoint);
        });

        using var service = new ServicePingService();
        var result = await service.TestNtpAsync([$"127.0.0.1:{port}"]);
        await replyTask.WaitAsync(TimeSpan.FromSeconds(2));

        Assert.Equal("ok", result.State);
        Assert.NotNull(result.LatencyMs);
        Assert.Contains("127.0.0.1", result.Summary);
    }
}
