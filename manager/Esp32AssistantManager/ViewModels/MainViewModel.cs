using System.Collections.ObjectModel;
using System.Globalization;
using System.IO;
using System.Text;
using System.Windows.Threading;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class MainViewModel : ObservableObject, IAsyncDisposable
{
    private readonly HostClient _hostClient = new();
    private readonly ProviderQuotaService _quotaService = new();
    private readonly AgyQuotaService _agyQuotaService = new();
    private readonly SettingsService _settingsService = new();
    private readonly SystemPerformanceMonitor _performanceMonitor = new();
    private readonly VoiceAssistantService _voiceAssistant = new();
    private readonly DispatcherTimer _sampleTimer;
    private readonly CancellationTokenSource _disposeCancellation = new();
    private CancellationTokenSource? _autoCancellation;
    private Task? _autoTask;
    private Task? _quotaRefreshTask;
    private Task _voiceStateSendTask = Task.CompletedTask;
    private bool _disposed;
    private bool _monitorErrorLogged;

    private string _deviceUrl = string.Empty;
    private string _bleDeviceAddress = string.Empty;
    private string _connectionMode = "udp";
    private string _hostname = string.Empty;
    private string _adminToken = string.Empty;
    private int _pushIntervalMs = 5000;
    private int _resourceSampleIntervalMs = 100;
    private string _currentPage = "home";
    private string _selectedView = "overview";
    private string _quotaUnit = "CNY";
    private string _kimiUnit = "CNY";
    private string _deepSeekUnit = "CNY";
    private string _kimiApiEndpoint = string.Empty;
    private string _deepSeekApiEndpoint = string.Empty;
    private double _deepSeekInitial = 10;
    private string _kimiApiKey = string.Empty;
    private string _deepSeekApiKey = string.Empty;
    private string _kimiRemaining = string.Empty;
    private string _kimiTotal = string.Empty;
    private string _kimiPercent = string.Empty;
    private string _deepSeekRemaining = string.Empty;
    private string _deepSeekTotal = string.Empty;
    private string _deepSeekPercent = string.Empty;
    private string _geminiPercent = string.Empty;
    private string _geminiFiveHourPercent = string.Empty;
    private string _agyCliPath = "agy";
    private bool _geminiAutoPollEnabled = true;
    private int _geminiPollIntervalMin = 15;
    private bool _showGeminiInPreview;
    private double? _kimiFiveHourPercent;
    private DateTimeOffset? _kimiMonthlyResetAt;
    private DateTimeOffset? _kimiFiveHourResetAt;
    private DateTimeOffset? _geminiResetAt;
    private DateTimeOffset? _geminiFiveHourResetAt;
    private string _aiState = "idle";
    private string _aiMessage = string.Empty;
    private string _asrProvider = VoiceAssistantService.ProviderDeepSeek;
    private string _deepSeekChatModel = DeepSeekChatService.DefaultModel;
    private bool _deepSeekWebSearchEnabled = true;
    private bool _deepSeekThinkingEnabled;
    private bool _continuousConversationEnabled = true;
    private string _ttsVoicePreset = VoiceTtsService.PresetXiaoxiao;
    private bool _closeToTray = true;
    private bool _isQuotaBusy;
    private string _kimiQuotaStatus = "尚未查询";
    private string _deepSeekQuotaStatus = "尚未查询";
    private string _geminiQuotaStatus = "等待 AGY statusLine 被动同步";
    private string _lastQuotaRefreshText = "尚未刷新";
    private double _cpuPercent;
    private double _memoryPercent;
    private double _usedMemoryGb;
    private double _totalMemoryGb;
    private double _netUploadBytesPerSec;
    private double _netDownloadBytesPerSec;
    private bool _isAutoRunning;
    private bool _isSending;
    private bool _isBleScanning;
    private BleDeviceInfo? _selectedBleDevice;
    private string _healthState = "idle";
    private string _connectionText = "尚未连接";
    private string _statusDetail = "填写设备信息后可立即推送，或启动自动推送。";
    private string _lastSentText = "从未推送";
    private string _lastSampleTimeText = "--:--:--.---";
    private DeviceProfileSettings? _selectedDeviceProfile;

    public MainViewModel()
    {
        var settings = _settingsService.Load();
        var profile = settings.DeviceProfiles.First(item => item.Id == settings.ActiveDeviceProfileId);
        _deviceUrl = NormalizeUdpEndpoint(profile.DeviceUrl);
        _bleDeviceAddress = profile.BleDeviceAddress ?? string.Empty;
        _connectionMode = profile.ConnectionMode == "ble" ? "ble" : "udp";
        _hostname = profile.Hostname ?? Environment.MachineName;
        _pushIntervalMs = Math.Clamp(profile.PushIntervalMs, 50, 25000);
        _resourceSampleIntervalMs = Math.Clamp(profile.ResourceSampleIntervalMs, 50, 25000);
        _selectedView = ValidViews.Contains(profile.SelectedView) ? profile.SelectedView : "overview";
        _quotaUnit = settings.QuotaUnit ?? "CNY";
        _kimiUnit = settings.KimiUnit ?? _quotaUnit;
        _deepSeekUnit = settings.DeepSeekUnit ?? _quotaUnit;
        _kimiApiEndpoint = string.IsNullOrWhiteSpace(settings.KimiApiEndpoint) ||
                           settings.KimiApiEndpoint.Contains("api.moonshot.cn/v1/users/me/balance", StringComparison.OrdinalIgnoreCase)
            ? "https://api.kimi.com/coding/v1/usages"
            : settings.KimiApiEndpoint;
        _deepSeekApiEndpoint = settings.DeepSeekApiEndpoint ?? "https://api.deepseek.com/user/balance";
        _deepSeekInitial = double.IsFinite(settings.DeepSeekInitial) && settings.DeepSeekInitial > 0 ? settings.DeepSeekInitial : 10;
        _kimiApiKey = !string.IsNullOrEmpty(settings.LocalKimiApiKey) ? settings.LocalKimiApiKey : Environment.GetEnvironmentVariable("KIMI_API_KEY") ?? string.Empty;
        _deepSeekApiKey = !string.IsNullOrEmpty(settings.LocalDeepSeekApiKey) ? settings.LocalDeepSeekApiKey : Environment.GetEnvironmentVariable("DEEPSEEK_API_KEY") ?? string.Empty;
        _kimiRemaining = settings.KimiRemaining ?? string.Empty;
        _kimiTotal = settings.KimiTotal ?? string.Empty;
        _kimiPercent = settings.KimiPercent ?? string.Empty;
        _deepSeekRemaining = settings.DeepSeekRemaining ?? string.Empty;
        _deepSeekTotal = settings.DeepSeekTotal ?? string.Empty;
        _deepSeekPercent = settings.DeepSeekPercent ?? string.Empty;
        _geminiPercent = settings.GeminiPercent ?? string.Empty;
        _geminiFiveHourPercent = settings.GeminiFiveHourPercent ?? string.Empty;
        _preferredQuotaProvider = string.Equals(settings.PreferredQuotaProvider?.Trim(), "kimi", StringComparison.OrdinalIgnoreCase) ? "kimi" : "gemini";
        _showGeminiInPreview = _preferredQuotaProvider == "gemini";
        _agyCliPath = string.IsNullOrWhiteSpace(settings.AgyCliPath) ? "agy" : settings.AgyCliPath.Trim();
        _geminiAutoPollEnabled = settings.GeminiAutoPollEnabled;
        _geminiPollIntervalMin = ClampGeminiPollIntervalMin(settings.GeminiPollIntervalMin);
        /* 不从配置恢复上次会话的瞬态语音状态（如“未识别到有效人声”），避免污染板端独立语音显示 */
        _aiState = "idle";
        _aiMessage = string.Empty;
        _asrProvider = VoiceAssistantService.NormalizeProvider(settings.AsrProvider);
        _deepSeekChatModel = string.IsNullOrWhiteSpace(settings.DeepSeekChatModel)
            ? DeepSeekChatService.DefaultModel
            : settings.DeepSeekChatModel.Trim();
        _deepSeekWebSearchEnabled = settings.DeepSeekWebSearchEnabled;
        _deepSeekThinkingEnabled = settings.DeepSeekThinkingEnabled;
        _continuousConversationEnabled = settings.ContinuousConversationEnabled;
        _ttsVoicePreset = VoiceTtsService.NormalizePreset(settings.TtsVoicePreset);
        _closeToTray = settings.CloseToTray;
        _adminToken = !string.IsNullOrEmpty(profile.AdminToken) ? profile.AdminToken : Environment.GetEnvironmentVariable("ESP32_ADMIN_TOKEN") ?? string.Empty;
        profile.AdminToken = _adminToken;
        DeviceProfiles = new ObservableCollection<DeviceProfileSettings>(settings.DeviceProfiles);
        _selectedDeviceProfile = profile;
        Device = new DeviceManagementViewModel(profile);
        Device.ProfileUpdated += (_, _) =>
        {
            SaveSettings(false);
            SecretsChanged?.Invoke(this, EventArgs.Empty);
        };

        NavigateCommand = new RelayCommand<string>(page =>
        {
            if (page == "media")
            {
                CurrentPage = "resources";
                return;
            }

            if (page == "logs")
            {
                CurrentPage = "diagnostics";
                return;
            }

            if (page is not ("home" or "device" or "schedules" or "storage" or "diagnostics" or "maintenance" or "resources" or "quotas" or "ai" or "settings"))
            {
                return;
            }

            CurrentPage = page;
        });
        SelectViewCommand = new RelayCommand<string>(view =>
        {
            if (view is not null && ValidViews.Contains(view))
            {
                SelectedView = view;
                SaveSettings(false);
            }
        });
        ToggleRightPreviewViewCommand = new RelayCommand(() =>
        {
            SelectedView = SelectedView == "media" ? "resources" : "media";
            SaveSettings(false);
        });
        SelectConnectionModeCommand = new RelayCommand<string>(mode =>
        {
            if (mode is "udp" or "ble")
            {
                ConnectionMode = mode;
            }
        });
        SendNowCommand = new AsyncRelayCommand(() => SendAsync(false), () => !IsSending);
        StartStopCommand = new AsyncRelayCommand(ToggleAutoPushAsync);
        ScanBleCommand = new AsyncRelayCommand(ScanBleAsync, () => ConnectionMode == "ble" && !IsBleScanning);
        SaveSettingsCommand = new RelayCommand(() => SaveSettings(true));
        AddProfileCommand = new RelayCommand(AddProfile);
        DeleteProfileCommand = new RelayCommand(DeleteProfile);
        ClearLogCommand = new RelayCommand(ActivityLog.Clear);
        RefreshKimiCommand = new AsyncRelayCommand(() => StartQuotaRefreshAsync(true, false), () => !IsQuotaBusy);
        RefreshDeepSeekCommand = new AsyncRelayCommand(() => StartQuotaRefreshAsync(false, true), () => !IsQuotaBusy);
        RefreshGeminiCommand = new AsyncRelayCommand(StartGeminiManualRefreshAsync, () => !IsQuotaBusy);
        InstallAgyBridgeCommand = new RelayCommand(InstallAgyStatusLineBridge);
        InstallAgentHookCommand = new RelayCommand(InstallAgentStatusHook);
        InstallDshHookCommand = new RelayCommand(InstallDshStatusHook);
        TogglePreviewQuotaCommand = new RelayCommand(() => PreferredQuotaProvider = PreferredQuotaProvider == "gemini" ? "kimi" : "gemini");
        RefreshAllQuotasCommand = new AsyncRelayCommand(() => StartQuotaRefreshAsync(true, true), () => !IsQuotaBusy);
        ToggleVoiceCommand = new AsyncRelayCommand(ToggleVoiceAsync);
        ClearVoiceHistoryCommand = new RelayCommand(ClearVoiceHistory);
        OpenAudioSettingsCommand = new RelayCommand(OpenAudioSettings);
        LoadBoardVoiceConfigCommand = new AsyncRelayCommand(LoadBoardVoiceConfigAsync, () => !IsBoardVoiceBusy);
        SaveBoardVoiceConfigCommand = new AsyncRelayCommand(SaveBoardVoiceConfigAsync, () => !IsBoardVoiceBusy);
        ClearBoardVoiceHistoryCommand = new AsyncRelayCommand(ClearBoardVoiceHistoryAsync, () => !IsBoardVoiceBusy);
        TestBoardWakeSoundCommand = new AsyncRelayCommand(TestBoardWakeSoundAsync, () => !IsBoardVoiceBusy);
        _voiceAssistant.StateChanged += OnVoiceStateChanged;
        _voiceAssistant.DiagnosticLogged += OnVoiceDiagnosticLogged;
        _voiceAssistant.SetLiveContextProvider(BuildVoiceLiveContextAsync);
        _voiceAssistant.UpdateAsrSettings(_deepSeekApiKey, _asrProvider, _deepSeekChatModel, _deepSeekWebSearchEnabled, _deepSeekThinkingEnabled, _continuousConversationEnabled, _ttsVoicePreset);
        InitializeMediaFeatures();
        InitializeAgyQuotaWatcher();
        InitializeAgentStatusWatcher();

        _sampleTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(_resourceSampleIntervalMs) };
        _sampleTimer.Tick += (_, _) => UpdatePerformance();
        UpdatePerformance();
        _sampleTimer.Start();
        AddLog($"程序已就绪，配置档案“{profile.Name}”；采样 {_resourceSampleIntervalMs} ms，推送 {_pushIntervalMs} ms。");
    }

    public static IReadOnlyList<string> ValidViews { get; } = ["overview", "resources", "quotas", "ai", "media"];
    public static IReadOnlyList<string> ValidAiStates { get; } = ["idle", "listening", "thinking", "speaking", "error"];
    public IReadOnlyList<string> AiStates => ValidAiStates;
    public ObservableCollection<string> ActivityLog { get; } = new();
    public ObservableCollection<BleDeviceInfo> BleDevices { get; } = new();
    public ObservableCollection<DeviceProfileSettings> DeviceProfiles { get; }
    public DeviceManagementViewModel Device { get; }
    public string SettingsFilePath => _settingsService.SettingsPath;
    public event EventHandler? SecretsChanged;
    public RelayCommand AddProfileCommand { get; }
    public RelayCommand DeleteProfileCommand { get; }
    public RelayCommand<string> NavigateCommand { get; }
    public RelayCommand<string> SelectViewCommand { get; }
    public RelayCommand ToggleRightPreviewViewCommand { get; }
    public RelayCommand<string> SelectConnectionModeCommand { get; }
    public AsyncRelayCommand SendNowCommand { get; }
    public AsyncRelayCommand StartStopCommand { get; }
    public AsyncRelayCommand ScanBleCommand { get; }
    public AsyncRelayCommand RefreshKimiCommand { get; }
    public AsyncRelayCommand RefreshDeepSeekCommand { get; }
    public AsyncRelayCommand RefreshGeminiCommand { get; }
    public RelayCommand InstallAgyBridgeCommand { get; }
    public RelayCommand InstallAgentHookCommand { get; }
    public RelayCommand InstallDshHookCommand { get; }
    public RelayCommand TogglePreviewQuotaCommand { get; }
    public AsyncRelayCommand RefreshAllQuotasCommand { get; }
    public RelayCommand SaveSettingsCommand { get; }
    public RelayCommand ClearLogCommand { get; }
    public AsyncRelayCommand ToggleVoiceCommand { get; }
    public RelayCommand ClearVoiceHistoryCommand { get; }
    public RelayCommand OpenAudioSettingsCommand { get; }
    public AsyncRelayCommand LoadBoardVoiceConfigCommand { get; }
    public AsyncRelayCommand SaveBoardVoiceConfigCommand { get; }
    public AsyncRelayCommand ClearBoardVoiceHistoryCommand { get; }
    public AsyncRelayCommand TestBoardWakeSoundCommand { get; }
    public string VoiceButtonText => _voiceAssistant.IsRunning ? "停止备用电脑语音" : "启动备用电脑语音";

    public string CurrentPage
    {
        get => _currentPage;
        set
        {
            if (SetProperty(ref _currentPage, value))
            {
                Device.SetLogPageActive(value == "diagnostics");
                OnPropertyChanged(nameof(PageTitle));
                OnPropertyChanged(nameof(PageSubtitle));
            }
        }
    }

    public string PageTitle => CurrentPage switch
    {
        "device" => "设备服务配置",
        "schedules" => "云服务与日程",
        "storage" => "SD 存储与文件",
        "diagnostics" => "诊断与日志",
        "maintenance" => "固件维护",
        "resources" => "电脑资源与播放",
        "quotas" => "AI 额度",
        "ai" => "AI 语音交互",
        "settings" => "本机与连接设置",
        _ => "设备总览"
    };

    public string PageSubtitle => CurrentPage switch
    {
        "device" => "管理天气、MQTT、NTP 和设备端模型额度，支持连通性 Ping 测试。",
        "schedules" => "管理 UniversityToDo 云待办、云课表自动同步、SSE 实时云推送与本地 ICS 备用导入。",
        "storage" => "浏览、上传、下载和删除设备 SD 卡文件。",
        "diagnostics" => "查看 CPU、内存、任务与电源管理，并实时查看、过滤和导出设备日志。",
        "maintenance" => "上传应用固件、确认升级结果并重启设备。",
        "resources" => "监控电脑资源与正在播放媒体，通过右上角“连接设备”持续推送到 ESP32。",
        "quotas" => "查询本机 Kimi、DeepSeek 与 Gemini (AGY) 额度，并同步多 Agent 运行状态到 ESP32。",
        "ai" => "管理板载独立语音配置和备用电脑语音。",
        "settings" => "管理多设备档案、连接参数和本机加密配置。",
        _ => "集中掌握设备状态、服务健康和快捷管理入口。"
    };

    public string DeviceUrl
    {
        get => _deviceUrl;
        set => SetProperty(ref _deviceUrl, value);
    }

    public string BleDeviceAddress
    {
        get => _bleDeviceAddress;
        set => SetProperty(ref _bleDeviceAddress, value);
    }

    public bool CloseToTray
    {
        get => _closeToTray;
        set
        {
            if (SetProperty(ref _closeToTray, value))
            {
                SaveSettings(false);
            }
        }
    }

    public string ConnectionMode
    {
        get => _connectionMode;
        set
        {
            if (SetProperty(ref _connectionMode, value))
            {
                OnPropertyChanged(nameof(ConnectionModeText));
                OnPropertyChanged(nameof(ConnectionHint));
                OnPropertyChanged(nameof(EndpointLabel));
                OnPropertyChanged(nameof(TransportPathText));
                ScanBleCommand?.RaiseCanExecuteChanged();
            }
        }
    }

    public string ConnectionModeText => ConnectionMode == "ble" ? "BLE 蓝牙直连" : "UDP 局域网";
    public string ConnectionHint => ConnectionMode == "ble"
        ? "通过 Nordic UART 风格 GATT 服务发送 EAH1 数据包"
        : "通过局域网 UDP 5005 发送带 HMAC 的 EAH1 数据包";
    public string EndpointLabel => ConnectionMode == "ble" ? "BLE 设备地址" : "UDP 设备地址";
    public string TransportPathText => ConnectionMode == "ble" ? "GATT RX → TX ACK" : "UDP 5005 → ACK";

    public bool IsBleScanning
    {
        get => _isBleScanning;
        private set
        {
            if (SetProperty(ref _isBleScanning, value))
            {
                OnPropertyChanged(nameof(BleScanButtonText));
                ScanBleCommand?.RaiseCanExecuteChanged();
            }
        }
    }

    public string BleScanButtonText => IsBleScanning ? "扫描中…" : "扫描设备";

    public BleDeviceInfo? SelectedBleDevice
    {
        get => _selectedBleDevice;
        set
        {
            if (SetProperty(ref _selectedBleDevice, value) && value is not null)
            {
                BleDeviceAddress = value.Address;
            }
        }
    }

    public int ResourceSampleIntervalMs
    {
        get => _resourceSampleIntervalMs;
        set
        {
            if (SetProperty(ref _resourceSampleIntervalMs, Math.Clamp(value, 50, 25000)))
            {
                _sampleTimer.Interval = TimeSpan.FromMilliseconds(_resourceSampleIntervalMs);
                OnPropertyChanged(nameof(SampleIntervalText));
            }
        }
    }

    public string SampleIntervalText => $"{ResourceSampleIntervalMs} ms";

    public string LastSampleTimeText
    {
        get => _lastSampleTimeText;
        private set => SetProperty(ref _lastSampleTimeText, value);
    }

    public string Hostname
    {
        get => _hostname;
        set => SetProperty(ref _hostname, value);
    }

    public string AdminToken
    {
        get => _adminToken;
        set
        {
            if (SetProperty(ref _adminToken, value))
            {
                Device.AdminToken = value;
            }
        }
    }

    public int PushIntervalMs
    {
        get => _pushIntervalMs;
        set => SetProperty(ref _pushIntervalMs, Math.Clamp(value, 50, 25000));
    }

    public string SelectedView
    {
        get => _selectedView;
        set
        {
            if (SetProperty(ref _selectedView, value))
            {
                OnPropertyChanged(nameof(ViewTitle));
                OnPropertyChanged(nameof(ViewDescription));
                OnPropertyChanged(nameof(RightPreviewToggleText));
                OnPropertyChanged(nameof(SelectedDisplayCardIndex));
                OnPropertyChanged(nameof(DisplayCardBadgeText));
            }
        }
    }

    public int SelectedDisplayCardIndex
    {
        get => _selectedView switch
        {
            "resources" => 0,
            "media" => 1,
            _ => 2
        };
        set
        {
            var nextView = value switch
            {
                0 => "resources",
                1 => "media",
                _ => "overview"
            };
            if (!string.Equals(_selectedView, nextView, StringComparison.Ordinal))
            {
                SelectedView = nextView;
                SaveSettings(false);
            }
        }
    }

    public string DisplayCardBadgeText => _selectedView switch
    {
        "resources" => "固定资源",
        "media" => "固定媒体",
        "ai" => "AI 展开",
        "quotas" => "额度视图",
        _ => "自动切换"
    };

    public string RightPreviewToggleText => SelectedView == "media" ? "固定电脑资源" : "固定媒体播放";

    public string ViewTitle => SelectedView switch
    {
        "resources" => "系统资源",
        "quotas" => "模型额度",
        "ai" => "AI 交互",
        "media" => "正在播放",
        _ => "设备总览"
    };

    public string ViewDescription => SelectedView switch
    {
        "resources" => "右栏锁定卡片 1/2（CPU/内存/GPU 进度条），左栏常驻 AI 额度与语音唤醒/识别。",
        "quotas" => "左栏展示 Kimi 月度/5h 与 DeepSeek 余额，右栏自动切换 PC 资源或音乐播放卡。",
        "ai" => "左栏展开 6 行 AI 语音识别与回复正文，右栏保持 PC / 音乐卡片。",
        "media" => "右栏锁定卡片 2/2（当前播放歌名、歌手与来源），左栏常驻 AI 额度与语音状态。",
        _ => "左栏 AI 额度与语音唤醒/识别，右栏自动切换 PC 资源（1/2）与音乐播放（2/2）。"
    };

    public string QuotaUnit
    {
        get => _quotaUnit;
        set => SetProperty(ref _quotaUnit, value);
    }

    public string KimiApiEndpoint
    {
        get => _kimiApiEndpoint;
        set => SetProperty(ref _kimiApiEndpoint, value);
    }

    public string DeepSeekApiEndpoint
    {
        get => _deepSeekApiEndpoint;
        set => SetProperty(ref _deepSeekApiEndpoint, value);
    }

    public double DeepSeekInitial
    {
        get => _deepSeekInitial;
        set => SetProperty(ref _deepSeekInitial, double.IsFinite(value) ? Math.Clamp(value, 0.01, 1000000) : 10);
    }

    public string KimiApiKey
    {
        get => _kimiApiKey;
        set => SetProperty(ref _kimiApiKey, value);
    }

    public string DeepSeekApiKey
    {
        get => _deepSeekApiKey;
        set
        {
            if (SetProperty(ref _deepSeekApiKey, value))
            {
                SyncVoiceDeepSeekSettings();
            }
        }
    }

    public string KimiUnit
    {
        get => _kimiUnit;
        set
        {
            if (SetProperty(ref _kimiUnit, value))
            {
                NotifyKimiQuotaChanged();
            }
        }
    }

    public string DeepSeekUnit
    {
        get => _deepSeekUnit;
        set
        {
            if (SetProperty(ref _deepSeekUnit, value))
            {
                NotifyDeepSeekQuotaChanged();
            }
        }
    }

    public bool IsQuotaBusy
    {
        get => _isQuotaBusy;
        private set
        {
            if (SetProperty(ref _isQuotaBusy, value))
            {
                OnPropertyChanged(nameof(QuotaRefreshButtonText));
                RefreshKimiCommand?.RaiseCanExecuteChanged();
                RefreshDeepSeekCommand?.RaiseCanExecuteChanged();
                RefreshGeminiCommand?.RaiseCanExecuteChanged();
                RefreshAllQuotasCommand?.RaiseCanExecuteChanged();
            }
        }
    }

    public string QuotaRefreshButtonText => IsQuotaBusy ? "查询中…" : "全部查询";

    public string KimiQuotaStatus
    {
        get => _kimiQuotaStatus;
        private set => SetProperty(ref _kimiQuotaStatus, value);
    }

    public string DeepSeekQuotaStatus
    {
        get => _deepSeekQuotaStatus;
        private set => SetProperty(ref _deepSeekQuotaStatus, value);
    }

    public string GeminiQuotaStatus
    {
        get => _geminiQuotaStatus;
        private set => SetProperty(ref _geminiQuotaStatus, value);
    }

    public string AgyCliPath
    {
        get => _agyCliPath;
        set => SetProperty(ref _agyCliPath, value);
    }

    public string AgyStatusFilePath => _agyQuotaService.StatusFilePath;

    public bool ShowGeminiInPreview
    {
        get => _showGeminiInPreview;
        set => SetProperty(ref _showGeminiInPreview, value);
    }

    public string LastQuotaRefreshText
    {
        get => _lastQuotaRefreshText;
        private set => SetProperty(ref _lastQuotaRefreshText, value);
    }

    public string KimiRemaining
    {
        get => _kimiRemaining;
        set
        {
            if (SetProperty(ref _kimiRemaining, value))
            {
                NotifyKimiQuotaChanged();
            }
        }
    }

    public string KimiTotal
    {
        get => _kimiTotal;
        set
        {
            if (SetProperty(ref _kimiTotal, value))
            {
                NotifyKimiQuotaChanged();
            }
        }
    }

    public string KimiPercent
    {
        get => _kimiPercent;
        set
        {
            if (SetProperty(ref _kimiPercent, value))
            {
                NotifyKimiQuotaChanged();
            }
        }
    }

    public string DeepSeekRemaining
    {
        get => _deepSeekRemaining;
        set
        {
            if (SetProperty(ref _deepSeekRemaining, value))
            {
                NotifyDeepSeekQuotaChanged();
            }
        }
    }

    public string DeepSeekTotal
    {
        get => _deepSeekTotal;
        set
        {
            if (SetProperty(ref _deepSeekTotal, value))
            {
                NotifyDeepSeekQuotaChanged();
            }
        }
    }

    public string DeepSeekPercent
    {
        get => _deepSeekPercent;
        set
        {
            if (SetProperty(ref _deepSeekPercent, value))
            {
                NotifyDeepSeekQuotaChanged();
            }
        }
    }

    public string GeminiPercent
    {
        get => _geminiPercent;
        set
        {
            if (SetProperty(ref _geminiPercent, value))
            {
                NotifyGeminiQuotaChanged();
            }
        }
    }

    public string GeminiFiveHourPercent
    {
        get => _geminiFiveHourPercent;
        set
        {
            if (SetProperty(ref _geminiFiveHourPercent, value))
            {
                NotifyGeminiQuotaChanged();
            }
        }
    }

    public double KimiPercentValue => CalculatePercent(KimiRemaining, KimiTotal, KimiPercent);
    public double KimiFiveHourPercentValue => _kimiFiveHourPercent ?? 0;
    public double DeepSeekPercentValue => CalculatePercent(DeepSeekRemaining, DeepSeekTotal, DeepSeekPercent);
    public double GeminiPercentValue => ParseOptionalPercent(GeminiPercent) ?? 0;
    public double GeminiFiveHourPercentValue => ParseOptionalPercent(GeminiFiveHourPercent) ?? 0;
    public string KimiPercentText => FormatQuotaPercent(KimiPercentValue);
    public string DeepSeekPercentText => FormatQuotaPercent(DeepSeekPercentValue);
    public string GeminiPercentText => ParseOptionalPercent(GeminiPercent) is double gp ? FormatQuotaPercent(gp) : "--";
    public string GeminiFiveHourPercentText => ParseOptionalPercent(GeminiFiveHourPercent) is double g5 ? FormatQuotaPercent(g5) : "--";
    public string GeminiResetText => _geminiResetAt is not null ? FormatResetCountdown(_geminiResetAt) : "AGY 官方同步";
    public string GeminiFiveHourResetText => _geminiFiveHourResetAt is not null ? FormatResetCountdown(_geminiFiveHourResetAt) : string.Empty;
    public string KimiFiveHourPercentText => _kimiFiveHourPercent is double percent ? FormatQuotaPercent(percent) : "--";
    public string KimiMonthlyResetText => FormatResetCountdown(_kimiMonthlyResetAt);
    public string KimiFiveHourResetText => FormatResetCountdown(_kimiFiveHourResetAt);
    public string KimiBalanceText => string.IsNullOrWhiteSpace(KimiRemaining) ? "--" : $"{KimiRemaining} {KimiUnit}";
    public string DeepSeekBalanceText => string.IsNullOrWhiteSpace(DeepSeekRemaining) ? "--" : $"{DeepSeekRemaining} {DeepSeekUnit}";

    public string AiState
    {
        get => _aiState;
        set
        {
            if (SetProperty(ref _aiState, value))
            {
                OnPropertyChanged(nameof(AiStateDisplayText));
            }
        }
    }

    public string AiStateDisplayText => _aiState switch
    {
        "listening" => "收音中",
        "thinking" => "思考中",
        "speaking" => "播报中",
        "error" => "语音异常",
        _ => "待唤醒"
    };

    public string AiMessage
    {
        get => _aiMessage;
        set
        {
            if (SetProperty(ref _aiMessage, value))
            {
                OnPropertyChanged(nameof(AiMessageByteCountText));
                OnPropertyChanged(nameof(AiMessagePreviewText));
            }
        }
    }

    public string AiMessagePreviewText => string.IsNullOrWhiteSpace(_aiMessage) ? "说“牢大”语音唤醒" : _aiMessage;

    public string AiMessageByteCountText => $"{Encoding.UTF8.GetByteCount(AiMessage ?? string.Empty)} / 96 UTF-8 字节";

    public double CpuPercent
    {
        get => _cpuPercent;
        private set
        {
            if (SetProperty(ref _cpuPercent, value))
            {
                OnPropertyChanged(nameof(CpuText));
            }
        }
    }

    public double MemoryPercent
    {
        get => _memoryPercent;
        private set
        {
            if (SetProperty(ref _memoryPercent, value))
            {
                OnPropertyChanged(nameof(MemoryText));
            }
        }
    }

    public double UsedMemoryGb
    {
        get => _usedMemoryGb;
        private set
        {
            if (SetProperty(ref _usedMemoryGb, value))
            {
                OnPropertyChanged(nameof(MemoryDetail));
            }
        }
    }

    public double TotalMemoryGb
    {
        get => _totalMemoryGb;
        private set
        {
            if (SetProperty(ref _totalMemoryGb, value))
            {
                OnPropertyChanged(nameof(MemoryDetail));
            }
        }
    }

    public double NetUploadBytesPerSec
    {
        get => _netUploadBytesPerSec;
        private set
        {
            if (SetProperty(ref _netUploadBytesPerSec, value))
            {
                OnPropertyChanged(nameof(NetUploadText));
                OnPropertyChanged(nameof(NetUploadActivityPercent));
                OnPropertyChanged(nameof(NetSummaryText));
            }
        }
    }

    public double NetDownloadBytesPerSec
    {
        get => _netDownloadBytesPerSec;
        private set
        {
            if (SetProperty(ref _netDownloadBytesPerSec, value))
            {
                OnPropertyChanged(nameof(NetDownloadText));
                OnPropertyChanged(nameof(NetDownloadActivityPercent));
                OnPropertyChanged(nameof(NetSummaryText));
            }
        }
    }

    public string CpuText => $"{CpuPercent:F1}%";
    public string MemoryText => $"{MemoryPercent:F1}%";
    public string MemoryDetail => $"{UsedMemoryGb:F1} / {TotalMemoryGb:F1} GB";
    public string NetUploadText => SystemPerformanceMonitor.FormatNetworkSpeed(NetUploadBytesPerSec);
    public string NetDownloadText => SystemPerformanceMonitor.FormatNetworkSpeed(NetDownloadBytesPerSec);
    public string NetSummaryText => $"↑ {NetUploadText} · ↓ {NetDownloadText}";
    public double NetUploadActivityPercent => ComputeNetActivityPercent(NetUploadBytesPerSec);
    public double NetDownloadActivityPercent => ComputeNetActivityPercent(NetDownloadBytesPerSec);

    private static double ComputeNetActivityPercent(double bytesPerSec)
    {
        if (!double.IsFinite(bytesPerSec) || bytesPerSec <= 0)
        {
            return 0;
        }
        var kbps = bytesPerSec / 1024d;
        return Math.Clamp(Math.Log10(1 + kbps / 8d) / 4.2 * 100d, 4, 100);
    }

    public bool IsAutoRunning
    {
        get => _isAutoRunning;
        private set
        {
            if (SetProperty(ref _isAutoRunning, value))
            {
                OnPropertyChanged(nameof(AutoButtonText));
                OnPropertyChanged(nameof(ConnectDeviceButtonText));
                OnPropertyChanged(nameof(ConnectDeviceTooltip));
            }
        }
    }

    public string AutoButtonText => IsAutoRunning ? "停止自动推送" : "启动自动推送";
    public string ConnectDeviceButtonText => IsAutoRunning ? "断开连接" : "连接设备";
    public string ConnectDeviceTooltip => IsAutoRunning
        ? $"EAH1 自动遥测推送运行中 · {StatusDetail}"
        : $"点击开始 EAH1 遥测自动推送 · {StatusDetail}";

    public bool IsSending
    {
        get => _isSending;
        private set
        {
            if (SetProperty(ref _isSending, value))
            {
                SendNowCommand?.RaiseCanExecuteChanged();
            }
        }
    }

    public string HealthState
    {
        get => _healthState;
        private set => SetProperty(ref _healthState, value);
    }

    public string ConnectionText
    {
        get => _connectionText;
        private set => SetProperty(ref _connectionText, value);
    }

    public string StatusDetail
    {
        get => _statusDetail;
        private set
        {
            if (SetProperty(ref _statusDetail, value))
            {
                OnPropertyChanged(nameof(ConnectDeviceTooltip));
            }
        }
    }

    public string LastSentText
    {
        get => _lastSentText;
        private set => SetProperty(ref _lastSentText, value);
    }

    public string SessionId => _hostClient.SessionId;
    public string SessionShort => SessionId[..8];

    public HostStatusSnapshot BuildSnapshot()
    {
        return new HostStatusSnapshot
        {
            Hostname = Hostname?.Trim() ?? string.Empty,
            View = SelectedView,
            Resources = new ResourceStatus
            {
                CpuPercent = Math.Round(CpuPercent, 2),
                MemoryPercent = Math.Round(MemoryPercent, 2),
                GpuPercent = null,
                NetUpKbps = Math.Round(NetUploadBytesPerSec / 1024d, 1),
                NetDownKbps = Math.Round(NetDownloadBytesPerSec / 1024d, 1)
            },
            Providers = new ProviderStatus
            {
                Preferred = PreferredQuotaProvider,
                Kimi = BuildProvider(KimiRemaining, KimiTotal, KimiPercent, KimiUnit,
                    _kimiMonthlyResetAt?.ToUnixTimeSeconds(), KimiAgentState),
                KimiFiveHour = _kimiFiveHourPercent is double fiveHourPercent
                    ? new ProviderQuota
                    {
                        Percent = fiveHourPercent,
                        Unit = "%",
                        ResetAt = _kimiFiveHourResetAt?.ToUnixTimeSeconds()
                    }
                    : null,
                DeepSeek = BuildProvider(DeepSeekRemaining, string.Empty, string.Empty, DeepSeekUnit,
                    agentState: DeepSeekAgentState, agentDetail: _deepSeekAgentDetail),
                Gemini = BuildGeminiProvider(GeminiPercent, _geminiResetAt?.ToUnixTimeSeconds(), GeminiAgentState),
                GeminiFiveHour = BuildGeminiProvider(GeminiFiveHourPercent, _geminiFiveHourResetAt?.ToUnixTimeSeconds())
            },
            Ai = new AiStatus
            {
                State = _voiceAssistant.IsRunning ? AiState : "idle",
                Message = _voiceAssistant.IsRunning ? (AiMessage ?? string.Empty) : string.Empty
            },
            Agent = new AgentStatus
            {
                Name = AgentName,
                State = AgentState,
                Detail = LimitUtf8(AgentDetail, 60)
            },
            Media = _currentMedia
        };
    }

    public void SaveSettings(bool showConfirmation)
    {
        try
        {
            SaveCurrentProfile();
            _settingsService.Save(new AppSettings
            {
                DeviceUrl = DeviceUrl,
                BleDeviceAddress = BleDeviceAddress,
                ConnectionMode = ConnectionMode,
                Hostname = Hostname,
                PushIntervalSeconds = Math.Max(1, (int)Math.Round(PushIntervalMs / 1000.0)),
                PushIntervalMs = PushIntervalMs,
                ResourceSampleIntervalMs = ResourceSampleIntervalMs,
                SelectedView = SelectedView,
                QuotaUnit = QuotaUnit,
                KimiUnit = KimiUnit,
                DeepSeekUnit = DeepSeekUnit,
                KimiApiEndpoint = KimiApiEndpoint,
                DeepSeekApiEndpoint = DeepSeekApiEndpoint,
                DeepSeekInitial = DeepSeekInitial,
                KimiRemaining = KimiRemaining,
                KimiTotal = KimiTotal,
                KimiPercent = KimiPercent,
                DeepSeekRemaining = DeepSeekRemaining,
                DeepSeekTotal = DeepSeekTotal,
                DeepSeekPercent = DeepSeekPercent,
                GeminiPercent = GeminiPercent,
                GeminiFiveHourPercent = GeminiFiveHourPercent,
                PreferredQuotaProvider = PreferredQuotaProvider,
                AgyCliPath = AgyCliPath,
                GeminiAutoPollEnabled = GeminiAutoPollEnabled,
                GeminiPollIntervalMin = GeminiPollIntervalMin,
                AiState = "idle",
                AiMessage = string.Empty,
                AsrProvider = AsrProvider,
                DeepSeekChatModel = DeepSeekChatModel,
                DeepSeekWebSearchEnabled = DeepSeekWebSearchEnabled,
                DeepSeekThinkingEnabled = DeepSeekThinkingEnabled,
                ContinuousConversationEnabled = ContinuousConversationEnabled,
                TtsVoicePreset = TtsVoicePreset,
                CloseToTray = CloseToTray,
                LocalKimiApiKey = KimiApiKey,
                LocalDeepSeekApiKey = DeepSeekApiKey,
                ActiveDeviceProfileId = SelectedDeviceProfile?.Id ?? string.Empty,
                DeviceProfiles = DeviceProfiles.ToList()
            });
            if (showConfirmation)
            {
                StatusDetail = "配置档案已保存到本机，秘密字段使用 Windows 当前用户加密。";
                AddLog("本机配置档案已加密保存。");
            }
        }
        catch (Exception exception) when (exception is IOException or UnauthorizedAccessException or System.Security.Cryptography.CryptographicException)
        {
            HealthState = "error";
            StatusDetail = $"保存设置失败：{exception.Message}";
            AddLog(StatusDetail);
        }
    }

    private string CurrentEndpoint => ConnectionMode == "ble" ? BleDeviceAddress : DeviceUrl;

    private async Task ScanBleAsync()
    {
        IsBleScanning = true;
        StatusDetail = "正在扫描 RLCD-Assistant，约需 4 秒…";
        try
        {
            var devices = await _hostClient.ScanBleDevicesAsync();
            BleDevices.Clear();
            foreach (var device in devices)
            {
                BleDevices.Add(device);
            }

            if (BleDevices.Count == 0)
            {
                StatusDetail = "未发现 RLCD-Assistant，请确认设备已开启广播且未被其他主机连接。";
                AddLog(StatusDetail);
                return;
            }

            SelectedBleDevice = BleDevices.FirstOrDefault(device => device.Address.Equals(BleDeviceAddress, StringComparison.OrdinalIgnoreCase))
                ?? BleDevices[0];
            StatusDetail = $"发现 {BleDevices.Count} 台 BLE 设备，已选择 {SelectedBleDevice.Address}。";
            AddLog($"BLE 扫描完成，发现 {BleDevices.Count} 台设备。");
        }
        catch (Exception exception)
        {
            StatusDetail = $"BLE 扫描失败：{exception.Message}";
            AddLog(StatusDetail);
        }
        finally
        {
            IsBleScanning = false;
        }
    }

    private static ProviderQuota? BuildGeminiProvider(string percentText, long? resetAt, string? agentState = null)
    {
        var pct = ParseOptionalNumber(percentText, "Gemini 剩余百分比");
        if (pct is null && string.IsNullOrWhiteSpace(agentState))
        {
            return null;
        }
        return new ProviderQuota
        {
            Percent = pct is double v ? Math.Clamp(v, 0, 100) : null,
            Unit = "%",
            ResetAt = pct is not null ? resetAt : null,
            AgentState = string.IsNullOrWhiteSpace(agentState) ? null : agentState
        };
    }

    private ProviderQuota BuildProvider(string remaining, string total, string percent, string unit,
        long? resetAt = null, string? agentState = null, string? agentDetail = null)
    {
        var totalValue = ParseOptionalNumber(total, "总额度");
        return new ProviderQuota
        {
            Remaining = ParseOptionalNumber(remaining, "剩余额度"),
            Total = totalValue,
            Percent = totalValue.HasValue ? null : ParseOptionalNumber(percent, "剩余百分比"),
            Unit = unit?.Trim() ?? string.Empty,
            ResetAt = resetAt,
            AgentState = string.IsNullOrWhiteSpace(agentState) ? null : agentState,
            AgentDetail = string.IsNullOrWhiteSpace(agentDetail) ? null : agentDetail
        };
    }

    private async Task<bool> SendAsync(bool automatic, CancellationToken cancellationToken = default)
    {
        if (IsSending)
        {
            return false;
        }

        IsSending = true;
        HealthState = "sending";
        ConnectionText = "正在推送";
        StatusDetail = automatic ? "正在采集状态并发送心跳…" : "正在发送即时状态…";
        try
        {
            var snapshot = BuildSnapshot();
            HostStatusValidator.ValidateContent(snapshot);
            var response = await _hostClient.PublishAsync(ConnectionMode, CurrentEndpoint, AdminToken, snapshot, cancellationToken);
            HealthState = "success";
            ConnectionText = "设备在线";
            LastSentText = DateTime.Now.ToString("HH:mm:ss");
            StatusDetail = $"推送成功 · seq={response.Sequence} · {response.StaleAfterMilliseconds / 1000} 秒离线窗口";
            if (!automatic)
            {
                AddLog($"即时推送成功，序号 {response.Sequence}。");
            }
            else
            {
                AddLog($"自动推送成功，序号 {response.Sequence}。");
            }

            return true;
        }
        catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
        {
            throw;
        }
        catch (Exception exception) when (exception is ArgumentException or HostClientException or InvalidOperationException)
        {
            HealthState = "error";
            ConnectionText = automatic ? "等待重试" : "推送失败";
            StatusDetail = exception.Message;
            AddLog($"{(automatic ? "自动" : "即时")}推送失败：{exception.Message}");
            return false;
        }
        finally
        {
            IsSending = false;
        }
    }

    private Task ToggleAutoPushAsync() => IsAutoRunning ? StopAutoPushAsync() : StartAutoPushAsync();

    private Task StartAutoPushAsync()
    {
        try
        {
            HostStatusValidator.ValidateConnection(ConnectionMode, CurrentEndpoint, AdminToken);
            HostStatusValidator.ValidateContent(BuildSnapshot());
        }
        catch (ArgumentException exception)
        {
            HealthState = "error";
            ConnectionText = "无法启动";
            StatusDetail = exception.Message;
            AddLog($"启动失败：{exception.Message}");
            return Task.CompletedTask;
        }

        _autoCancellation = new CancellationTokenSource();
        IsAutoRunning = true;
        HealthState = "sending";
        ConnectionText = "自动推送中";
        AddLog($"启动自动推送，周期 {PushIntervalMs} ms。");
        _autoTask = RunAutoLoopAsync(_autoCancellation.Token);
        return Task.CompletedTask;
    }

    private async Task RunAutoLoopAsync(CancellationToken cancellationToken)
    {
        var failures = 0;
        try
        {
            while (!cancellationToken.IsCancellationRequested)
            {
                var cycleStart = System.Diagnostics.Stopwatch.GetTimestamp();
                var succeeded = await SendAsync(true, cancellationToken);
                failures = succeeded ? 0 : failures + 1;
                var delay = succeeded
                    ? TimeSpan.FromMilliseconds(PushIntervalMs) - System.Diagnostics.Stopwatch.GetElapsedTime(cycleStart)
                    : TimeSpan.FromSeconds(failures switch { 1 => 1, 2 => 2, 3 => 5, _ => 10 });
                if (delay > TimeSpan.Zero)
                {
                    await Task.Delay(delay, cancellationToken);
                }
            }
        }
        catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
        {
        }
        catch (Exception exception)
        {
            HealthState = "error";
            ConnectionText = "自动推送已中断";
            StatusDetail = exception.Message;
            AddLog($"自动推送中断：{exception.Message}");
            IsAutoRunning = false;
        }
    }

    private async Task StopAutoPushAsync()
    {
        if (_autoCancellation is null)
        {
            return;
        }

        IsAutoRunning = false;
        _autoCancellation.Cancel();
        if (_autoTask is not null)
        {
            await _autoTask;
        }

        _autoCancellation.Dispose();
        _autoCancellation = null;
        _autoTask = null;
        HealthState = "idle";
        ConnectionText = "自动推送已停止";
        StatusDetail = "设备将在最后一次成功接收 30 秒后显示离线。";
        AddLog("已停止自动推送。");
    }

    private void UpdatePerformance()
    {
        try
        {
            var sample = _performanceMonitor.Sample();
            CpuPercent = sample.CpuPercent;
            MemoryPercent = sample.MemoryPercent;
            UsedMemoryGb = sample.UsedMemoryGb;
            TotalMemoryGb = sample.TotalMemoryGb;
            NetUploadBytesPerSec = sample.UploadBytesPerSec;
            NetDownloadBytesPerSec = sample.DownloadBytesPerSec;
            LastSampleTimeText = DateTime.Now.ToString("HH:mm:ss.fff");
            OnPropertyChanged(nameof(KimiMonthlyResetText));
            OnPropertyChanged(nameof(KimiFiveHourResetText));
            OnPropertyChanged(nameof(GeminiResetText));
            OnPropertyChanged(nameof(GeminiFiveHourResetText));
            _monitorErrorLogged = false;
        }
        catch (InvalidOperationException exception)
        {
            if (!_monitorErrorLogged)
            {
                AddLog(exception.Message);
                _monitorErrorLogged = true;
            }
        }
    }

    private static string NormalizeUdpEndpoint(string? endpoint)
    {
        if (string.IsNullOrWhiteSpace(endpoint))
        {
            return "udp://192.168.1.50:5005";
        }

        var value = endpoint.Trim();
        if (Uri.TryCreate(value, UriKind.Absolute, out var uri) &&
            (uri.Scheme == Uri.UriSchemeHttp || uri.Scheme == Uri.UriSchemeHttps))
        {
            var builder = new UriBuilder(uri) { Scheme = "udp", Port = 5005, Path = "/", Query = string.Empty, Fragment = string.Empty };
            return builder.Uri.AbsoluteUri;
        }

        return value;
    }

    private static double? ParseOptionalNumber(string text, string name)
    {
        if (string.IsNullOrWhiteSpace(text))
        {
            return null;
        }

        if (double.TryParse(text.Trim(), NumberStyles.Float, CultureInfo.CurrentCulture, out var value) ||
            double.TryParse(text.Trim(), NumberStyles.Float, CultureInfo.InvariantCulture, out value))
        {
            return value;
        }

        throw new ArgumentException($"{name}不是有效数字。");
    }

    private static double CalculatePercent(string remaining, string total, string percent)
    {
        try
        {
            var totalValue = ParseOptionalNumber(total, "总额度");
            if (totalValue is > 0 && ParseOptionalNumber(remaining, "剩余额度") is double remainingValue)
            {
                return Math.Clamp(remainingValue / totalValue.Value * 100, 0, 100);
            }

            return Math.Clamp(ParseOptionalNumber(percent, "剩余百分比") ?? 0, 0, 100);
        }
        catch (ArgumentException)
        {
            return 0;
        }
    }

    private static string FormatResetCountdown(DateTimeOffset? resetAt)
    {
        if (resetAt is null)
        {
            return "重置时间未知";
        }
        var remaining = resetAt.Value - DateTimeOffset.Now;
        if (remaining <= TimeSpan.Zero)
        {
            return "即将重置";
        }
        return remaining.TotalDays >= 1
            ? $"{(int)remaining.TotalDays}天 {remaining.Hours:D2}:{remaining.Minutes:D2}:{remaining.Seconds:D2}后重置"
            : $"{remaining.Hours:D2}:{remaining.Minutes:D2}:{remaining.Seconds:D2}后重置";
    }

    private static string FormatQuotaPercent(double percent) => $"{percent:F1}%";

    private void NotifyKimiQuotaChanged()
    {
        OnPropertyChanged(nameof(KimiPercentValue));
        OnPropertyChanged(nameof(KimiPercentText));
        OnPropertyChanged(nameof(KimiBalanceText));
    }

    private static double? ParseOptionalPercent(string text)
    {
        try
        {
            var value = ParseOptionalNumber(text, "百分比");
            return value is double d ? Math.Clamp(d, 0, 100) : null;
        }
        catch (ArgumentException)
        {
            return null;
        }
    }

    private void NotifyDeepSeekQuotaChanged()
    {
        OnPropertyChanged(nameof(DeepSeekPercentValue));
        OnPropertyChanged(nameof(DeepSeekPercentText));
        OnPropertyChanged(nameof(DeepSeekBalanceText));
    }

    private void NotifyGeminiQuotaChanged()
    {
        OnPropertyChanged(nameof(GeminiPercentValue));
        OnPropertyChanged(nameof(GeminiPercentText));
        OnPropertyChanged(nameof(GeminiFiveHourPercentValue));
        OnPropertyChanged(nameof(GeminiFiveHourPercentText));
        OnPropertyChanged(nameof(GeminiResetText));
        OnPropertyChanged(nameof(GeminiFiveHourResetText));
    }

    private void AddLog(string message)
    {
        ActivityLog.Insert(0, $"{DateTime.Now:HH:mm:ss}  {message}");
        while (ActivityLog.Count > 200)
        {
            ActivityLog.RemoveAt(ActivityLog.Count - 1);
        }
    }

}
