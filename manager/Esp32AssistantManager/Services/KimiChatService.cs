using System.Net.Http;
using System.Net.Http.Headers;
using System.Text;
using System.Text.Json;

namespace Esp32AssistantManager.Services;

public sealed class KimiChatService : IDisposable
{
    private readonly HttpClient _httpClient = new() { Timeout = TimeSpan.FromSeconds(60) };
    private readonly List<(string Role, string Content)> _history = new();

    public async Task<string> ChatAsync(string apiKey, string userText, CancellationToken cancellationToken)
    {
        if (string.IsNullOrWhiteSpace(apiKey))
        {
            throw new InvalidOperationException("请先设置 KIMI_API_KEY，使用 Kimi Code Console 创建的 Code API Key。");
        }
        if (string.IsNullOrWhiteSpace(userText))
        {
            throw new ArgumentException("没有识别到有效语音内容。");
        }

        var userMessage = userText.Trim();
        var messages = new List<object>
        {
            new { role = "system", content = "你是 ESP32 桌面助手的语音交互模块。请用自然、简洁的中文回答，默认不超过三句话；不要输出 Markdown、表情符号或内部推理过程。" }
        };
        messages.AddRange(_history.TakeLast(12).Select(item => new { role = item.Role, content = item.Content }));
        messages.Add(new { role = "user", content = userMessage });
        var payload = new
        {
            model = "k3.1-pro",
            messages,
            stream = false
        };

        using var request = new HttpRequestMessage(HttpMethod.Post, "https://api.kimi.com/coding/v1/chat/completions");
        request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", apiKey.Trim());
        request.Content = new StringContent(JsonSerializer.Serialize(payload), Encoding.UTF8, "application/json");
        using var response = await _httpClient.SendAsync(request, cancellationToken).ConfigureAwait(false);
        var body = await response.Content.ReadAsStringAsync(cancellationToken).ConfigureAwait(false);
        if (!response.IsSuccessStatusCode)
        {
            throw new InvalidOperationException($"Kimi Code 对话接口返回 HTTP {(int)response.StatusCode}：{body[..Math.Min(body.Length, 240)]}");
        }

        using var json = ParseResponse(body);
        if (!json.RootElement.TryGetProperty("choices", out var choices) || choices.GetArrayLength() == 0)
        {
            throw new InvalidOperationException("Kimi Code 对话响应缺少 choices。");
        }
        var message = choices[0].GetProperty("message");
        var content = message.GetProperty("content");
        var answer = content.ValueKind == JsonValueKind.String ? content.GetString() : null;
        if (string.IsNullOrWhiteSpace(answer))
        {
            throw new InvalidOperationException("Kimi Code 返回了空回答。");
        }

        answer = answer.Trim();
        _history.Add(("user", userMessage));
        _history.Add(("assistant", answer));
        if (_history.Count > 24)
        {
            _history.RemoveRange(0, _history.Count - 24);
        }
        return answer;
    }

    private static JsonDocument ParseResponse(string body)
    {
        try
        {
            return JsonDocument.Parse(body);
        }
        catch (JsonException exception)
        {
            var preview = body[..Math.Min(body.Length, 160)];
            throw new InvalidOperationException($"Kimi Code 对话接口未返回有效 JSON：{preview}", exception);
        }
    }

    public void Dispose() => _httpClient.Dispose();
}
