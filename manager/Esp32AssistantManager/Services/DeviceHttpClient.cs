using System.IO;
using System.Net;
using System.Net.Http;
using System.Net.Http.Headers;
using System.Text;
using System.Text.Json;
using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.Services;

public sealed class DeviceHttpClient : IDisposable
{
    private static readonly JsonSerializerOptions JsonOptions = new(JsonSerializerDefaults.Web);
    private readonly HttpClient _httpClient = new() { Timeout = TimeSpan.FromMinutes(5) };
    private string _endpoint = "http://192.168.1.50/";
    private string _adminToken = string.Empty;

    public void SetConnection(string endpoint, string adminToken)
    {
        _endpoint = NormalizeEndpoint(endpoint).AbsoluteUri;
        _adminToken = adminToken.Trim();
    }

    public Task<DeviceState> GetStateAsync(CancellationToken cancellationToken) =>
        GetJsonAsync<DeviceState>("/api/state", false, cancellationToken);

    public Task<DeviceConfig> GetConfigAsync(CancellationToken cancellationToken) =>
        GetJsonAsync<DeviceConfig>("/api/config", true, cancellationToken);

    public Task<DeviceQuotaConfig> GetQuotaConfigAsync(CancellationToken cancellationToken) =>
        GetJsonAsync<DeviceQuotaConfig>("/api/quota", true, cancellationToken);

    public async Task SaveConfigAsync(DeviceConfig config, bool clearWeatherKey, bool clearMqttPassword, CancellationToken cancellationToken)
    {
        var weather = new Dictionary<string, object?>
        {
            ["host"] = config.Weather.Host.Trim(),
            ["location"] = config.Weather.Location.Trim(),
            ["city"] = config.Weather.City.Trim(),
            ["interval_min"] = config.Weather.IntervalMin
        };
        AddSecret(weather, "key", config.Weather.Key, clearWeatherKey);
        var mqtt = new Dictionary<string, object?>
        {
            ["host"] = config.Mqtt.Host.Trim(),
            ["port"] = config.Mqtt.Port,
            ["topic"] = config.Mqtt.Topic.Trim(),
            ["command_topic"] = config.Mqtt.CommandTopic.Trim(),
            ["response_topic"] = config.Mqtt.ResponseTopic.Trim(),
            ["query_interval_min"] = config.Mqtt.QueryIntervalMin,
            ["user"] = config.Mqtt.User.Trim()
        };
        AddSecret(mqtt, "pass", config.Mqtt.Password, clearMqttPassword);
        await PostJsonAsync("/api/config", new
        {
            weather,
            mqtt,
            ntp = new
            {
                s1 = config.Ntp.Server1.Trim(),
                s2 = config.Ntp.Server2.Trim(),
                s3 = config.Ntp.Server3.Trim()
            }
        }, cancellationToken).ConfigureAwait(false);
    }

    public async Task SaveQuotaConfigAsync(DeviceQuotaConfig config, bool clearKimiKey, bool clearDeepSeekKey, CancellationToken cancellationToken)
    {
        var body = new Dictionary<string, object?>
        {
            ["kimi_endpoint"] = config.KimiEndpoint.Trim(),
            ["deepseek_endpoint"] = config.DeepSeekEndpoint.Trim(),
            ["deepseek_initial"] = config.DeepSeekInitial,
            ["interval_min"] = config.IntervalMin
        };
        AddSecret(body, "kimi_key", config.KimiKey, clearKimiKey);
        AddSecret(body, "deepseek_key", config.DeepSeekKey, clearDeepSeekKey);
        await PostJsonAsync("/api/quota", body, cancellationToken).ConfigureAwait(false);
    }

    public Task RefreshQuotaAsync(CancellationToken cancellationToken) =>
        PostJsonAsync("/api/quota/refresh", new { }, cancellationToken);

    public Task<DeviceVoiceConfig> GetVoiceConfigAsync(CancellationToken cancellationToken) =>
        GetJsonAsync<DeviceVoiceConfig>("/api/voice/config", true, cancellationToken);

    public async Task SaveVoiceConfigAsync(DeviceVoiceConfig config, bool clearApiKey, bool clearTtsKey, CancellationToken cancellationToken)
    {
        var body = new Dictionary<string, object?>
        {
            ["enabled"] = config.Enabled,
            ["wake_mode"] = string.IsNullOrWhiteSpace(config.WakeMode) ? "esp_sr" : config.WakeMode.Trim(),
            ["asr_endpoint"] = config.AsrEndpoint.Trim(),
            ["chat_endpoint"] = config.ChatEndpoint.Trim(),
            ["chat_model"] = config.ChatModel.Trim(),
            ["web_search"] = config.WebSearch,
            ["thinking"] = config.Thinking,
            ["continuous"] = config.Continuous,
            ["tts_endpoint"] = config.TtsEndpoint.Trim(),
            ["tts_model"] = config.TtsModel.Trim(),
            ["tts_voice"] = config.TtsVoice.Trim(),
            ["volume"] = Math.Clamp(config.Volume, 0, 100)
        };
        AddSecret(body, "api_key", config.ApiKey, clearApiKey);
        AddSecret(body, "tts_key", config.TtsKey, clearTtsKey);
        await PostJsonAsync("/api/voice/config", body, cancellationToken).ConfigureAwait(false);
    }

    public Task ClearDeviceVoiceHistoryAsync(CancellationToken cancellationToken) =>
        PostJsonAsync("/api/voice/clear", new { }, cancellationToken);

    public Task TestDeviceWakeSoundAsync(CancellationToken cancellationToken) =>
        PostJsonAsync("/api/voice/test_wake", new { }, cancellationToken);

    public Task<DeviceUtodoConfig> GetUtodoConfigAsync(CancellationToken cancellationToken) =>
        GetJsonAsync<DeviceUtodoConfig>("/api/utodo/config", true, cancellationToken);

    public async Task SaveUtodoConfigAsync(DeviceUtodoConfig config, bool clearToken, CancellationToken cancellationToken)
    {
        var body = new Dictionary<string, object?>
        {
            ["enabled"] = config.Enabled,
            ["server_url"] = config.ServerUrl.Trim(),
            ["interval_min"] = Math.Clamp(config.IntervalMin, 1, 120),
            ["push_tts"] = config.PushTts,
            ["schedule_sync"] = config.ScheduleSync,
            ["dnd_start"] = Math.Clamp(config.DndStart, 0, 23),
            ["dnd_end"] = Math.Clamp(config.DndEnd, 0, 23)
        };
        AddSecret(body, "token", config.Token, clearToken);
        await PostJsonAsync("/api/utodo/config", body, cancellationToken).ConfigureAwait(false);
    }

    public Task PairUtodoAsync(string serverUrl, string pairCode, CancellationToken cancellationToken) =>
        PostJsonAsync("/api/utodo/pair", new
        {
            server_url = serverUrl.Trim(),
            pair_code = pairCode.Trim()
        }, cancellationToken);

    public async Task<UtodoCloudLoginResult> LoginUtodoCloudAsync(
        string serverUrl,
        string username,
        string password,
        string? deviceId,
        CancellationToken cancellationToken)
    {
        var cleanUrl = serverUrl.Trim().TrimEnd('/');
        if (!Uri.TryCreate(cleanUrl, UriKind.Absolute, out var baseUri) ||
            (baseUri.Scheme != Uri.UriSchemeHttp && baseUri.Scheme != Uri.UriSchemeHttps) ||
            string.IsNullOrEmpty(baseUri.Host) || !string.IsNullOrEmpty(baseUri.UserInfo))
        {
            throw new ArgumentException("Cloud Server 地址必须是有效的 http:// 或 https:// 地址。");
        }

        var cleanUser = username.Trim();
        if (string.IsNullOrWhiteSpace(cleanUser) || string.IsNullOrEmpty(password))
        {
            throw new ArgumentException("请填写 UniversityToDo 账号和密码。");
        }

        var payload = new Dictionary<string, object?>
        {
            ["username"] = cleanUser,
            ["password"] = password,
            ["deviceName"] = "ESP32-S3-RLCD",
            ["platform"] = "esp32",
            ["osInfo"] = "ESP-IDF 6.1",
            ["appVersion"] = "1.1.0"
        };
        var cleanDeviceId = deviceId?.Trim();
        if (!string.IsNullOrWhiteSpace(cleanDeviceId) && cleanDeviceId != "--")
        {
            payload["deviceId"] = cleanDeviceId;
        }

        var loginUri = new Uri(new Uri(cleanUrl + "/"), "v1/auth/login");
        using var request = new HttpRequestMessage(HttpMethod.Post, loginUri)
        {
            Content = new StringContent(JsonSerializer.Serialize(payload, JsonOptions), Encoding.UTF8, "application/json")
        };
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeout.CancelAfter(TimeSpan.FromSeconds(20));

        HttpResponseMessage response;
        try
        {
            response = await _httpClient.SendAsync(request, HttpCompletionOption.ResponseHeadersRead, timeout.Token).ConfigureAwait(false);
        }
        catch (OperationCanceledException exception) when (!cancellationToken.IsCancellationRequested)
        {
            throw new DeviceApiException("连接 Cloud Server 超时，请检查云端地址和网络连接。", exception);
        }
        catch (HttpRequestException exception)
        {
            throw new DeviceApiException($"无法连接 Cloud Server：{exception.Message}", exception);
        }

        using (response)
        {
            var body = await response.Content.ReadAsStringAsync(timeout.Token).ConfigureAwait(false);
            if (!response.IsSuccessStatusCode)
            {
                throw new DeviceApiException($"云端登录失败（HTTP {(int)response.StatusCode}）：{ExtractError(body)}");
            }

            using var json = ParseJson(body, "/v1/auth/login");
            var root = json.RootElement;
            if (root.TryGetProperty("ok", out var okEl) && okEl.ValueKind == JsonValueKind.False)
            {
                throw new DeviceApiException($"云端登录失败：{ReadError(root)}");
            }

            var token = root.TryGetProperty("token", out var tokenEl) && tokenEl.ValueKind == JsonValueKind.String
                ? tokenEl.GetString() ?? string.Empty
                : string.Empty;
            if (string.IsNullOrWhiteSpace(token))
            {
                throw new DeviceApiException("云端登录响应缺少设备令牌（token）。");
            }

            var userId = root.TryGetProperty("userId", out var uidEl) && uidEl.ValueKind == JsonValueKind.String
                ? uidEl.GetString() ?? cleanUser
                : cleanUser;
            var displayName = root.TryGetProperty("displayName", out var dnEl) && dnEl.ValueKind == JsonValueKind.String
                ? dnEl.GetString() ?? string.Empty
                : string.Empty;
            var resolvedDeviceId = cleanDeviceId ?? string.Empty;
            if (root.TryGetProperty("device", out var devEl) && devEl.ValueKind == JsonValueKind.Object &&
                devEl.TryGetProperty("deviceId", out var didEl) && didEl.ValueKind == JsonValueKind.String)
            {
                resolvedDeviceId = didEl.GetString() ?? resolvedDeviceId;
            }

            return new UtodoCloudLoginResult
            {
                Token = token,
                UserId = userId,
                DisplayName = displayName,
                DeviceId = resolvedDeviceId
            };
        }
    }

    public async Task<DeviceUtodoSyncResult> SyncUtodoAsync(CancellationToken cancellationToken)
    {
        var response = await SendAndReadAsync(new HttpRequestMessage(HttpMethod.Post, "/api/utodo/sync")
        {
            Content = new StringContent("{}", Encoding.UTF8, "application/json")
        }, true, cancellationToken).ConfigureAwait(false);
        return JsonSerializer.Deserialize<DeviceUtodoSyncResult>(response, JsonOptions) ?? new DeviceUtodoSyncResult { Ok = true };
    }

    public Task SetUtodoModeAsync(string mode, CancellationToken cancellationToken) =>
        PostJsonAsync("/api/utodo/mode", new { mode }, cancellationToken);

    public Task TestUtodoPushAsync(string title, string body, CancellationToken cancellationToken) =>
        PostJsonAsync("/api/utodo/test_push", new { title, body }, cancellationToken);

    public Task<DeviceProactiveConfig> GetProactiveConfigAsync(CancellationToken cancellationToken) =>
        GetJsonAsync<DeviceProactiveConfig>("/api/proactive/config", true, cancellationToken);

    public Task SaveProactiveConfigAsync(DeviceProactiveConfig config, CancellationToken cancellationToken) =>
        PostJsonAsync("/api/proactive/config", new
        {
            morning_enabled = config.MorningEnabled,
            morning_hour = Math.Clamp(config.MorningHour, 0, 23),
            morning_min = Math.Clamp(config.MorningMin, 0, 59),
            evening_enabled = config.EveningEnabled,
            evening_hour = Math.Clamp(config.EveningHour, 0, 23),
            evening_min = Math.Clamp(config.EveningMin, 0, 59),
            alert_weather = config.AlertWeather,
            alert_elec = config.AlertElec,
            elec_low_kwh = Math.Clamp(config.ElecLowKwh, 0, 200),
            alert_battery = config.AlertBattery,
            battery_low_pct = Math.Clamp(config.BatteryLowPct, 5, 50),
            alert_indoor = config.AlertIndoor,
            tts_enabled = config.TtsEnabled,
            dnd_start = Math.Clamp(config.DndStart, 0, 23),
            dnd_end = Math.Clamp(config.DndEnd, 0, 23)
        }, cancellationToken);

    public async Task<DeviceProactiveTriggerResult> TriggerProactiveAsync(string kind, CancellationToken cancellationToken)
    {
        var response = await SendAndReadAsync(new HttpRequestMessage(HttpMethod.Post, "/api/proactive/brief")
        {
            Content = new StringContent(JsonSerializer.Serialize(new { kind }, JsonOptions), Encoding.UTF8, "application/json")
        }, true, cancellationToken).ConfigureAwait(false);
        return JsonSerializer.Deserialize<DeviceProactiveTriggerResult>(response, JsonOptions) ?? new DeviceProactiveTriggerResult { Ok = true, Kind = kind };
    }

    public Task<string> GetLogsAsync(bool sdCard, CancellationToken cancellationToken) =>
        GetTextAsync(sdCard ? "/api/sd/log?tail=16384" : "/api/logs?tail=16384", true, cancellationToken);

    public Task<string> GetSchedulesAsync(CancellationToken cancellationToken) =>
        GetTextAsync("/api/sched?all=1", true, cancellationToken);

    public async Task SaveSchedulesAsync(string json, string mode, CancellationToken cancellationToken)
    {
        using var document = JsonDocument.Parse(json);
        if (document.RootElement.ValueKind != JsonValueKind.Object ||
            !document.RootElement.TryGetProperty("items", out var items) || items.ValueKind != JsonValueKind.Array)
        {
            throw new ArgumentException("日程 JSON 必须是包含 items 数组的对象。");
        }
        var payload = new Dictionary<string, object?>
        {
            ["mode"] = mode,
            ["items"] = items.Clone()
        };
        await PostJsonAsync("/api/sched", payload, cancellationToken).ConfigureAwait(false);
    }

    public async Task<byte[]> DownloadIcsAsync(CancellationToken cancellationToken)
    {
        var bytes = await GetBytesAsync("/api/calendar/ics", true, cancellationToken).ConfigureAwait(false);
        if (bytes.Length == 0)
        {
            throw new DeviceApiException("设备上的 ICS 文件为空（0 字节）。");
        }

        var preview = DecodeTextPreview(bytes);
        var trimmed = preview.TrimStart();
        if (trimmed.StartsWith("<!DOCTYPE", StringComparison.OrdinalIgnoreCase) ||
            trimmed.StartsWith("<html", StringComparison.OrdinalIgnoreCase))
        {
            throw new DeviceApiException("读取设备 ICS 返回了 HTML 页面（可能是代理或地址错误，而不是 ESP32）。");
        }

        if (trimmed.StartsWith('{'))
        {
            try
            {
                using var json = JsonDocument.Parse(trimmed);
                if (json.RootElement.ValueKind == JsonValueKind.Object)
                {
                    if (json.RootElement.TryGetProperty("ok", out var ok) && ok.ValueKind == JsonValueKind.False)
                    {
                        throw new DeviceApiException(ReadError(json.RootElement));
                    }
                    if (json.RootElement.TryGetProperty("error", out _))
                    {
                        throw new DeviceApiException(ReadError(json.RootElement));
                    }
                }
            }
            catch (JsonException)
            {
            }
        }

        return bytes;
    }

    public Task UploadIcsAsync(byte[] content, CancellationToken cancellationToken) =>
        SendBytesAsync(HttpMethod.Post, "/api/calendar/ics", content, "text/calendar", null, cancellationToken);

    public Task ImportIcsAsync(int days, CancellationToken cancellationToken) =>
        PostJsonAsync($"/api/calendar/ics/import?days={Math.Clamp(days, 7, 180)}", new { }, cancellationToken);

    public Task<DeviceSdInfo> GetSdInfoAsync(CancellationToken cancellationToken) =>
        GetJsonAsync<DeviceSdInfo>("/api/sd", true, cancellationToken);

    public Task<byte[]> DownloadSdFileAsync(string name, CancellationToken cancellationToken) =>
        GetBytesAsync($"/api/file?name={Uri.EscapeDataString(name)}", true, cancellationToken);

    public Task UploadSdFileAsync(string name, byte[] content, CancellationToken cancellationToken) =>
        SendBytesAsync(HttpMethod.Post, $"/api/file?name={Uri.EscapeDataString(name)}", content, "application/octet-stream", null, cancellationToken);

    public Task DeleteSdFileAsync(string name, CancellationToken cancellationToken) =>
        SendAsync(new HttpRequestMessage(HttpMethod.Delete, $"/api/file?name={Uri.EscapeDataString(name)}"), true, cancellationToken);

    public Task UploadFirmwareAsync(byte[] content, IProgress<double>? progress, CancellationToken cancellationToken) =>
        SendBytesAsync(HttpMethod.Post, "/api/ota", content, "application/octet-stream", progress, cancellationToken);

    public Task RebootAsync(CancellationToken cancellationToken) =>
        PostJsonAsync("/api/reboot", new { }, cancellationToken);

    public Task SetPowerSourceAsync(int mode, CancellationToken cancellationToken) =>
        SendAsync(new HttpRequestMessage(HttpMethod.Get, $"/api/psrc?mode={Math.Clamp(mode, 0, 2)}"), true, cancellationToken);

    public async Task<bool> SetPowerLockAsync(bool enabled, CancellationToken cancellationToken)
    {
        var response = await SendAndReadAsync(new HttpRequestMessage(HttpMethod.Get, $"/api/pmlock?on={(enabled ? 1 : 0)}"), true, cancellationToken).ConfigureAwait(false);
        using var json = ParseJson(response, "/api/pmlock");
        return json.RootElement.GetProperty("enabled").GetBoolean();
    }

    public Task RunPowerTestAsync(bool busy, CancellationToken cancellationToken) =>
        SendAsync(new HttpRequestMessage(HttpMethod.Get, $"/api/pmtest?ms=10000&core=1&busy={(busy ? 1 : 0)}"), true, cancellationToken);

    public Task DumpPowerStateAsync(CancellationToken cancellationToken) =>
        SendAsync(new HttpRequestMessage(HttpMethod.Get, "/api/pmdump"), true, cancellationToken);

    private async Task<T> GetJsonAsync<T>(string path, bool authenticated, CancellationToken cancellationToken)
    {
        var response = await SendAndReadAsync(new HttpRequestMessage(HttpMethod.Get, path), authenticated, cancellationToken).ConfigureAwait(false);
        try
        {
            return JsonSerializer.Deserialize<T>(response, JsonOptions) ?? throw new DeviceApiException($"接口 {path} 返回了空配置。");
        }
        catch (JsonException exception)
        {
            throw new DeviceApiException($"接口 {path} 返回了非 JSON 内容：{ExtractError(response)}", exception);
        }
    }

    private Task<string> GetTextAsync(string path, bool authenticated, CancellationToken cancellationToken) =>
        SendAndReadAsync(new HttpRequestMessage(HttpMethod.Get, path), authenticated, cancellationToken);

    private async Task<byte[]> GetBytesAsync(string path, bool authenticated, CancellationToken cancellationToken)
    {
        using var request = new HttpRequestMessage(HttpMethod.Get, path);
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeout.CancelAfter(TimeSpan.FromSeconds(30));
        using var response = await SendCoreAsync(request, authenticated, timeout.Token).ConfigureAwait(false);
        try
        {
            return await response.Content.ReadAsByteArrayAsync(timeout.Token).ConfigureAwait(false);
        }
        catch (OperationCanceledException exception) when (!cancellationToken.IsCancellationRequested)
        {
            throw new DeviceApiException("读取设备响应正文超时，请检查网络连接或稍后重试。", exception);
        }
        catch (Exception exception) when (exception is IOException or HttpRequestException)
        {
            throw new DeviceApiException($"读取设备响应正文失败：{exception.Message}", exception);
        }
    }

    private async Task PostJsonAsync(string path, object payload, CancellationToken cancellationToken)
    {
        using var request = new HttpRequestMessage(HttpMethod.Post, path)
        {
            Content = new StringContent(JsonSerializer.Serialize(payload, JsonOptions), Encoding.UTF8, "application/json")
        };
        await SendAsync(request, true, cancellationToken).ConfigureAwait(false);
    }

    private async Task SendBytesAsync(HttpMethod method, string path, byte[] content, string mediaType, IProgress<double>? progress, CancellationToken cancellationToken)
    {
        using var request = new HttpRequestMessage(method, path)
        {
            Content = new ProgressByteArrayContent(content, mediaType, progress)
        };
        await SendAsync(request, true, cancellationToken).ConfigureAwait(false);
        progress?.Report(100);
    }

    private async Task SendAsync(HttpRequestMessage request, bool authenticated, CancellationToken cancellationToken)
    {
        using (request)
        {
            var response = await SendAndReadAsync(request, authenticated, cancellationToken).ConfigureAwait(false);
            if (response.StartsWith('{'))
            {
                using var json = ParseJson(response, request.RequestUri?.PathAndQuery ?? "设备接口");
                if (json.RootElement.TryGetProperty("ok", out var ok) && ok.ValueKind == JsonValueKind.False)
                {
                    throw new DeviceApiException(ReadError(json.RootElement));
                }
            }
        }
    }

    private async Task<string> SendAndReadAsync(HttpRequestMessage request, bool authenticated, CancellationToken cancellationToken)
    {
        using (request)
        {
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
            timeout.CancelAfter(request.Content?.Headers.ContentLength > 1024 * 1024
                ? TimeSpan.FromMinutes(5)
                : TimeSpan.FromSeconds(30));
            using var response = await SendCoreAsync(request, authenticated, timeout.Token).ConfigureAwait(false);
            try
            {
                return await response.Content.ReadAsStringAsync(timeout.Token).ConfigureAwait(false);
            }
            catch (OperationCanceledException exception) when (!cancellationToken.IsCancellationRequested)
            {
                throw new DeviceApiException("读取设备响应正文超时，请检查网络连接或稍后重试。", exception);
            }
            catch (Exception exception) when (exception is IOException or HttpRequestException)
            {
                throw new DeviceApiException($"读取设备响应正文失败：{exception.Message}", exception);
            }
        }
    }

    private async Task<HttpResponseMessage> SendCoreAsync(HttpRequestMessage request, bool authenticated, CancellationToken cancellationToken)
    {
        if (authenticated && string.IsNullOrWhiteSpace(_adminToken))
        {
            request.Dispose();
            throw new DeviceApiException("请先填写当前配置档案的管理令牌。");
        }

        request.RequestUri = new Uri(new Uri(_endpoint), request.RequestUri!);
        if (authenticated)
        {
            request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", _adminToken);
        }
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeout.CancelAfter(request.Content?.Headers.ContentLength > 1024 * 1024
            ? TimeSpan.FromMinutes(5)
            : TimeSpan.FromSeconds(20));
        try
        {
            var response = await _httpClient.SendAsync(request, HttpCompletionOption.ResponseHeadersRead, timeout.Token).ConfigureAwait(false);
            if (!response.IsSuccessStatusCode)
            {
                try
                {
                    var body = await response.Content.ReadAsStringAsync(cancellationToken).ConfigureAwait(false);
                    var statusCode = response.StatusCode;
                    var server = response.Headers.Server.ToString();
                    throw new DeviceApiException($"请求 {request.RequestUri.PathAndQuery} 返回 HTTP {(int)statusCode}：{ExtractError(body)}{(string.IsNullOrWhiteSpace(server) ? string.Empty : $" Server={server}")}");
                }
                finally
                {
                    response.Dispose();
                }
            }
            return response;
        }
        catch (OperationCanceledException exception) when (!cancellationToken.IsCancellationRequested)
        {
            throw new DeviceApiException("连接设备超时，请检查 HTTP 地址、网络和设备电源状态。", exception);
        }
        catch (HttpRequestException exception)
        {
            throw new DeviceApiException($"无法连接设备：{exception.Message}", exception);
        }
    }

    public static Uri NormalizeEndpoint(string endpoint)
    {
        if (!Uri.TryCreate(endpoint.Trim(), UriKind.Absolute, out var uri))
        {
            throw new ArgumentException("设备 HTTP 地址应类似 http://192.168.3.19/。");
        }
        if (uri.Scheme == "udp")
        {
            uri = new UriBuilder(uri) { Scheme = "http", Port = 80, Path = "/", Query = string.Empty, Fragment = string.Empty }.Uri;
        }
        if ((uri.Scheme != Uri.UriSchemeHttp && uri.Scheme != Uri.UriSchemeHttps) ||
            string.IsNullOrEmpty(uri.Host) || !string.IsNullOrEmpty(uri.UserInfo))
        {
            throw new ArgumentException("设备地址必须是有效的 HTTP/HTTPS 地址，且不能包含用户信息。");
        }
        return new Uri(uri, "/");
    }

    private static void AddSecret(Dictionary<string, object?> body, string name, string? value, bool clear)
    {
        if (clear)
        {
            body[name] = null;
        }
        else if (!string.IsNullOrWhiteSpace(value))
        {
            body[name] = value.Trim();
        }
    }

    private static JsonDocument ParseJson(string body, string path)
    {
        try
        {
            return JsonDocument.Parse(body);
        }
        catch (JsonException exception)
        {
            throw new DeviceApiException($"接口 {path} 返回了非 JSON 内容：{ExtractError(body)}", exception);
        }
    }

    private static string ExtractError(string body)
    {
        var trimmed = body.TrimStart();
        if (trimmed.StartsWith("<!DOCTYPE", StringComparison.OrdinalIgnoreCase) ||
            trimmed.StartsWith("<html", StringComparison.OrdinalIgnoreCase))
        {
            return "服务器返回 HTML 错误页（可能是 IIS 或代理，而不是 ESP32），请核对设备地址和代理设置。";
        }
        try
        {
            using var json = JsonDocument.Parse(body);
            return ReadError(json.RootElement);
        }
        catch (JsonException)
        {
            return body.ReplaceLineEndings(" ")[..Math.Min(body.Length, 240)];
        }
    }

    private static string ReadError(JsonElement root) =>
        root.TryGetProperty("error", out var error) ? error.GetString() ?? "设备拒绝了请求。" : "设备拒绝了请求。";

    private static string DecodeTextPreview(byte[] bytes)
    {
        var count = Math.Min(bytes.Length, 4096);
        var start = count >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF ? 3 : 0;
        return Encoding.UTF8.GetString(bytes, start, count - start);
    }

    public void Dispose() => _httpClient.Dispose();
}

public sealed class DeviceApiException : Exception
{
    public DeviceApiException(string message, Exception? innerException = null) : base(message, innerException) { }
}

internal sealed class ProgressByteArrayContent : ByteArrayContent
{
    private readonly byte[] _content;
    private readonly IProgress<double>? _progress;

    public ProgressByteArrayContent(byte[] content, string mediaType, IProgress<double>? progress) : base(content)
    {
        _content = content;
        _progress = progress;
        Headers.ContentType = new MediaTypeHeaderValue(mediaType);
    }

    protected override async Task SerializeToStreamAsync(Stream stream, TransportContext? context)
    {
        const int bufferSize = 64 * 1024;
        var written = 0;
        while (written < _content.Length)
        {
            var count = Math.Min(bufferSize, _content.Length - written);
            await stream.WriteAsync(_content.AsMemory(written, count)).ConfigureAwait(false);
            written += count;
            _progress?.Report(written * 100d / _content.Length);
        }
    }

    protected override bool TryComputeLength(out long length)
    {
        length = _content.Length;
        return true;
    }
}
