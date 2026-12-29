using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class DeviceHttpClientTests
{
    [Fact]
    public void NormalizeEndpoint_ConvertsLegacyUdpAddress()
    {
        var uri = DeviceHttpClient.NormalizeEndpoint("udp://192.168.3.19:5005");

        Assert.Equal("http://192.168.3.19/", uri.AbsoluteUri);
    }

    [Fact]
    public async Task SaveConfig_OmitsBlankSecretsAndKeepsTokenOutOfBody()
    {
        await using var server = await TestHttpServer.StartAsync();
        using var client = new DeviceHttpClient();
        client.SetConnection(server.Endpoint, "secret-admin-token");

        var requestTask = server.ReadRequestAsync();
        await client.SaveConfigAsync(new DeviceConfig
        {
            Weather = new WeatherConfig { Host = "example.re.qweatherapi.com", Location = "101010100", City = "北京", IntervalMin = 30 },
            Mqtt = new MqttConfig { Host = "mqtt.local", Port = 1883, Topic = "home/electricity" },
            Ntp = new NtpConfig { Server1 = "pool.ntp.org" }
        }, false, false, CancellationToken.None);
        var request = await requestTask;

        Assert.Equal("/api/config", request.Path);
        Assert.Equal("Bearer secret-admin-token", request.Authorization);
        Assert.DoesNotContain("secret-admin-token", request.Body);
        using var json = JsonDocument.Parse(request.Body);
        Assert.False(json.RootElement.GetProperty("weather").TryGetProperty("key", out _));
        Assert.False(json.RootElement.GetProperty("mqtt").TryGetProperty("pass", out _));
    }

    [Fact]
    public async Task SaveQuota_ClearSecretSendsExplicitNull()
    {
        await using var server = await TestHttpServer.StartAsync();
        using var client = new DeviceHttpClient();
        client.SetConnection(server.Endpoint, "token");

        var requestTask = server.ReadRequestAsync();
        await client.SaveQuotaConfigAsync(new DeviceQuotaConfig
        {
            KimiEndpoint = "https://api.kimi.com/coding/v1/usages",
            DeepSeekEndpoint = "https://api.deepseek.com/user/balance",
            IntervalMin = 30
        }, true, false, CancellationToken.None);
        var request = await requestTask;

        using var json = JsonDocument.Parse(request.Body);
        Assert.Equal(JsonValueKind.Null, json.RootElement.GetProperty("kimi_key").ValueKind);
        Assert.False(json.RootElement.TryGetProperty("deepseek_key", out _));
    }

    [Fact]
    public async Task SaveSchedules_RejectsPayloadWithoutItemsBeforeNetwork()
    {
        using var client = new DeviceHttpClient();
        client.SetConnection("http://127.0.0.1/", "token");

        await Assert.ThrowsAsync<ArgumentException>(() =>
            client.SaveSchedulesAsync("{\"mode\":\"replace\"}", "replace", CancellationToken.None));
    }

    [Fact]
    public async Task GetState_HtmlErrorPageReturnsDiagnosticNotJsonReaderException()
    {
        await using var server = await TestHttpServer.StartAsync();
        server.StatusCode = 500;
        server.Reason = "Internal Server Error";
        server.ContentType = "text/html";
        server.ResponseBody = "<!DOCTYPE html><html><title>IIS 10.0 detailed error</title></html>";
        using var client = new DeviceHttpClient();
        client.SetConnection(server.Endpoint, string.Empty);
        var requestTask = server.ReadRequestAsync();

        var exception = await Assert.ThrowsAsync<DeviceApiException>(() => client.GetStateAsync(CancellationToken.None));
        await requestTask;
        Assert.Contains("HTML", exception.Message);
        Assert.Contains("IIS", exception.Message);
    }

    [Fact]
    public async Task GetState_HtmlSuccessPageReturnsDiagnosticNotJsonReaderException()
    {
        await using var server = await TestHttpServer.StartAsync();
        server.ContentType = "text/html";
        server.ResponseBody = "<html><title>Proxy login</title></html>";
        using var client = new DeviceHttpClient();
        client.SetConnection(server.Endpoint, string.Empty);
        var requestTask = server.ReadRequestAsync();

        var exception = await Assert.ThrowsAsync<DeviceApiException>(() => client.GetStateAsync(CancellationToken.None));
        await requestTask;
        Assert.Contains("非 JSON", exception.Message);
        Assert.Contains("代理", exception.Message);
    }

    [Fact]
    public async Task DownloadIcs_RejectsEmptyAndJsonErrorResponses()
    {
        await using var server = await TestHttpServer.StartAsync();
        using var client = new DeviceHttpClient();
        client.SetConnection(server.Endpoint, "secret-token");

        server.ContentType = "application/json";
        server.ResponseBody = "{\"ok\":false,\"error\":\"SD 卡未挂载\"}";
        var jsonRequest = server.ReadRequestAsync();
        var jsonEx = await Assert.ThrowsAsync<DeviceApiException>(() => client.DownloadIcsAsync(CancellationToken.None));
        var reqInfo = await jsonRequest;
        Assert.Equal("/api/calendar/ics", reqInfo.Path);
        Assert.Contains("SD 卡未挂载", jsonEx.Message);

        server.ContentType = "text/calendar";
        server.ResponseBody = string.Empty;
        var emptyRequest = server.ReadRequestAsync();
        var emptyEx = await Assert.ThrowsAsync<DeviceApiException>(() => client.DownloadIcsAsync(CancellationToken.None));
        await emptyRequest;
        Assert.Contains("为空", emptyEx.Message);
    }

    [Fact]
    public async Task DownloadIcs_ReturnsValidCalendarBytes()
    {
        await using var server = await TestHttpServer.StartAsync();
        using var client = new DeviceHttpClient();
        client.SetConnection(server.Endpoint, "secret-token");

        const string ics = "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nDTSTART:20261207T090000\r\nSUMMARY:测试\r\nEND:VEVENT\r\nEND:VCALENDAR";
        server.ContentType = "text/calendar";
        server.ResponseBody = ics;
        var requestTask = server.ReadRequestAsync();

        var bytes = await client.DownloadIcsAsync(CancellationToken.None);
        await requestTask;
        Assert.Equal(ics, Encoding.UTF8.GetString(bytes));
    }

    [Fact]
    public async Task LoginUtodoCloud_SendsEsp32ContextWithoutAdminTokenAndReturnsDeviceToken()
    {
        await using var cloudServer = await TestHttpServer.StartAsync();
        using var client = new DeviceHttpClient();
        client.SetConnection("http://192.168.3.19/", "esp32-admin-secret");

        cloudServer.ResponseBody = "{\"ok\":true,\"token\":\"utd_device_token_123456\",\"userId\":\"lin\",\"displayName\":\"林\",\"device\":{\"deviceId\":\"esp32-rlcd-ac8a08\"}}";
        var requestTask = cloudServer.ReadRequestAsync();

        var result = await client.LoginUtodoCloudAsync(
            cloudServer.Endpoint,
            "lin",
            "my-pass-123",
            "esp32-rlcd-ac8a08",
            CancellationToken.None);
        var req = await requestTask;

        Assert.Equal("/v1/auth/login", req.Path);
        Assert.Equal(string.Empty, req.Authorization);
        using var body = JsonDocument.Parse(req.Body);
        Assert.Equal("lin", body.RootElement.GetProperty("username").GetString());
        Assert.Equal("my-pass-123", body.RootElement.GetProperty("password").GetString());
        Assert.Equal("esp32-rlcd-ac8a08", body.RootElement.GetProperty("deviceId").GetString());
        Assert.Equal("esp32", body.RootElement.GetProperty("platform").GetString());
        Assert.Equal("utd_device_token_123456", result.Token);
        Assert.Equal("lin", result.UserId);
        Assert.Equal("林", result.DisplayName);
        Assert.Equal("esp32-rlcd-ac8a08", result.DeviceId);
    }

    [Fact]
    public async Task LoginUtodoCloud_SurfacesServerErrorOnUnauthorized()
    {
        await using var cloudServer = await TestHttpServer.StartAsync();
        using var client = new DeviceHttpClient();
        cloudServer.StatusCode = 401;
        cloudServer.Reason = "Unauthorized";
        cloudServer.ResponseBody = "{\"error\":\"用户名或密码错误\"}";
        var requestTask = cloudServer.ReadRequestAsync();

        var ex = await Assert.ThrowsAsync<DeviceApiException>(() =>
            client.LoginUtodoCloudAsync(cloudServer.Endpoint, "lin", "wrong", "esp32-rlcd-ac8a08", CancellationToken.None));
        await requestTask;
        Assert.Contains("用户名或密码错误", ex.Message);
    }

    [Fact]
    public async Task SaveProactiveConfig_SendsClampedElecLowKwhAndBatteryLowPct()
    {
        await using var server = await TestHttpServer.StartAsync();
        using var client = new DeviceHttpClient();
        client.SetConnection(server.Endpoint, "admin-tok");
        var requestTask = server.ReadRequestAsync();

        await client.SaveProactiveConfigAsync(new DeviceProactiveConfig
        {
            AlertElec = true,
            ElecLowKwh = 25,
            BatteryLowPct = 20
        }, CancellationToken.None);

        var (path, auth, rawBody) = await requestTask;
        Assert.Equal("/api/proactive/config", path);
        Assert.Equal("Bearer admin-tok", auth);
        using var doc = JsonDocument.Parse(rawBody);
        Assert.Equal(25, doc.RootElement.GetProperty("elec_low_kwh").GetInt32());
        Assert.Equal(20, doc.RootElement.GetProperty("battery_low_pct").GetInt32());
    }

    private sealed class TestHttpServer : IAsyncDisposable
    {
        private readonly TcpListener _listener = new(IPAddress.Loopback, 0);

        private TestHttpServer()
        {
            _listener.Start();
            Endpoint = $"http://127.0.0.1:{((IPEndPoint)_listener.LocalEndpoint).Port}/";
        }

        public string Endpoint { get; }
        public int StatusCode { get; set; } = 200;
        public string Reason { get; set; } = "OK";
        public string ContentType { get; set; } = "application/json";
        public string ResponseBody { get; set; } = "{\"ok\":true}";

        public static async Task<TestHttpServer> StartAsync()
        {
            await Task.Yield();
            return new TestHttpServer();
        }

        public async Task<(string Path, string Authorization, string Body)> ReadRequestAsync()
        {
            using var client = await _listener.AcceptTcpClientAsync();
            var stream = client.GetStream();
            using var reader = new StreamReader(stream, Encoding.UTF8, leaveOpen: true);
            var requestLine = await reader.ReadLineAsync() ?? string.Empty;
            var authorization = string.Empty;
            var contentLength = 0;
            while (await reader.ReadLineAsync() is { Length: > 0 } header)
            {
                if (header.StartsWith("Authorization:", StringComparison.OrdinalIgnoreCase))
                {
                    authorization = header[(header.IndexOf(':') + 1)..].Trim();
                }
                if (header.StartsWith("Content-Length:", StringComparison.OrdinalIgnoreCase))
                {
                    contentLength = int.Parse(header[(header.IndexOf(':') + 1)..].Trim());
                }
            }
            var buffer = new char[contentLength];
            if (contentLength > 0)
            {
                await reader.ReadBlockAsync(buffer, 0, contentLength);
            }
            var body = new string(buffer);
            var payload = Encoding.UTF8.GetBytes(ResponseBody);
            var headers = Encoding.ASCII.GetBytes($"HTTP/1.1 {StatusCode} {Reason}\r\nContent-Type: {ContentType}\r\nContent-Length: {payload.Length}\r\nConnection: close\r\n\r\n");
            await stream.WriteAsync(headers);
            await stream.WriteAsync(payload);
            await stream.FlushAsync();
            client.Client.Shutdown(SocketShutdown.Send);
            var path = requestLine.Split(' ').ElementAtOrDefault(1) ?? string.Empty;
            return (path, authorization, body);
        }

        public ValueTask DisposeAsync()
        {
            _listener.Stop();
            return ValueTask.CompletedTask;
        }
    }
}
