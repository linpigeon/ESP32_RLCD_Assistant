using System.Globalization;
using System.Windows;
using System.Windows.Threading;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class MainViewModel
{
    public const int MinGeminiPollIntervalMin = 5;
    public const int MaxGeminiPollIntervalMin = 1440;

    private DispatcherTimer? _geminiPollTimer;
    private DateTimeOffset _lastGeminiUpdatedAt = DateTimeOffset.MinValue;

    public static int ClampGeminiPollIntervalMin(int minutes)
        => minutes <= 0 ? 15 : Math.Clamp(minutes, MinGeminiPollIntervalMin, MaxGeminiPollIntervalMin);

    public bool GeminiAutoPollEnabled
    {
        get => _geminiAutoPollEnabled;
        set
        {
            if (SetProperty(ref _geminiAutoPollEnabled, value))
            {
                ConfigureGeminiPollTimer();
                SaveSettings(false);
                AddLog(value
                    ? $"已开启 Gemini (AGY) 额度定时轮询，每 {GeminiPollIntervalMin} 分钟刷新一次。"
                    : "已关闭 Gemini (AGY) 额度定时轮询（仍保留 statusLine 被动同步与手动刷新）。");
            }
        }
    }

    public int GeminiPollIntervalMin
    {
        get => _geminiPollIntervalMin;
        set
        {
            var clamped = ClampGeminiPollIntervalMin(value);
            if (SetProperty(ref _geminiPollIntervalMin, clamped))
            {
                ConfigureGeminiPollTimer();
                SaveSettings(false);
            }
        }
    }

    private void InitializeAgyQuotaWatcher()
    {
        try
        {
            _agyQuotaService.StartWatching(snapshot =>
            {
                var dispatcher = Application.Current?.Dispatcher;
                if (dispatcher is not null)
                {
                    _ = dispatcher.BeginInvoke(() => ApplyAgyQuotaSnapshot(snapshot, saveSettings: true));
                }
                else
                {
                    ApplyAgyQuotaSnapshot(snapshot, saveSettings: false);
                }
            });
        }
        catch (Exception exception)
        {
            GeminiQuotaStatus = $"监听失败：{exception.Message}";
        }

        _geminiPollTimer = new DispatcherTimer
        {
            Interval = TimeSpan.FromMinutes(GeminiPollIntervalMin)
        };
        _geminiPollTimer.Tick += (_, _) => _ = StartGeminiPollRefreshAsync();
        ConfigureGeminiPollTimer();

        if (GeminiAutoPollEnabled)
        {
            _ = TriggerInitialGeminiPollIfStaleAsync();
        }
    }

    private void ConfigureGeminiPollTimer()
    {
        if (_geminiPollTimer is null || _disposed)
        {
            return;
        }

        _geminiPollTimer.Stop();
        _geminiPollTimer.Interval = TimeSpan.FromMinutes(GeminiPollIntervalMin);
        if (GeminiAutoPollEnabled)
        {
            _geminiPollTimer.Start();
        }
    }

    private async Task TriggerInitialGeminiPollIfStaleAsync()
    {
        try
        {
            await Task.Delay(TimeSpan.FromSeconds(3), _disposeCancellation.Token).ConfigureAwait(false);
            if (_disposed || !GeminiAutoPollEnabled)
            {
                return;
            }

            var cached = _agyQuotaService.TryLoadCachedSnapshot();
            var latestAt = cached is not null && cached.UpdatedAt > _lastGeminiUpdatedAt
                ? cached.UpdatedAt
                : _lastGeminiUpdatedAt;
            if (DateTimeOffset.UtcNow - latestAt < TimeSpan.FromMinutes(GeminiPollIntervalMin))
            {
                return;
            }

            var dispatcher = Application.Current?.Dispatcher;
            if (dispatcher is not null)
            {
                await dispatcher.InvokeAsync(() => _ = StartGeminiPollRefreshAsync());
            }
            else
            {
                await StartGeminiPollRefreshAsync().ConfigureAwait(false);
            }
        }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
        {
        }
        catch
        {
        }
    }

    private void ApplyAgyQuotaSnapshot(AgyQuotaSnapshot snapshot, bool saveSettings)
    {
        if (snapshot.PrimaryRemainingPercent is double primary)
        {
            GeminiPercent = primary.ToString("0.##", CultureInfo.InvariantCulture);
            _geminiResetAt = snapshot.PrimaryResetAt;
        }
        if (snapshot.FiveHourRemainingPercent is double fiveHour)
        {
            GeminiFiveHourPercent = fiveHour.ToString("0.##", CultureInfo.InvariantCulture);
            _geminiFiveHourResetAt = snapshot.FiveHourResetAt;
        }
        else
        {
            GeminiFiveHourPercent = string.Empty;
            _geminiFiveHourResetAt = null;
        }

        _lastGeminiUpdatedAt = snapshot.UpdatedAt;
        OnPropertyChanged(nameof(GeminiResetText));
        OnPropertyChanged(nameof(GeminiFiveHourResetText));
        var modelInfo = string.IsNullOrWhiteSpace(snapshot.ModelName) ? string.Empty : $" · {snapshot.ModelName}";
        GeminiQuotaStatus = $"{snapshot.Source}{modelInfo} · {snapshot.UpdatedAt.ToLocalTime():HH:mm:ss}";
        LastQuotaRefreshText = $"最近刷新 {DateTime.Now:HH:mm:ss}";
        AddLog($"Gemini ({snapshot.Source}) 额度已更新：剩余 {GeminiPercentText}{(string.IsNullOrWhiteSpace(GeminiFiveHourPercent) ? string.Empty : $"，5h {GeminiFiveHourPercentText}")}。");
        if (saveSettings)
        {
            SaveSettings(false);
        }
    }

    private void InstallAgyStatusLineBridge()
    {
        try
        {
            var message = _agyQuotaService.InstallStatusLineBridge();
            GeminiQuotaStatus = "已安装 statusLine 被动桥接，等待 agy CLI 写入";
            StatusDetail = message;
            AddLog(message);
        }
        catch (Exception exception)
        {
            GeminiQuotaStatus = "桥接安装失败";
            StatusDetail = $"安装 AGY statusLine 桥接失败：{exception.Message}";
            AddLog(StatusDetail);
        }
    }

    private Task StartGeminiManualRefreshAsync()
    {
        if (IsQuotaBusy || _disposed)
        {
            return Task.CompletedTask;
        }

        var task = RefreshGeminiOnceAsync(automatic: false);
        _quotaRefreshTask = task;
        return task;
    }

    private Task StartGeminiPollRefreshAsync()
    {
        if (IsQuotaBusy || _disposed || !GeminiAutoPollEnabled)
        {
            return Task.CompletedTask;
        }

        var task = RefreshGeminiOnceAsync(automatic: true);
        _quotaRefreshTask = task;
        return task;
    }

    private async Task RefreshGeminiOnceAsync(bool automatic)
    {
        IsQuotaBusy = true;
        GeminiQuotaStatus = automatic ? "正在定时轮询 agy /usage…" : "正在按需调用官方 agy /usage…";
        try
        {
            var snapshot = await _agyQuotaService.QueryUsageOnceAsync(AgyCliPath, _disposeCancellation.Token);
            if (automatic)
            {
                snapshot = snapshot with { Source = "AGY 定时轮询" };
            }
            ApplyAgyQuotaSnapshot(snapshot, saveSettings: true);
            if (!automatic)
            {
                StatusDetail = "Gemini (AGY) 额度已更新，将随下次心跳同步到 ESP32。";
            }
        }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
        {
            throw;
        }
        catch (Exception exception)
        {
            GeminiQuotaStatus = automatic
                ? $"定时轮询失败 · {DateTime.Now:HH:mm:ss}"
                : "查询失败";
            if (!automatic)
            {
                StatusDetail = exception.Message;
            }
            AddLog($"Gemini (AGY) {(automatic ? "定时轮询" : "手动查询")}失败：{exception.Message}");
        }
        finally
        {
            IsQuotaBusy = false;
        }
    }

    private Task StartQuotaRefreshAsync(bool includeKimi, bool includeDeepSeek)
    {
        if (IsQuotaBusy || _disposed)
        {
            return Task.CompletedTask;
        }

        var task = RefreshQuotasAsync(includeKimi, includeDeepSeek);
        _quotaRefreshTask = task;
        return task;
    }

    private async Task RefreshQuotasAsync(bool includeKimi, bool includeDeepSeek)
    {
        IsQuotaBusy = true;
        var succeeded = 0;
        try
        {
            if (includeKimi)
            {
                KimiQuotaStatus = "正在查询月度与 5h 额度…";
                try
                {
                    var result = await _quotaService.FetchKimiAsync(KimiApiEndpoint, KimiApiKey, _disposeCancellation.Token);
                    var monthlyPercent = result.Remaining.ToString("0.##", CultureInfo.InvariantCulture);
                    var fiveHourPercent = (100 - result.FiveHourUsedRatio!.Value * 100).ToString("0.##", CultureInfo.InvariantCulture);
                    KimiRemaining = monthlyPercent;
                    KimiTotal = string.Empty;
                    KimiPercent = monthlyPercent;
                    KimiUnit = result.Unit;
                    _kimiFiveHourPercent = 100 - result.FiveHourUsedRatio.Value * 100;
                    _kimiMonthlyResetAt = result.MonthlyResetTime;
                    _kimiFiveHourResetAt = result.FiveHourResetTime;
                    OnPropertyChanged(nameof(KimiFiveHourPercentValue));
                    OnPropertyChanged(nameof(KimiFiveHourPercentText));
                    OnPropertyChanged(nameof(KimiMonthlyResetText));
                    OnPropertyChanged(nameof(KimiFiveHourResetText));
                    KimiQuotaStatus = $"月剩余 {monthlyPercent}% · 5h剩余 {fiveHourPercent}%";
                    LastQuotaRefreshText = $"最近刷新 {DateTime.Now:HH:mm:ss}";
                    AddLog($"Kimi Code 额度：月剩余 {monthlyPercent}%，5h剩余 {fiveHourPercent}%。");
                    succeeded++;
                }
                catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
                {
                    throw;
                }
                catch (Exception exception)
                {
                    KimiQuotaStatus = "查询失败";
                    AddLog($"Kimi 额度查询失败：{exception.Message}");
                }
            }

            if (includeDeepSeek)
            {
                DeepSeekQuotaStatus = "正在查询余额…";
                try
                {
                    var result = await _quotaService.FetchDeepSeekAsync(DeepSeekApiEndpoint, DeepSeekApiKey, _disposeCancellation.Token);
                    DeepSeekRemaining = result.Remaining.ToString("0.########", CultureInfo.InvariantCulture);
                    DeepSeekTotal = string.Empty;
                    DeepSeekPercent = string.Empty;
                    DeepSeekUnit = result.Unit;
                    DeepSeekQuotaStatus = $"查询成功 · {DateTime.Now:HH:mm:ss}";
                    LastQuotaRefreshText = $"最近刷新 {DateTime.Now:HH:mm:ss}";
                    AddLog($"DeepSeek 余额查询成功：{DeepSeekBalanceText}。");
                    SaveSettings(false);
                    succeeded++;
                }
                catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
                {
                    throw;
                }
                catch (Exception exception)
                {
                    DeepSeekQuotaStatus = "查询失败";
                    AddLog($"DeepSeek 额度查询失败：{exception.Message}");
                }
            }

            StatusDetail = succeeded > 0
                ? "额度已更新，将随下次心跳发送到 ESP32。"
                : "额度查询失败，请在设置中检查 API 地址和密钥。";
        }
        finally
        {
            IsQuotaBusy = false;
        }
    }
}
