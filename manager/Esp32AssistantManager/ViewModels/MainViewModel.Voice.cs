using System.Text;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class MainViewModel
{
    public static IReadOnlyList<string> ValidDeepSeekChatModels { get; } = ["deepseek-flash", "deepseek-v4-pro", "deepseek-chat"];
    public IReadOnlyList<string> DeepSeekChatModels => ValidDeepSeekChatModels;

    /* ---- 板端独立语音配置中心（ESP32 直连 DeepSeek ASR & Chat，上位机仅配置） ---- */
    private bool _isBoardVoiceBusy;
    private bool _boardVoiceEnabled = true;
    private string _boardVoiceWakeMode = "esp_sr";
    private string _boardVoiceAsrEndpoint = "https://api.deepseek.com/v1/tools/asr";
    private string _boardVoiceChatEndpoint = "https://api.deepseek.com/chat/completions";
    private string _boardVoiceChatModel = "deepseek-flash";
    private bool _boardVoiceWebSearch = true;
    private bool _boardVoiceThinking;
    private bool _boardVoiceContinuous = true;
    private string _boardVoiceTtsEndpoint = "https://api.deepseek.com/v1/tools/tts";
    private string _boardVoiceTtsKey = string.Empty;
    private string _boardVoiceTtsModel = "tts-1";
    private string _boardVoiceTtsVoice = "stella";
    private int _boardVoiceVolume = 75;
    private bool _syncDeepSeekKeyToBoard = true;
    private string _boardVoiceKeySummary = "尚未读取板端配置（留空自动复用板端 DeepSeek Key）";
    private string _boardVoiceRuntimeSummary = "点击“读取板端配置”查看 ESP-SR 离线模型与板端实时状态";

    public bool IsBoardVoiceBusy
    {
        get => _isBoardVoiceBusy;
        private set
        {
            if (SetProperty(ref _isBoardVoiceBusy, value))
            {
                LoadBoardVoiceConfigCommand?.RaiseCanExecuteChanged();
                SaveBoardVoiceConfigCommand?.RaiseCanExecuteChanged();
                ClearBoardVoiceHistoryCommand?.RaiseCanExecuteChanged();
                TestBoardWakeSoundCommand?.RaiseCanExecuteChanged();
            }
        }
    }

    public bool BoardVoiceEnabled
    {
        get => _boardVoiceEnabled;
        set => SetProperty(ref _boardVoiceEnabled, value);
    }

    public string BoardVoiceWakeMode
    {
        get => _boardVoiceWakeMode;
        set
        {
            var normalized = string.Equals(value?.Trim(), "asr_wake", StringComparison.OrdinalIgnoreCase) ? "asr_wake" : "esp_sr";
            if (SetProperty(ref _boardVoiceWakeMode, normalized))
            {
                OnPropertyChanged(nameof(SelectedBoardWakeModeIndex));
            }
        }
    }

    public int SelectedBoardWakeModeIndex
    {
        get => BoardVoiceWakeMode == "asr_wake" ? 1 : 0;
        set => BoardVoiceWakeMode = value == 1 ? "asr_wake" : "esp_sr";
    }

    public string BoardVoiceAsrEndpoint
    {
        get => _boardVoiceAsrEndpoint;
        set => SetProperty(ref _boardVoiceAsrEndpoint, value);
    }

    public string BoardVoiceChatEndpoint
    {
        get => _boardVoiceChatEndpoint;
        set => SetProperty(ref _boardVoiceChatEndpoint, value);
    }

    public string BoardVoiceChatModel
    {
        get => _boardVoiceChatModel;
        set => SetProperty(ref _boardVoiceChatModel, string.IsNullOrWhiteSpace(value) ? "deepseek-flash" : value.Trim());
    }

    public bool BoardVoiceWebSearch
    {
        get => _boardVoiceWebSearch;
        set => SetProperty(ref _boardVoiceWebSearch, value);
    }

    public bool BoardVoiceThinking
    {
        get => _boardVoiceThinking;
        set => SetProperty(ref _boardVoiceThinking, value);
    }

    public bool BoardVoiceContinuous
    {
        get => _boardVoiceContinuous;
        set => SetProperty(ref _boardVoiceContinuous, value);
    }

    public string BoardVoiceTtsEndpoint
    {
        get => _boardVoiceTtsEndpoint;
        set => SetProperty(ref _boardVoiceTtsEndpoint, value);
    }

    public string BoardVoiceTtsKey
    {
        get => _boardVoiceTtsKey;
        set => SetProperty(ref _boardVoiceTtsKey, value);
    }

    public string BoardVoiceTtsModel
    {
        get => _boardVoiceTtsModel;
        set => SetProperty(ref _boardVoiceTtsModel, value);
    }

    public string BoardVoiceTtsVoice
    {
        get => _boardVoiceTtsVoice;
        set => SetProperty(ref _boardVoiceTtsVoice, value);
    }

    public int BoardVoiceVolume
    {
        get => _boardVoiceVolume;
        set => SetProperty(ref _boardVoiceVolume, Math.Clamp(value, 0, 100));
    }

    public bool SyncDeepSeekKeyToBoard
    {
        get => _syncDeepSeekKeyToBoard;
        set => SetProperty(ref _syncDeepSeekKeyToBoard, value);
    }

    public string BoardVoiceKeySummary
    {
        get => _boardVoiceKeySummary;
        private set => SetProperty(ref _boardVoiceKeySummary, value);
    }

    public string BoardVoiceRuntimeSummary
    {
        get => _boardVoiceRuntimeSummary;
        private set => SetProperty(ref _boardVoiceRuntimeSummary, value);
    }

    private async Task LoadBoardVoiceConfigAsync()
    {
        IsBoardVoiceBusy = true;
        try
        {
            var cfg = await Device.GetDeviceVoiceConfigAsync(_disposeCancellation.Token);
            BoardVoiceEnabled = cfg.Enabled;
            BoardVoiceWakeMode = cfg.WakeMode;
            BoardVoiceAsrEndpoint = cfg.AsrEndpoint;
            BoardVoiceChatEndpoint = cfg.ChatEndpoint;
            BoardVoiceChatModel = cfg.ChatModel;
            BoardVoiceWebSearch = cfg.WebSearch;
            BoardVoiceThinking = cfg.Thinking;
            BoardVoiceContinuous = cfg.Continuous;
            BoardVoiceTtsEndpoint = cfg.TtsEndpoint;
            BoardVoiceTtsModel = string.IsNullOrWhiteSpace(cfg.TtsModel) ? "tts-1" : cfg.TtsModel;
            BoardVoiceTtsVoice = string.IsNullOrWhiteSpace(cfg.TtsVoice) ? "alloy" : cfg.TtsVoice;
            BoardVoiceVolume = cfg.Volume;
            BoardVoiceTtsKey = string.Empty;

            var dsKeyText = cfg.ApiKeySet
                ? (cfg.ApiKeyDedicated ? "DeepSeek Key 已独立设置" : "DeepSeek Key 已就绪（复用板端额度配置）")
                : "DeepSeek Key 未设置（保存时可勾选同步本机 Key）";
            var ttsText = string.IsNullOrWhiteSpace(cfg.TtsEndpoint)
                ? "播报：纯屏显 + 本地 Man! 音效"
                : $"播报：HTTPS TTS（{(cfg.TtsKeySet ? "已设 Key" : "无 Key")}）";
            BoardVoiceKeySummary = $"{dsKeyText} · {ttsText}";

            var rt = cfg.Runtime ?? new DeviceVoiceRuntime();
            var srText = rt.SrReady ? "ESP-SR 离线“牢大”就绪" : "ESP-SR 模型未加载";
            var lastInfo = string.IsNullOrWhiteSpace(rt.LastReply)
                ? rt.Message
                : $"最近识别“{rt.LastTranscript}” → {rt.LastReply}";
            BoardVoiceRuntimeSummary = $"{srText} · 状态 {rt.State} · 累计 {rt.Turns} 轮 · {lastInfo}";
            StatusDetail = "已从 ESP32 读取板端独立语音配置。";
            AddLog($"已读取板端语音配置：{srText}，模型 {cfg.ChatModel}，音量 {cfg.Volume}");
        }
        catch (Exception exception)
        {
            StatusDetail = $"读取板端语音配置失败：{exception.Message}";
            AddLog(StatusDetail);
        }
        finally
        {
            IsBoardVoiceBusy = false;
        }
    }

    private async Task SaveBoardVoiceConfigAsync()
    {
        IsBoardVoiceBusy = true;
        try
        {
            var payload = new DeviceVoiceConfig
            {
                Enabled = BoardVoiceEnabled,
                WakeMode = BoardVoiceWakeMode,
                AsrEndpoint = BoardVoiceAsrEndpoint,
                ChatEndpoint = BoardVoiceChatEndpoint,
                ChatModel = BoardVoiceChatModel,
                ApiKey = SyncDeepSeekKeyToBoard && !string.IsNullOrWhiteSpace(DeepSeekApiKey) ? DeepSeekApiKey.Trim() : null,
                WebSearch = BoardVoiceWebSearch,
                Thinking = BoardVoiceThinking,
                Continuous = BoardVoiceContinuous,
                TtsEndpoint = BoardVoiceTtsEndpoint,
                TtsKey = string.IsNullOrWhiteSpace(BoardVoiceTtsKey) ? null : BoardVoiceTtsKey.Trim(),
                TtsModel = BoardVoiceTtsModel,
                TtsVoice = BoardVoiceTtsVoice,
                Volume = BoardVoiceVolume
            };
            await Device.SaveDeviceVoiceConfigAsync(payload, clearApiKey: false, clearTtsKey: false, _disposeCancellation.Token);
            BoardVoiceTtsKey = string.Empty;
            StatusDetail = "板端独立语音配置已保存并热生效。";
            AddLog($"已同步板端独立语音配置：enabled={payload.Enabled}, mode={payload.WakeMode}, model={payload.ChatModel}, vol={payload.Volume}");
            await LoadBoardVoiceConfigAsync();
        }
        catch (Exception exception)
        {
            StatusDetail = $"保存板端语音配置失败：{exception.Message}";
            AddLog(StatusDetail);
        }
        finally
        {
            IsBoardVoiceBusy = false;
        }
    }

    private async Task ClearBoardVoiceHistoryAsync()
    {
        IsBoardVoiceBusy = true;
        try
        {
            await Device.ClearDeviceVoiceHistoryAsync(_disposeCancellation.Token);
            StatusDetail = "已清空 ESP32 板端语音多轮记忆。";
            AddLog(StatusDetail);
        }
        catch (Exception exception)
        {
            StatusDetail = $"清空板端记忆失败：{exception.Message}";
            AddLog(StatusDetail);
        }
        finally
        {
            IsBoardVoiceBusy = false;
        }
    }

    private async Task TestBoardWakeSoundAsync()
    {
        IsBoardVoiceBusy = true;
        try
        {
            await Device.TestDeviceWakeSoundAsync(_disposeCancellation.Token);
            StatusDetail = "已触发 ESP32 本地 0 延迟播报 wake_man.wav。";
            AddLog(StatusDetail);
        }
        catch (Exception exception)
        {
            StatusDetail = $"触发板端试播失败：{exception.Message}";
            AddLog(StatusDetail);
        }
        finally
        {
            IsBoardVoiceBusy = false;
        }
    }

    public string AsrProvider
    {
        get => _asrProvider;
        set
        {
            var normalized = VoiceAssistantService.NormalizeProvider(value);
            if (SetProperty(ref _asrProvider, normalized))
            {
                SyncVoiceDeepSeekSettings();
                OnPropertyChanged(nameof(SelectedAsrProviderIndex));
                OnPropertyChanged(nameof(AsrProviderHint));
                SaveSettings(false);
            }
        }
    }

    public int SelectedAsrProviderIndex
    {
        get => AsrProvider == VoiceAssistantService.ProviderWhisper ? 1 : 0;
        set => AsrProvider = value == 1 ? VoiceAssistantService.ProviderWhisper : VoiceAssistantService.ProviderDeepSeek;
    }

    public string DeepSeekChatModel
    {
        get => _deepSeekChatModel;
        set
        {
            var normalized = string.IsNullOrWhiteSpace(value) ? DeepSeekChatService.DefaultModel : value.Trim();
            if (SetProperty(ref _deepSeekChatModel, normalized))
            {
                SyncVoiceDeepSeekSettings();
                OnPropertyChanged(nameof(AsrProviderHint));
                SaveSettings(false);
            }
        }
    }

    public bool DeepSeekWebSearchEnabled
    {
        get => _deepSeekWebSearchEnabled;
        set
        {
            if (SetProperty(ref _deepSeekWebSearchEnabled, value))
            {
                SyncVoiceDeepSeekSettings();
                SaveSettings(false);
            }
        }
    }

    public bool DeepSeekThinkingEnabled
    {
        get => _deepSeekThinkingEnabled;
        set
        {
            if (SetProperty(ref _deepSeekThinkingEnabled, value))
            {
                SyncVoiceDeepSeekSettings();
                SaveSettings(false);
            }
        }
    }

    public bool ContinuousConversationEnabled
    {
        get => _continuousConversationEnabled;
        set
        {
            if (SetProperty(ref _continuousConversationEnabled, value))
            {
                SyncVoiceDeepSeekSettings();
                SaveSettings(false);
            }
        }
    }

    public string TtsVoicePreset
    {
        get => _ttsVoicePreset;
        set
        {
            var normalized = VoiceTtsService.NormalizePreset(value);
            if (SetProperty(ref _ttsVoicePreset, normalized))
            {
                SyncVoiceDeepSeekSettings();
                OnPropertyChanged(nameof(SelectedTtsVoiceIndex));
                SaveSettings(false);
            }
        }
    }

    public int SelectedTtsVoiceIndex
    {
        get => TtsVoicePreset switch
        {
            VoiceTtsService.PresetXiaoyi => 1,
            VoiceTtsService.PresetYaoyao => 2,
            _ => 0
        };
        set => TtsVoicePreset = value switch
        {
            1 => VoiceTtsService.PresetXiaoyi,
            2 => VoiceTtsService.PresetYaoyao,
            _ => VoiceTtsService.PresetXiaoxiao
        };
    }

    public string AsrProviderHint => AsrProvider == VoiceAssistantService.ProviderWhisper
        ? $"唤醒词“牢大”→ 播报 man；本地 Whisper + DeepSeek ({DeepSeekChatModel})；可自定义音效：{VoiceTtsService.WakeManCachePath}"
        : $"唤醒词“牢大”→ 播报 man；全程 DeepSeek（ASR + {DeepSeekChatModel}）；可自定义音效：{VoiceTtsService.WakeManCachePath}";

    private void SyncVoiceDeepSeekSettings()
    {
        _voiceAssistant.UpdateAsrSettings(
            _deepSeekApiKey,
            _asrProvider,
            _deepSeekChatModel,
            _deepSeekWebSearchEnabled,
            _deepSeekThinkingEnabled,
            _continuousConversationEnabled,
            _ttsVoicePreset);
    }

    private void ClearVoiceHistory()
    {
        _voiceAssistant.ClearConversationHistory();
        StatusDetail = "已清空语音对话多轮上下文记忆。";
        AddLog("已清空语音对话多轮上下文记忆。");
    }

    private async Task<string> BuildVoiceLiveContextAsync(CancellationToken cancellationToken)
    {
        var now = DateTime.Now;
        var weekday = now.DayOfWeek switch
        {
            DayOfWeek.Monday => "星期一",
            DayOfWeek.Tuesday => "星期二",
            DayOfWeek.Wednesday => "星期三",
            DayOfWeek.Thursday => "星期四",
            DayOfWeek.Friday => "星期五",
            DayOfWeek.Saturday => "星期六",
            _ => "星期日"
        };

        var lines = new List<string>
        {
            $"当前本地时间：{now:yyyy-MM-dd HH:mm:ss}（{weekday}）",
            $"本机电脑（{Hostname}）：CPU {CpuText}，内存 {MemoryText}（{MemoryDetail}），网络 {NetSummaryText}"
        };

        if (!string.IsNullOrWhiteSpace(Device.WeatherCity))
        {
            lines.Add($"用户所在/配置城市：{Device.WeatherCity}");
        }
        if (HasRealValue(Device.WeatherText))
        {
            lines.Add($"设备天气数据：{Device.WeatherText}");
        }
        if (HasRealValue(Device.IndoorText))
        {
            lines.Add($"室内环境传感器：{Device.IndoorText}");
        }
        if (HasRealValue(Device.BatteryText))
        {
            lines.Add($"设备电池：{Device.BatteryText}");
        }
        if (HasRealValue(Device.ElectricityText))
        {
            lines.Add($"电费状态：{Device.ElectricityText}");
        }
        if (HasRealValue(Device.ScheduleText))
        {
            lines.Add($"设备日程概况：{Device.ScheduleText}");
        }

        var upcomingSchedules = await Device.GetUpcomingScheduleLinesAsync(cancellationToken).ConfigureAwait(false);
        if (upcomingSchedules.Count > 0)
        {
            lines.Add("近期具体日程（今日及未来14天）：");
            foreach (var schedule in upcomingSchedules)
            {
                lines.Add($"- {schedule}");
            }
        }

        if (HasRealValue(MediaTitleText) && MediaTitleText != "未在播放")
        {
            var media = HasRealValue(MediaArtistText) ? $"{MediaTitleText} - {MediaArtistText}" : MediaTitleText;
            lines.Add($"电脑当前播放：{media}（{MediaStateText}）");
        }

        return string.Join('\n', lines);
    }

    private static bool HasRealValue(string? value)
        => !string.IsNullOrWhiteSpace(value) && value.Trim() != "--";

    private void OpenAudioSettings()
    {
        _ = Task.Run(() =>
        {
            try
            {
                System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo("ms-settings:speech")
                {
                    UseShellExecute = true
                });
            }
            catch (Exception primaryException)
            {
                try
                {
                    System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo("control.exe", "mmsys.cpl")
                    {
                        UseShellExecute = true
                    });
                }
                catch (Exception fallbackException)
                {
                    OnVoiceDiagnosticLogged(this, $"打开系统语音设置失败：{primaryException.Message}；回退失败：{fallbackException.Message}");
                }
            }
        });
    }

    private async Task ToggleVoiceAsync()
    {
        try
        {
            if (_voiceAssistant.IsRunning)
            {
                await _voiceAssistant.StopAsync();
            }
            else
            {
                SyncVoiceDeepSeekSettings();
                await _voiceAssistant.StartAsync(
                    DeviceUrl,
                    DeepSeekApiKey,
                    AsrProvider,
                    AdminToken,
                    _disposeCancellation.Token);
            }
        }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
        {
        }
        catch (Exception exception)
        {
            AiState = "error";
            AiMessage = LimitUtf8(exception.Message, 96);
            StatusDetail = $"语音操作失败：{exception.Message}";
            AddLog(StatusDetail);
        }
        finally
        {
            OnPropertyChanged(nameof(VoiceButtonText));
        }
    }

    private void OnVoiceDiagnosticLogged(object? sender, string message)
    {
        if (_disposed)
        {
            return;
        }

        void Append()
        {
            if (!_disposed)
            {
                AddLog($"语音诊断：{message}");
            }
        }

        var dispatcher = System.Windows.Application.Current?.Dispatcher;
        if (dispatcher is null || dispatcher.CheckAccess())
        {
            Append();
        }
        else
        {
            dispatcher.BeginInvoke(Append);
        }
    }

    private void OnVoiceStateChanged(object? sender, VoiceStateChangedEventArgs args)
    {
        if (_disposed)
        {
            return;
        }

        void ApplyState()
        {
            if (_disposed)
            {
                return;
            }

            AiState = args.State;
            AiMessage = LimitUtf8(args.Message, 96);
            AddLog($"语音：{args.Message}");
            OnPropertyChanged(nameof(VoiceButtonText));
            if (!IsAutoRunning && _voiceStateSendTask.IsCompleted)
            {
                _voiceStateSendTask = SendVoiceStateAsync();
            }
        }

        var dispatcher = System.Windows.Application.Current?.Dispatcher;
        if (dispatcher is null || dispatcher.CheckAccess())
        {
            ApplyState();
        }
        else
        {
            dispatcher.BeginInvoke(ApplyState);
        }
    }

    private async Task SendVoiceStateAsync()
    {
        try
        {
            await SendAsync(true, _disposeCancellation.Token);
        }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
        {
        }
        catch (Exception exception)
        {
            if (!_disposed)
            {
                AddLog($"语音状态推送失败：{exception.Message}");
            }
        }
    }

    private static string LimitUtf8(string text, int maxBytes)
    {
        if (Encoding.UTF8.GetByteCount(text) <= maxBytes)
        {
            return text;
        }
        var bytes = Encoding.UTF8.GetBytes(text);
        var trimmed = Encoding.UTF8.GetString(bytes, 0, maxBytes);
        return trimmed.TrimEnd('\uFFFD');
    }
}
