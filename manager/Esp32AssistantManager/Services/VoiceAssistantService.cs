using System.IO;

namespace Esp32AssistantManager.Services;

public sealed class VoiceAssistantService : IAsyncDisposable
{
    public const string ProviderDeepSeek = "deepseek";
    public const string ProviderWhisper = "whisper";
    public static readonly TimeSpan WakeWindow = TimeSpan.FromSeconds(10);
    public static readonly TimeSpan ContinuousWindow = TimeSpan.FromSeconds(15);

    private static readonly string[] WakeWords =
    [
        "你好牢大", "牢大", "老大", "老达", "劳大", "捞大", "脑大"
    ];

    private static readonly HashSet<string> ExitPhrases = new(StringComparer.Ordinal)
    {
        "再见", "拜拜", "拜", "退下", "退下吧", "结束对话", "退出对话", "退出",
        "不用了", "没事了", "休息吧", "好了谢谢", "谢谢再见", "先这样", "先这样吧"
    };

    private readonly DeepSeekChatService _chatService = new();
    private readonly WhisperCommandService _whisper = new();
    private readonly DeepSeekAsrService _deepSeekAsr = new();
    private readonly VoiceTtsService _tts = new();
    private readonly SemaphoreSlim _turnLock = new(1, 1);
    private readonly SemaphoreSlim _lifecycleLock = new(1, 1);
    private Esp32AudioService _audio = new();
    private CancellationTokenSource? _sessionCancellation;
    private CancellationTokenSource? _activeTurnCancellation;
    private CancellationTokenSource? _idleTimeoutCancellation;
    private string _deepSeekApiKey = string.Empty;
    private string _asrProvider = ProviderDeepSeek;
    private string _chatModel = DeepSeekChatService.DefaultModel;
    private string _ttsVoicePreset = VoiceTtsService.PresetXiaoxiao;
    private bool _enableWebSearch = true;
    private bool _enableThinking;
    private bool _continuousConversation = true;
    private Func<CancellationToken, Task<string>>? _liveContextProvider;
    private DateTimeOffset _awakeUntil = DateTimeOffset.MinValue;
    private bool _active;
    private bool _disposed;

    public event EventHandler<VoiceStateChangedEventArgs>? StateChanged;
    public event EventHandler<string>? DiagnosticLogged;
    public bool IsRunning => _active;

    public static string LastUtterancePath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "Esp32AssistantManager",
        "last_utterance.wav");

    public void SetLiveContextProvider(Func<CancellationToken, Task<string>>? provider)
    {
        _liveContextProvider = provider;
    }

    public void ClearConversationHistory()
    {
        _chatService.ClearHistory();
    }

    public void UpdateAsrSettings(
        string deepSeekApiKey,
        string asrProvider,
        string? chatModel = null,
        bool? enableWebSearch = null,
        bool? enableThinking = null,
        bool? continuousConversation = null,
        string? ttsVoicePreset = null)
    {
        _deepSeekApiKey = deepSeekApiKey ?? string.Empty;
        _asrProvider = NormalizeProvider(asrProvider);
        if (!string.IsNullOrWhiteSpace(chatModel))
        {
            _chatModel = chatModel.Trim();
        }
        if (enableWebSearch.HasValue)
        {
            _enableWebSearch = enableWebSearch.Value;
        }
        if (enableThinking.HasValue)
        {
            _enableThinking = enableThinking.Value;
        }
        if (continuousConversation.HasValue)
        {
            _continuousConversation = continuousConversation.Value;
            if (!_continuousConversation)
            {
                CancelIdleTimeout();
            }
        }
        if (!string.IsNullOrWhiteSpace(ttsVoicePreset))
        {
            _ttsVoicePreset = VoiceTtsService.NormalizePreset(ttsVoicePreset);
        }
    }

    public Task StartAsync(string deviceEndpoint, string deepSeekApiKey, string adminToken, CancellationToken cancellationToken = default)
        => StartAsync(deviceEndpoint, deepSeekApiKey, ProviderDeepSeek, adminToken, cancellationToken);

    public async Task StartAsync(
        string deviceEndpoint,
        string deepSeekApiKey,
        string asrProvider,
        string adminToken,
        CancellationToken cancellationToken = default)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        await _lifecycleLock.WaitAsync(cancellationToken).ConfigureAwait(false);
        try
        {
            if (_active)
            {
                return;
            }

            if (string.IsNullOrWhiteSpace(deepSeekApiKey))
            {
                throw new InvalidOperationException("请先在“本机与连接设置”填写 DeepSeek API Key，语音对话和 DeepSeek ASR 均使用该密钥。");
            }

            var normalizedProvider = NormalizeProvider(asrProvider);
            await StopAudioResourcesAsync().ConfigureAwait(false);
            _sessionCancellation = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
            _deepSeekApiKey = deepSeekApiKey;
            _asrProvider = normalizedProvider;
            _awakeUntil = DateTimeOffset.MinValue;
            CancelIdleTimeout();
            _audio = new Esp32AudioService();
            _audio.UtteranceDetected += OnUtteranceDetected;
            _audio.ReceiveFailed += OnAudioReceiveFailed;
            _audio.BoardWakeDetected += OnBoardWakeDetected;
            _audio.BargeInDetected += OnBargeInDetected;
            try
            {
                var providerLabel = normalizedProvider == ProviderDeepSeek ? "DeepSeek ASR" : "本地 Whisper";
                Publish("listening", $"正在连接 ESP32 板载麦克风（{providerLabel}）…");
                await _audio.StartAsync(deviceEndpoint, adminToken, _sessionCancellation.Token).ConfigureAwait(false);
                _active = true;
                Publish("listening", $"板载麦克风已就绪（{providerLabel}），请说“牢大”");
                var sessionToken = _sessionCancellation.Token;
                _ = Task.Run(async () =>
                {
                    try { await _tts.GetWakeManPcmAsync(sessionToken).ConfigureAwait(false); } catch { }
                }, CancellationToken.None);
            }
            catch
            {
                await StopAudioResourcesAsync().ConfigureAwait(false);
                throw;
            }
        }
        finally
        {
            _lifecycleLock.Release();
        }
    }

    public async Task StopAsync(bool publishState = true)
    {
        await _lifecycleLock.WaitAsync().ConfigureAwait(false);
        try
        {
            _active = false;
            _awakeUntil = DateTimeOffset.MinValue;
            CancelIdleTimeout();
            if (_sessionCancellation is not null)
            {
                await _sessionCancellation.CancelAsync().ConfigureAwait(false);
            }
            await _turnLock.WaitAsync().ConfigureAwait(false);
            try
            {
                await StopAudioResourcesAsync().ConfigureAwait(false);
            }
            finally
            {
                _turnLock.Release();
            }

            if (publishState && !_disposed)
            {
                Publish("idle", "语音交互已停止");
            }
        }
        finally
        {
            _lifecycleLock.Release();
        }
    }

    private async void OnAudioReceiveFailed(object? sender, string message)
    {
        await _lifecycleLock.WaitAsync().ConfigureAwait(false);
        try
        {
            if (!_active)
            {
                return;
            }

            _active = false;
            _awakeUntil = DateTimeOffset.MinValue;
            CancelIdleTimeout();
            if (_sessionCancellation is not null)
            {
                await _sessionCancellation.CancelAsync().ConfigureAwait(false);
            }
            await _turnLock.WaitAsync().ConfigureAwait(false);
            try
            {
                await StopAudioResourcesAsync().ConfigureAwait(false);
            }
            finally
            {
                _turnLock.Release();
            }
            Publish("error", message);
        }
        catch (Exception exception)
        {
            Publish("error", $"音频接收清理失败：{exception.Message}");
        }
        finally
        {
            _lifecycleLock.Release();
        }
    }

    private async void OnUtteranceDetected(object? sender, BoardUtteranceEventArgs args)
    {
        if (!_active || !await _turnLock.WaitAsync(0).ConfigureAwait(false))
        {
            return;
        }

        var sessionToken = _sessionCancellation?.Token ?? CancellationToken.None;
        using var turnCts = CancellationTokenSource.CreateLinkedTokenSource(sessionToken);
        var previousTurnCts = Interlocked.Exchange(ref _activeTurnCancellation, turnCts);
        var cancellationToken = turnCts.Token;
        try
        {
            _audio.SpeechEnabled = false;
            CancelIdleTimeout();
            SaveLastUtteranceForDiagnostics(args.Wav);
            if (args.Stats is { } stats)
            {
                LogDiagnostic(
                    $"收到板载语音 {stats.DurationSeconds:F2}s（原始 RMS {stats.RawRms:F4}，峰值 {stats.RawPeak:F3}，底噪 {stats.NoiseFloor:F4}，增益 ×{stats.AppliedGain:F1}）");
            }

            var provider = _asrProvider;
            var providerLabel = provider == ProviderDeepSeek ? "DeepSeek ASR" : "本地 Whisper";
            Publish("listening", $"正在识别板载语音（{providerLabel}）…");

            var text = provider == ProviderDeepSeek
                ? await _deepSeekAsr.RecognizeAsync(_deepSeekApiKey, args.Wav, cancellationToken).ConfigureAwait(false)
                : await _whisper.RecognizeAsync(args.Wav, cancellationToken).ConfigureAwait(false);

            if (!_active)
            {
                return;
            }

            var now = DateTimeOffset.UtcNow;
            if (string.IsNullOrWhiteSpace(text))
            {
                if (now <= _awakeUntil)
                {
                    var remaining = _awakeUntil - now;
                    Publish("listening", "未识别到有效人声，请继续说出指令");
                    ScheduleIdleTimeout(remaining, sessionToken);
                }
                else
                {
                    Publish("listening", "未识别到有效人声，请重试");
                }
                return;
            }

            var resolution = ResolveWakeCommand(text, now);
            switch (resolution.Kind)
            {
                case WakeResolutionKind.NoWake:
                    Publish("listening", $"未识别到唤醒词：{text}");
                    return;
                case WakeResolutionKind.WakeOnly:
                    await HandleWakeOnlyAsync(cancellationToken, sessionToken).ConfigureAwait(false);
                    return;
                case WakeResolutionKind.ExitConversation:
                    await HandleExitConversationAsync(cancellationToken).ConfigureAwait(false);
                    return;
                case WakeResolutionKind.Command:
                    await ProcessCommandAsync(resolution.Command, resolution.TriggeredByWakeWord, cancellationToken, sessionToken).ConfigureAwait(false);
                    return;
            }
        }
        catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested || sessionToken.IsCancellationRequested)
        {
        }
        catch (Exception exception)
        {
            if (_active)
            {
                Publish("error", exception.Message);
            }
        }
        finally
        {
            Interlocked.CompareExchange(ref _activeTurnCancellation, null, turnCts);
            _ = previousTurnCts;
            if (_active)
            {
                _audio.SpeechEnabled = true;
            }
            _turnLock.Release();
        }
    }

    private TimeSpan CurrentWakeWindow => _continuousConversation ? ContinuousWindow : WakeWindow;

    public WakeResolution ResolveWakeCommand(string text, DateTimeOffset now)
    {
        var trimmed = (text ?? string.Empty).Trim();
        if (string.IsNullOrEmpty(trimmed))
        {
            return new WakeResolution(WakeResolutionKind.NoWake, string.Empty, false);
        }

        var extracted = ExtractCommand(trimmed);
        if (extracted is not null)
        {
            if (string.IsNullOrWhiteSpace(extracted))
            {
                _awakeUntil = now + CurrentWakeWindow;
                return new WakeResolution(WakeResolutionKind.WakeOnly, string.Empty, true);
            }

            if (IsExitPhrase(extracted))
            {
                _awakeUntil = DateTimeOffset.MinValue;
                return new WakeResolution(WakeResolutionKind.ExitConversation, string.Empty, true);
            }

            _awakeUntil = DateTimeOffset.MinValue;
            return new WakeResolution(WakeResolutionKind.Command, extracted, true);
        }

        if (now <= _awakeUntil)
        {
            if (IsExitPhrase(trimmed))
            {
                _awakeUntil = DateTimeOffset.MinValue;
                return new WakeResolution(WakeResolutionKind.ExitConversation, string.Empty, false);
            }

            _awakeUntil = DateTimeOffset.MinValue;
            return new WakeResolution(WakeResolutionKind.Command, trimmed, false);
        }

        return new WakeResolution(WakeResolutionKind.NoWake, string.Empty, false);
    }

    public static bool IsExitPhrase(string text)
    {
        var compact = new string(text.Where(char.IsLetterOrDigit).ToArray());
        return compact.Length > 0 && ExitPhrases.Contains(compact);
    }

    public static string? ExtractCommand(string text)
    {
        if (string.IsNullOrWhiteSpace(text))
        {
            return null;
        }

        var compactChars = new List<char>(text.Length);
        var originalIndices = new List<int>(text.Length);
        for (var i = 0; i < text.Length; i++)
        {
            if (char.IsLetterOrDigit(text[i]))
            {
                compactChars.Add(text[i]);
                originalIndices.Add(i);
            }
        }

        var compact = new string(compactChars.ToArray());
        var wake = WakeWords.FirstOrDefault(compact.Contains);
        if (wake is null)
        {
            return null;
        }

        var compactStart = compact.IndexOf(wake, StringComparison.Ordinal);
        var compactEnd = compactStart + wake.Length - 1;
        var originalAfterWake = originalIndices[compactEnd] + 1;
        if (originalAfterWake >= text.Length)
        {
            return string.Empty;
        }

        return text[originalAfterWake..].Trim().TrimStart('，', ',', '。', '.', '、', '！', '!', '？', '?', '：', ':', ' ');
    }

    public static string NormalizeProvider(string? provider)
        => string.Equals(provider?.Trim(), ProviderWhisper, StringComparison.OrdinalIgnoreCase)
            ? ProviderWhisper
            : ProviderDeepSeek;

    private async Task PlayWakeAckSoundAsync(CancellationToken cancellationToken)
    {
        if (await _audio.TryPlayLocalWakeAsync(cancellationToken).ConfigureAwait(false))
        {
            LogDiagnostic("已触发板端本地 0 延迟播报 wake_man.wav");
            return;
        }

        var manPcm = await _tts.GetWakeManPcmAsync(cancellationToken).ConfigureAwait(false);
        if (manPcm.Length > 0 && _active)
        {
            await _audio.PlayAsync(manPcm, cancellationToken).ConfigureAwait(false);
        }
    }

    private void OnBoardWakeDetected(object? sender, EventArgs e)
    {
        if (!_active)
        {
            return;
        }

        var sessionToken = _sessionCancellation?.Token ?? CancellationToken.None;
        var window = CurrentWakeWindow;
        _awakeUntil = DateTimeOffset.UtcNow + window;
        var windowSec = (int)window.TotalSeconds;
        LogDiagnostic("收到板端本地唤醒事件（WakeEvent）");
        Publish("listening", _continuousConversation
            ? $"man · 板端唤醒，请说出指令（{windowSec}秒内可持续对话）"
            : $"man · 板端唤醒，{windowSec}秒内请直接说出指令");
        ScheduleIdleTimeout(window, sessionToken);
    }

    private void OnBargeInDetected(object? sender, EventArgs e)
    {
        if (!_active)
        {
            return;
        }

        var turnCts = Volatile.Read(ref _activeTurnCancellation);
        if (turnCts is not null)
        {
            try
            {
                turnCts.Cancel();
            }
            catch (ObjectDisposedException)
            {
            }
        }

        var sessionToken = _sessionCancellation?.Token ?? CancellationToken.None;
        var window = CurrentWakeWindow;
        _awakeUntil = DateTimeOffset.UtcNow + window;
        LogDiagnostic("收到板端播报打断事件（BargeIn）");
        Publish("listening", "已打断播报，请直接说出指令");
        ScheduleIdleTimeout(window, sessionToken);
    }

    private async Task HandleWakeOnlyAsync(CancellationToken cancellationToken, CancellationToken sessionToken)
    {
        Publish("speaking", "man");
        await PlayWakeAckSoundAsync(cancellationToken).ConfigureAwait(false);
        if (!_active || cancellationToken.IsCancellationRequested)
        {
            return;
        }

        var window = CurrentWakeWindow;
        _awakeUntil = DateTimeOffset.UtcNow + window;
        var windowSec = (int)window.TotalSeconds;
        Publish("listening", _continuousConversation
            ? $"man · 请说出指令（{windowSec}秒内可持续对话）"
            : $"man · {windowSec}秒内请直接说出指令");
        ScheduleIdleTimeout(window, sessionToken);
    }

    private async Task HandleExitConversationAsync(CancellationToken cancellationToken)
    {
        _awakeUntil = DateTimeOffset.MinValue;
        CancelIdleTimeout();
        const string goodbye = "好的，有需要再叫我。";
        Publish("speaking", goodbye);
        var pcm = await _tts.SynthesizeAsync(goodbye, _ttsVoicePreset, cancellationToken).ConfigureAwait(false);
        if (pcm.Length > 0 && _active)
        {
            await _audio.PlayAsync(pcm, cancellationToken).ConfigureAwait(false);
        }
        if (_active && !cancellationToken.IsCancellationRequested)
        {
            Publish("listening", "已结束对话，等待下一次“牢大”");
        }
    }

    private async Task ProcessCommandAsync(string text, bool triggeredByWakeWord, CancellationToken cancellationToken, CancellationToken sessionToken)
    {
        string? liveContext = null;
        if (_liveContextProvider is not null)
        {
            try
            {
                liveContext = await _liveContextProvider(cancellationToken).ConfigureAwait(false);
            }
            catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
            {
                throw;
            }
            catch
            {
            }
        }

        var options = new DeepSeekChatOptions(_chatModel, _enableWebSearch, _enableThinking, liveContext);
        var answerTask = _chatService.ChatAsync(_deepSeekApiKey, text, options, cancellationToken);

        if (triggeredByWakeWord)
        {
            Publish("speaking", "man");
            await PlayWakeAckSoundAsync(cancellationToken).ConfigureAwait(false);
            if (!_active || cancellationToken.IsCancellationRequested)
            {
                return;
            }
        }

        Publish("thinking", $"识别：{text}");
        var answer = await answerTask.ConfigureAwait(false);
        if (!_active || cancellationToken.IsCancellationRequested)
        {
            return;
        }

        Publish("speaking", answer);
        var pcm = await _tts.SynthesizeAsync(answer, _ttsVoicePreset, cancellationToken).ConfigureAwait(false);
        if (pcm.Length > 0 && _active)
        {
            await _audio.PlayAsync(pcm, cancellationToken).ConfigureAwait(false);
        }
        if (!_active || cancellationToken.IsCancellationRequested)
        {
            return;
        }

        if (_continuousConversation)
        {
            _awakeUntil = DateTimeOffset.UtcNow + ContinuousWindow;
            Publish("listening", $"持续对话中（{(int)ContinuousWindow.TotalSeconds}秒内可直接追问，说“再见”结束）");
            ScheduleIdleTimeout(ContinuousWindow, sessionToken);
        }
        else
        {
            _awakeUntil = DateTimeOffset.MinValue;
            Publish("listening", "等待下一次“牢大”");
        }
    }

    private void ScheduleIdleTimeout(TimeSpan delay, CancellationToken sessionToken)
    {
        if (delay <= TimeSpan.Zero || !_active)
        {
            CancelIdleTimeout();
            return;
        }

        var cts = CancellationTokenSource.CreateLinkedTokenSource(sessionToken);
        var previous = Interlocked.Exchange(ref _idleTimeoutCancellation, cts);
        if (previous is not null)
        {
            try { previous.Cancel(); } catch (ObjectDisposedException) { }
            previous.Dispose();
        }

        var expectedDeadline = _awakeUntil;
        _ = Task.Run(async () =>
        {
            try
            {
                await Task.Delay(delay, cts.Token).ConfigureAwait(false);
                if (!cts.IsCancellationRequested && _active && _awakeUntil == expectedDeadline)
                {
                    _awakeUntil = DateTimeOffset.MinValue;
                    Publish("listening", "对话已自动休眠，等待下一次“牢大”");
                }
            }
            catch (OperationCanceledException)
            {
            }
            finally
            {
                if (Interlocked.CompareExchange(ref _idleTimeoutCancellation, null, cts) == cts)
                {
                    cts.Dispose();
                }
            }
        }, CancellationToken.None);
    }

    private void CancelIdleTimeout()
    {
        var cts = Interlocked.Exchange(ref _idleTimeoutCancellation, null);
        if (cts is not null)
        {
            try
            {
                cts.Cancel();
            }
            catch (ObjectDisposedException)
            {
            }
            cts.Dispose();
        }
    }

    private static void SaveLastUtteranceForDiagnostics(byte[] wav)
    {
        try
        {
            var path = LastUtterancePath;
            var dir = Path.GetDirectoryName(path);
            if (!string.IsNullOrEmpty(dir))
            {
                Directory.CreateDirectory(dir);
            }
            File.WriteAllBytes(path, wav);
        }
        catch (Exception exception) when (exception is IOException or UnauthorizedAccessException)
        {
        }
    }

    private async Task StopAudioResourcesAsync()
    {
        var audio = _audio;
        audio.SpeechEnabled = false;
        audio.UtteranceDetected -= OnUtteranceDetected;
        audio.ReceiveFailed -= OnAudioReceiveFailed;
        audio.BoardWakeDetected -= OnBoardWakeDetected;
        audio.BargeInDetected -= OnBargeInDetected;
        await audio.StopAsync().ConfigureAwait(false);
        audio.Dispose();
        if (_sessionCancellation is not null)
        {
            await _sessionCancellation.CancelAsync().ConfigureAwait(false);
            _sessionCancellation.Dispose();
            _sessionCancellation = null;
        }
    }

    private void Publish(string state, string message)
    {
        StateChanged?.Invoke(this, new VoiceStateChangedEventArgs(state, message));
    }

    private void LogDiagnostic(string message)
    {
        DiagnosticLogged?.Invoke(this, message);
    }

    public async ValueTask DisposeAsync()
    {
        if (_disposed)
        {
            return;
        }

        _disposed = true;
        CancelIdleTimeout();
        await StopAsync(false).ConfigureAwait(false);
        _whisper.Dispose();
        _deepSeekAsr.Dispose();
        _tts.Dispose();
        _chatService.Dispose();
        _turnLock.Dispose();
        _lifecycleLock.Dispose();
    }
}

public enum WakeResolutionKind
{
    NoWake,
    WakeOnly,
    Command,
    ExitConversation
}

public readonly record struct WakeResolution(WakeResolutionKind Kind, string Command, bool TriggeredByWakeWord = false);

public sealed class VoiceStateChangedEventArgs : EventArgs
{
    public VoiceStateChangedEventArgs(string state, string message)
    {
        State = state;
        Message = message;
    }

    public string State { get; }
    public string Message { get; }
}
