using System.Net.Http;
using System.Net.Http.Headers;
using System.Text.Json;

namespace Esp32AssistantManager.Services;

public sealed class DeepSeekAsrService : IDisposable
{
    public const string DefaultEndpoint = "https://api.deepseek.com/v1/tools/asr";

    private readonly HttpClient _httpClient;
    private readonly bool _ownsHttpClient;
    private readonly string _endpoint;

    public DeepSeekAsrService(HttpClient? httpClient = null, string? endpoint = null)
    {
        _ownsHttpClient = httpClient is null;
        _httpClient = httpClient ?? new HttpClient { Timeout = TimeSpan.FromSeconds(30) };
        var configured = endpoint ?? Environment.GetEnvironmentVariable("DEEPSEEK_ASR_ENDPOINT");
        _endpoint = string.IsNullOrWhiteSpace(configured) ? DefaultEndpoint : configured.Trim();
    }

    public async Task<string> RecognizeAsync(string apiKey, byte[] wav, CancellationToken cancellationToken)
    {
        if (string.IsNullOrWhiteSpace(apiKey))
        {
            throw new InvalidOperationException("请先在“本机与连接设置”中填写 DeepSeek API Key，或切换为本地 Whisper 识别。");
        }
        if (wav is null || wav.Length <= 44)
        {
            return string.Empty;
        }
        if (!Uri.TryCreate(_endpoint, UriKind.Absolute, out var uri) || uri.Scheme != Uri.UriSchemeHttps)
        {
            throw new InvalidOperationException($"DeepSeek ASR 接口地址必须是 HTTPS：{_endpoint}");
        }

        using var form = new MultipartFormDataContent();
        using var audioContent = new ByteArrayContent(wav);
        audioContent.Headers.ContentType = new MediaTypeHeaderValue("audio/wav");
        form.Add(audioContent, "file", "speech.wav");

        using var request = new HttpRequestMessage(HttpMethod.Post, uri) { Content = form };
        request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", apiKey.Trim());

        using var response = await _httpClient.SendAsync(request, cancellationToken).ConfigureAwait(false);
        var body = await response.Content.ReadAsStringAsync(cancellationToken).ConfigureAwait(false);
        if (!response.IsSuccessStatusCode)
        {
            var snippet = body.Length > 240 ? body[..240] : body;
            throw new InvalidOperationException($"DeepSeek ASR 返回 HTTP {(int)response.StatusCode}：{snippet}");
        }

        using var json = ParseResponse(body);
        if (!json.RootElement.TryGetProperty("text", out var textElement) || textElement.ValueKind != JsonValueKind.String)
        {
            throw new InvalidOperationException("DeepSeek ASR 响应缺少 text 字段。");
        }

        return textElement.GetString()?.Trim() ?? string.Empty;
    }

    private static JsonDocument ParseResponse(string body)
    {
        try
        {
            return JsonDocument.Parse(body);
        }
        catch (JsonException exception)
        {
            var preview = body.Length > 160 ? body[..160] : body;
            throw new InvalidOperationException($"DeepSeek ASR 未返回有效 JSON：{preview}", exception);
        }
    }

    public void Dispose()
    {
        if (_ownsHttpClient)
        {
            _httpClient.Dispose();
        }
    }
}
