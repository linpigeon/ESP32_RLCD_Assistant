using System.Globalization;
using System.Net.Http;
using System.Net.Http.Headers;
using System.Text.Json;
using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.Services;

public sealed class ProviderQuotaService : IDisposable
{
    private readonly HttpClient _httpClient = new() { Timeout = TimeSpan.FromSeconds(12) };

    public async Task<ProviderQuotaResult> FetchKimiAsync(string endpoint, string apiKey, CancellationToken cancellationToken = default)
    {
        using var response = await SendAsync(endpoint, apiKey, cancellationToken).ConfigureAwait(false);
        using var json = await ReadJsonAsync(response, cancellationToken).ConfigureAwait(false);
        if (!json.RootElement.TryGetProperty("usages", out var usages) || usages.ValueKind != JsonValueKind.Object)
        {
            throw new QuotaServiceException("Kimi Code 额度响应缺少 usages 对象，请确认使用 /coding/v1/usages 和 Code API Key。");
        }

        var monthly = ReadUsageWindow(usages, "limit_month_total", "月度总额度");
        var fiveHour = ReadUsageWindow(usages, "limit_5h", "5 小时限额");
        return new ProviderQuotaResult((1 - monthly.UsedRatio) * 100, "%")
        {
            MonthlyUsedRatio = monthly.UsedRatio,
            FiveHourUsedRatio = fiveHour.UsedRatio,
            MonthlyResetTime = monthly.ResetTime,
            FiveHourResetTime = fiveHour.ResetTime
        };
    }

    private static (double UsedRatio, DateTimeOffset? ResetTime) ReadUsageWindow(
        JsonElement usages, string propertyName, string displayName)
    {
        if (!usages.TryGetProperty(propertyName, out var window) || window.ValueKind != JsonValueKind.Object)
        {
            throw new QuotaServiceException($"Kimi Code 额度响应缺少 {propertyName}（{displayName}）。");
        }

        var usedRatio = ReadNumber(window, "used_ratio", displayName);
        if (usedRatio > 1)
        {
            throw new QuotaServiceException($"{displayName} used_ratio 大于 1，无法解析。");
        }
        DateTimeOffset? resetTime = null;
        if (window.TryGetProperty("reset_time", out var reset) && reset.ValueKind == JsonValueKind.String &&
            DateTimeOffset.TryParse(reset.GetString(), out var parsed))
        {
            resetTime = parsed;
        }
        return (usedRatio, resetTime);
    }

    public async Task<ProviderQuotaResult> FetchDeepSeekAsync(string endpoint, string apiKey, CancellationToken cancellationToken = default)
    {
        using var response = await SendAsync(endpoint, apiKey, cancellationToken).ConfigureAwait(false);
        using var json = await ReadJsonAsync(response, cancellationToken).ConfigureAwait(false);
        if (!json.RootElement.TryGetProperty("balance_infos", out var balances) || balances.ValueKind != JsonValueKind.Array)
        {
            throw new QuotaServiceException("DeepSeek 余额响应缺少 balance_infos 数组。");
        }

        var entries = balances.EnumerateArray().Where(item => item.ValueKind == JsonValueKind.Object).ToArray();
        if (entries.Length == 0)
        {
            throw new QuotaServiceException("DeepSeek 账户暂无余额信息。");
        }

        var selected = entries.FirstOrDefault(item =>
            item.TryGetProperty("currency", out var currency) && currency.GetString() == "CNY");
        if (selected.ValueKind == JsonValueKind.Undefined)
        {
            selected = entries[0];
        }
        var unit = selected.TryGetProperty("currency", out var unitElement) ? unitElement.GetString() ?? "CNY" : "CNY";
        var remaining = ReadNumber(selected, "total_balance", "DeepSeek 可用余额");
        return new ProviderQuotaResult(remaining, unit);
    }

    private async Task<HttpResponseMessage> SendAsync(string endpoint, string apiKey, CancellationToken cancellationToken)
    {
        if (!Uri.TryCreate(endpoint.Trim(), UriKind.Absolute, out var uri) ||
            uri.Scheme != Uri.UriSchemeHttps || !string.IsNullOrEmpty(uri.UserInfo))
        {
            throw new ArgumentException("余额 API 地址必须是有效的 HTTPS URL，不能在明文连接中发送密钥。");
        }

        if (string.IsNullOrWhiteSpace(apiKey))
        {
            throw new ArgumentException("请在设置中填写供应商 API 密钥。");
        }

        using var request = new HttpRequestMessage(HttpMethod.Get, uri);
        request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", apiKey.Trim());
        try
        {
            var response = await _httpClient.SendAsync(request, cancellationToken).ConfigureAwait(false);
            if (!response.IsSuccessStatusCode)
            {
                try
                {
                    var body = await response.Content.ReadAsStringAsync(cancellationToken).ConfigureAwait(false);
                    var detail = body.ReplaceLineEndings(" ").Trim();
                    throw new QuotaServiceException($"余额 API 返回 HTTP {(int)response.StatusCode}：{detail[..Math.Min(detail.Length, 180)]}");
                }
                finally
                {
                    response.Dispose();
                }
            }

            return response;
        }
        catch (HttpRequestException exception)
        {
            throw new QuotaServiceException($"无法连接余额 API：{exception.Message}", exception);
        }
        catch (TaskCanceledException exception) when (!cancellationToken.IsCancellationRequested)
        {
            throw new QuotaServiceException("余额 API 查询超时，请检查网络连接。", exception);
        }
    }

    private static async Task<JsonDocument> ReadJsonAsync(HttpResponseMessage response, CancellationToken cancellationToken)
    {
        await using var stream = await response.Content.ReadAsStreamAsync(cancellationToken).ConfigureAwait(false);
        try
        {
            return await JsonDocument.ParseAsync(stream, cancellationToken: cancellationToken).ConfigureAwait(false);
        }
        catch (JsonException exception)
        {
            throw new QuotaServiceException("余额 API 返回了无效 JSON。", exception);
        }
    }

    private static double ReadNumber(JsonElement element, string propertyName, string displayName)
    {
        if (!element.TryGetProperty(propertyName, out var value))
        {
            throw new QuotaServiceException($"余额响应缺少 {propertyName} 字段。");
        }

        double number;
        if (value.ValueKind == JsonValueKind.Number)
        {
            number = value.GetDouble();
        }
        else if (value.ValueKind == JsonValueKind.String &&
                 double.TryParse(value.GetString(), NumberStyles.Float, CultureInfo.InvariantCulture, out var parsed))
        {
            number = parsed;
        }
        else
        {
            throw new QuotaServiceException($"{displayName}不是有效数字。");
        }

        if (!double.IsFinite(number) || number < 0)
        {
            throw new QuotaServiceException($"{displayName}必须是非负有限数字。");
        }

        return number;
    }

    public void Dispose() => _httpClient.Dispose();
}

public sealed class QuotaServiceException : Exception
{
    public QuotaServiceException(string message, Exception? innerException = null)
        : base(message, innerException)
    {
    }
}
