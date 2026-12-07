using System.Diagnostics;
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Text.Json;

namespace Esp32AssistantManager.Services;

public sealed record ServicePingResult(string State, string Summary, long? LatencyMs);

public sealed class ServicePingService : IDisposable
{
    private readonly HttpClient _httpClient;

    public ServicePingService()
    {
        var handler = new HttpClientHandler
        {
            AutomaticDecompression = DecompressionMethods.GZip | DecompressionMethods.Deflate | DecompressionMethods.Brotli
        };
        _httpClient = new HttpClient(handler)
        {
            Timeout = Timeout.InfiniteTimeSpan
        };
    }

    public async Task<ServicePingResult> TestWeatherAsync(string? host, string? location, string? apiKey, CancellationToken cancellationToken = default)
    {
        var normalizedHost = NormalizeWeatherHost(host);
        if (string.IsNullOrEmpty(normalizedHost))
        {
            return new ServicePingResult("error", "未配置天气 API Host", null);
        }

        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeoutCts.CancelAfter(TimeSpan.FromSeconds(5));
        var stopwatch = Stopwatch.StartNew();

        var trimmedKey = apiKey?.Trim() ?? string.Empty;
        var trimmedLocation = location?.Trim() ?? string.Empty;

        try
        {
            if (!string.IsNullOrEmpty(trimmedKey) && !string.IsNullOrEmpty(trimmedLocation))
            {
                var uri = $"https://{normalizedHost}/v7/weather/now?location={Uri.EscapeDataString(trimmedLocation)}";
                using var request = new HttpRequestMessage(HttpMethod.Get, uri);
                request.Headers.TryAddWithoutValidation("X-QW-Api-Key", trimmedKey);
                using var response = await _httpClient.SendAsync(request, HttpCompletionOption.ResponseContentRead, timeoutCts.Token).ConfigureAwait(false);
                var body = await response.Content.ReadAsStringAsync(timeoutCts.Token).ConfigureAwait(false);
                var ms = stopwatch.ElapsedMilliseconds;
                var code = TryReadQWeatherCode(body);

                if (response.IsSuccessStatusCode && string.Equals(code, "200", StringComparison.Ordinal))
                {
                    return new ServicePingResult("ok", $"正常 · {ms} ms（API 鉴权通过）", ms);
                }

                if (!string.IsNullOrEmpty(code))
                {
                    return new ServicePingResult("warn", $"主机可达 · {ms} ms（接口返回 code={code}）", ms);
                }

                return response.IsSuccessStatusCode
                    ? new ServicePingResult("ok", $"主机可达 · {ms} ms（HTTP {(int)response.StatusCode}）", ms)
                    : new ServicePingResult("warn", $"主机可达 · {ms} ms（HTTP {(int)response.StatusCode}）", ms);
            }

            using var tcp = new TcpClient();
            await tcp.ConnectAsync(normalizedHost, 443, timeoutCts.Token).ConfigureAwait(false);
            var connectMs = stopwatch.ElapsedMilliseconds;
            var hint = string.IsNullOrEmpty(trimmedKey) ? "未填本机 Key，仅测连通" : "未填坐标，仅测连通";
            return new ServicePingResult("ok", $"主机可达 · {connectMs} ms（{hint}）", connectMs);
        }
        catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested)
        {
            return new ServicePingResult("error", $"连接超时（{normalizedHost}）", null);
        }
        catch (SocketException exception)
        {
            return new ServicePingResult("error", $"无法连接（{normalizedHost}）：{exception.SocketErrorCode}", null);
        }
        catch (HttpRequestException exception)
        {
            return new ServicePingResult("error", $"请求失败（{normalizedHost}）：{exception.Message}", null);
        }
    }

    public async Task<ServicePingResult> TestMqttAsync(string? host, int port, CancellationToken cancellationToken = default)
    {
        var (resolvedHost, resolvedPort) = NormalizeMqttEndpoint(host, port);
        if (string.IsNullOrEmpty(resolvedHost))
        {
            return new ServicePingResult("error", "未配置 MQTT Host", null);
        }

        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeoutCts.CancelAfter(TimeSpan.FromSeconds(5));
        var stopwatch = Stopwatch.StartNew();

        try
        {
            using var tcp = new TcpClient();
            await tcp.ConnectAsync(resolvedHost, resolvedPort, timeoutCts.Token).ConfigureAwait(false);
            var ms = stopwatch.ElapsedMilliseconds;
            return new ServicePingResult("ok", $"连通 · {ms} ms（{resolvedHost}:{resolvedPort}）", ms);
        }
        catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested)
        {
            return new ServicePingResult("error", $"连接超时（{resolvedHost}:{resolvedPort}）", null);
        }
        catch (SocketException exception)
        {
            return new ServicePingResult("error", $"无法连接（{resolvedHost}:{resolvedPort}）：{exception.SocketErrorCode}", null);
        }
    }

    public async Task<ServicePingResult> TestNtpAsync(IEnumerable<string?> servers, CancellationToken cancellationToken = default)
    {
        var targets = servers
            .Select(NormalizeNtpEndpoint)
            .Where(item => !string.IsNullOrEmpty(item.Host))
            .DistinctBy(item => $"{item.Host}:{item.Port}", StringComparer.OrdinalIgnoreCase)
            .ToList();

        if (targets.Count == 0)
        {
            return new ServicePingResult("error", "未配置 NTP 服务器", null);
        }

        var probes = await Task.WhenAll(targets.Select(item => ProbeNtpServerAsync(item.Host, item.Port, cancellationToken))).ConfigureAwait(false);
        var succeeded = probes.Where(item => item.Ok).ToList();
        var failed = probes.Where(item => !item.Ok).ToList();

        if (succeeded.Count == probes.Length)
        {
            var detail = string.Join(" / ", succeeded.Select(item => $"{item.Host} {item.LatencyMs}ms"));
            var best = succeeded.Min(item => item.LatencyMs);
            return new ServicePingResult("ok", $"正常 · {detail}", best);
        }

        if (succeeded.Count > 0)
        {
            var okDetail = string.Join(" / ", succeeded.Select(item => $"{item.Host} {item.LatencyMs}ms"));
            var failDetail = string.Join(" / ", failed.Select(item => $"{item.Host} {item.Reason}"));
            var best = succeeded.Min(item => item.LatencyMs);
            return new ServicePingResult("warn", $"部分可用 ({succeeded.Count}/{probes.Length}) · {okDetail}；失败：{failDetail}", best);
        }

        var allFail = string.Join("；", failed.Select(item => $"{item.Host} {item.Reason}"));
        return new ServicePingResult("error", $"失败 · {allFail}", null);
    }

    private static async Task<(string Host, bool Ok, long? LatencyMs, string Reason)> ProbeNtpServerAsync(string host, int port, CancellationToken cancellationToken)
    {
        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeoutCts.CancelAfter(TimeSpan.FromMilliseconds(3500));
        var stopwatch = Stopwatch.StartNew();

        try
        {
            var addresses = await Dns.GetHostAddressesAsync(host, timeoutCts.Token).ConfigureAwait(false);
            var targetAddress = addresses.FirstOrDefault(addr => addr.AddressFamily == AddressFamily.InterNetwork)
                ?? addresses.FirstOrDefault();
            if (targetAddress is null)
            {
                return (host, false, null, "DNS 无记录");
            }

            using var udp = new UdpClient(targetAddress.AddressFamily);
            var request = new byte[48];
            request[0] = 0x1B; // LI=0, VN=3, Mode=3 (Client)
            var endpoint = new IPEndPoint(targetAddress, port);

            await udp.SendAsync(request, endpoint, timeoutCts.Token).ConfigureAwait(false);
            var received = await udp.ReceiveAsync(timeoutCts.Token).ConfigureAwait(false);
            var ms = stopwatch.ElapsedMilliseconds;

            if (received.Buffer.Length < 48 || !HasNonZeroTransmitTimestamp(received.Buffer))
            {
                return (host, false, null, "无效 NTP 响应");
            }

            return (host, true, ms, string.Empty);
        }
        catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested)
        {
            return (host, false, null, "超时");
        }
        catch (SocketException exception)
        {
            return (host, false, null, exception.SocketErrorCode.ToString());
        }
    }

    public static string NormalizeWeatherHost(string? raw)
    {
        var trimmed = raw?.Trim() ?? string.Empty;
        if (string.IsNullOrEmpty(trimmed))
        {
            return string.Empty;
        }

        if (!trimmed.Contains("://", StringComparison.Ordinal))
        {
            trimmed = $"https://{trimmed}";
        }

        return Uri.TryCreate(trimmed, UriKind.Absolute, out var uri) && !string.IsNullOrWhiteSpace(uri.Host)
            ? uri.Host
            : string.Empty;
    }

    public static (string Host, int Port) NormalizeMqttEndpoint(string? rawHost, int defaultPort)
    {
        var fallbackPort = Math.Clamp(defaultPort <= 0 ? 1883 : defaultPort, 1, 65535);
        var trimmed = rawHost?.Trim() ?? string.Empty;
        if (string.IsNullOrEmpty(trimmed))
        {
            return (string.Empty, fallbackPort);
        }

        var withScheme = trimmed.Contains("://", StringComparison.Ordinal) ? trimmed : $"mqtt://{trimmed}";
        if (Uri.TryCreate(withScheme, UriKind.Absolute, out var uri) && !string.IsNullOrWhiteSpace(uri.Host))
        {
            var resolvedPort = uri.IsDefaultPort || uri.Port <= 0 ? fallbackPort : Math.Clamp(uri.Port, 1, 65535);
            return (uri.Host, resolvedPort);
        }

        return (string.Empty, fallbackPort);
    }

    public static (string Host, int Port) NormalizeNtpEndpoint(string? raw)
    {
        var trimmed = raw?.Trim() ?? string.Empty;
        if (string.IsNullOrEmpty(trimmed))
        {
            return (string.Empty, 123);
        }

        var withScheme = trimmed.Contains("://", StringComparison.Ordinal) ? trimmed : $"ntp://{trimmed}";
        if (Uri.TryCreate(withScheme, UriKind.Absolute, out var uri) && !string.IsNullOrWhiteSpace(uri.Host))
        {
            var port = uri.IsDefaultPort || uri.Port <= 0 ? 123 : Math.Clamp(uri.Port, 1, 65535);
            return (uri.Host, port);
        }

        return (string.Empty, 123);
    }

    internal static string? TryReadQWeatherCode(string body)
    {
        if (string.IsNullOrWhiteSpace(body))
        {
            return null;
        }

        try
        {
            using var doc = JsonDocument.Parse(body);
            if (doc.RootElement.ValueKind == JsonValueKind.Object &&
                doc.RootElement.TryGetProperty("code", out var codeElement))
            {
                return codeElement.ValueKind == JsonValueKind.String
                    ? codeElement.GetString()
                    : codeElement.GetRawText();
            }
        }
        catch (JsonException)
        {
        }

        return null;
    }

    private static bool HasNonZeroTransmitTimestamp(byte[] buffer)
    {
        for (var i = 40; i < 48; i++)
        {
            if (buffer[i] != 0)
            {
                return true;
            }
        }
        return false;
    }

    public void Dispose() => _httpClient.Dispose();
}
