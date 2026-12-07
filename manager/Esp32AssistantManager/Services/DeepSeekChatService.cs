using System.Net.Http;
using System.Net.Http.Headers;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace Esp32AssistantManager.Services;

public sealed record DeepSeekChatOptions(
    string Model = DeepSeekChatService.DefaultModel,
    bool EnableWebSearch = true,
    bool EnableThinking = false,
    string? LiveContext = null);

public sealed partial class DeepSeekChatService : IDisposable
{
    public const string DefaultEndpoint = "https://api.deepseek.com/chat/completions";
    public const string DefaultModel = "deepseek-flash";

    private readonly HttpClient _httpClient;
    private readonly bool _ownsHttpClient;
    private readonly string _endpoint;
    private readonly string _defaultModel;
    private readonly List<(string Role, string Content)> _history = new();

    public DeepSeekChatService(HttpClient? httpClient = null, string? endpoint = null, string? model = null)
    {
        _ownsHttpClient = httpClient is null;
        _httpClient = httpClient ?? new HttpClient { Timeout = TimeSpan.FromSeconds(90) };
        var configuredEndpoint = endpoint ?? Environment.GetEnvironmentVariable("DEEPSEEK_CHAT_ENDPOINT");
        _endpoint = string.IsNullOrWhiteSpace(configuredEndpoint) ? DefaultEndpoint : configuredEndpoint.Trim();
        var configuredModel = model ?? Environment.GetEnvironmentVariable("DEEPSEEK_CHAT_MODEL");
        _defaultModel = string.IsNullOrWhiteSpace(configuredModel) ? DefaultModel : configuredModel.Trim();
    }

    public Task<string> ChatAsync(string apiKey, string userText, CancellationToken cancellationToken)
        => ChatAsync(apiKey, userText, new DeepSeekChatOptions(_defaultModel), cancellationToken);

    public async Task<string> ChatAsync(
        string apiKey,
        string userText,
        DeepSeekChatOptions options,
        CancellationToken cancellationToken)
    {
        if (string.IsNullOrWhiteSpace(apiKey))
        {
            throw new InvalidOperationException("请先在“本机与连接设置”中填写 DeepSeek API Key。");
        }
        if (string.IsNullOrWhiteSpace(userText))
        {
            throw new ArgumentException("没有识别到有效语音内容。");
        }
        if (!Uri.TryCreate(_endpoint, UriKind.Absolute, out var uri) || uri.Scheme != Uri.UriSchemeHttps)
        {
            throw new InvalidOperationException($"DeepSeek 对话接口地址必须是 HTTPS：{_endpoint}");
        }

        var model = string.IsNullOrWhiteSpace(options.Model) ? _defaultModel : options.Model.Trim();
        var userMessage = userText.Trim();
        var systemPrompt = BuildSystemPrompt(options.LiveContext);
        var messages = new List<object>
        {
            new { role = "system", content = systemPrompt }
        };
        messages.AddRange(_history.TakeLast(12).Select(item => new { role = item.Role, content = item.Content }));
        messages.Add(new { role = "user", content = userMessage });

        var (statusCode, body) = await SendChatRequestAsync(
            uri,
            apiKey.Trim(),
            BuildPayload(model, messages, options.EnableWebSearch, options.EnableThinking),
            cancellationToken).ConfigureAwait(false);

        // 部分模型或兼容端点可能不支持内置工具或 thinking 字段，返回 400 时自动降级为纯对话请求
        if (statusCode == System.Net.HttpStatusCode.BadRequest && (options.EnableWebSearch || options.EnableThinking))
        {
            (statusCode, body) = await SendChatRequestAsync(
                uri,
                apiKey.Trim(),
                BuildPayload(model, messages, enableWebSearch: false, enableThinking: false),
                cancellationToken).ConfigureAwait(false);
        }

        if ((int)statusCode < 200 || (int)statusCode >= 300)
        {
            var snippet = body.Length > 240 ? body[..240] : body;
            throw new InvalidOperationException($"DeepSeek 对话接口返回 HTTP {(int)statusCode}：{snippet}");
        }

        using var json = ParseResponse(body);
        if (!json.RootElement.TryGetProperty("choices", out var choices) || choices.GetArrayLength() == 0)
        {
            throw new InvalidOperationException("DeepSeek 对话响应缺少 choices。");
        }
        var message = choices[0].GetProperty("message");
        var answer = message.TryGetProperty("content", out var content) && content.ValueKind == JsonValueKind.String
            ? content.GetString()
            : null;
        if (string.IsNullOrWhiteSpace(answer))
        {
            throw new InvalidOperationException("DeepSeek 返回了空回答。");
        }

        var cleaned = SanitizeForSpeech(answer);
        _history.Add(("user", userMessage));
        _history.Add(("assistant", cleaned));
        if (_history.Count > 24)
        {
            _history.RemoveRange(0, _history.Count - 24);
        }
        return cleaned;
    }

    public static string SanitizeForSpeech(string text)
    {
        if (string.IsNullOrWhiteSpace(text))
        {
            return string.Empty;
        }

        var result = CitationPattern().Replace(text, string.Empty);
        result = MarkdownLinkPattern().Replace(result, "$1");
        result = result.Replace("**", string.Empty)
                       .Replace("__", string.Empty)
                       .Replace("```", string.Empty)
                       .Replace("`", string.Empty);
        result = MultiWhitespacePattern().Replace(result, " ");
        return result.Trim();
    }

    private static string BuildSystemPrompt(string? liveContext)
    {
        var sb = new StringBuilder();
        sb.Append("你是 ESP32 桌面助手的语音交互模块，已接入联网搜索与本机/设备实时状态。");
        sb.Append("请用自然、简洁的中文口语回答，默认不超过三句话；不要输出 Markdown 符号、引用角标、表情符号或内部推理过程。");
        sb.Append("当用户询问实时天气、新闻、百科或最新信息时，请主动使用联网搜索并结合本地上下文直接给出准确答案。");
        if (!string.IsNullOrWhiteSpace(liveContext))
        {
            sb.Append("\n\n【当前本机与设备实时上下文】\n");
            sb.Append(liveContext.Trim());
        }
        return sb.ToString();
    }

    private static Dictionary<string, object> BuildPayload(
        string model,
        List<object> messages,
        bool enableWebSearch,
        bool enableThinking)
    {
        var payload = new Dictionary<string, object>
        {
            ["model"] = model,
            ["messages"] = messages,
            ["stream"] = false
        };

        if (enableWebSearch)
        {
            payload["tools"] = new object[]
            {
                new Dictionary<string, string> { ["type"] = "deepseek_web_search" },
                new Dictionary<string, string> { ["type"] = "deepseek_read_url" }
            };
        }

        if (enableThinking || enableWebSearch)
        {
            payload["thinking"] = new Dictionary<string, string>
            {
                ["type"] = enableThinking ? "enabled" : "disabled"
            };
        }

        return payload;
    }

    private async Task<(System.Net.HttpStatusCode StatusCode, string Body)> SendChatRequestAsync(
        Uri uri,
        string apiKey,
        Dictionary<string, object> payload,
        CancellationToken cancellationToken)
    {
        using var request = new HttpRequestMessage(HttpMethod.Post, uri);
        request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", apiKey);
        request.Content = new StringContent(JsonSerializer.Serialize(payload), Encoding.UTF8, "application/json");
        using var response = await _httpClient.SendAsync(request, cancellationToken).ConfigureAwait(false);
        var body = await response.Content.ReadAsStringAsync(cancellationToken).ConfigureAwait(false);
        return (response.StatusCode, body);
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
            throw new InvalidOperationException($"DeepSeek 对话接口未返回有效 JSON：{preview}", exception);
        }
    }

    [GeneratedRegex(@"\s*\[\d+(?:\s*[-,，]\s*\d+)*\]|\s*\[citation:\d+\]", RegexOptions.IgnoreCase)]
    private static partial Regex CitationPattern();

    [GeneratedRegex(@"\[([^\]]+)\]\([^\)]+\)")]
    private static partial Regex MarkdownLinkPattern();

    [GeneratedRegex(@"[ \t\r\n]+")]
    private static partial Regex MultiWhitespacePattern();

    public void ClearHistory()
    {
        _history.Clear();
    }

    public void Dispose()
    {
        if (_ownsHttpClient)
        {
            _httpClient.Dispose();
        }
    }
}
