using System.Collections.ObjectModel;
using System.IO;
using System.Text.Json;
using System.Windows;
using System.Windows.Threading;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;
using Microsoft.Win32;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class DeviceManagementViewModel : ObservableObject, IAsyncDisposable
{
    private readonly DeviceHttpClient _client = new();
    private readonly ServicePingService _pingService = new();
    private readonly DispatcherTimer _stateTimer;
    private readonly CancellationTokenSource _disposeCancellation = new();
    private DeviceProfileSettings _profile;
    private bool _disposed;
    private bool _isBusy;
    private bool _autoRefresh = true;
    private string _httpUrl;
    private string _adminToken;
    private string _connectionText = "尚未连接";
    private string _statusDetail = "填写设备地址和管理令牌，然后刷新设备。";
    private string _clockText = "--:--:--";
    private string _wifiText = "--";
    private string _batteryText = "--";
    private string _indoorText = "--";
    private string _weatherText = "--";
    private string _electricityText = "--";
    private string _scheduleText = "--";
    private string _serviceSummary = "--";
    private string _cpuSummary = "--";
    private string _memorySummary = "--";
    private string _otaPartitionText = "--";
    private string _weatherHost;
    private string _weatherKey;
    private string _weatherLocation;
    private string _weatherCity;
    private int _weatherIntervalMin;
    private bool _weatherKeySet;
    private bool _clearWeatherKey;
    private string _mqttHost;
    private int _mqttPort;
    private string _mqttTopic;
    private string _mqttCommandTopic;
    private string _mqttResponseTopic;
    private int _mqttQueryIntervalMin;
    private string _mqttUser;
    private string _mqttPassword;
    private bool _mqttPasswordSet;
    private bool _clearMqttPassword;
    private string _ntpServer1;
    private string _ntpServer2;
    private string _ntpServer3;
    private string _deviceKimiEndpoint;
    private string _deviceKimiKey;
    private bool _deviceKimiKeySet;
    private bool _clearDeviceKimiKey;
    private string _deviceDeepSeekEndpoint;
    private string _deviceDeepSeekKey;
    private bool _deviceDeepSeekKeySet;
    private bool _clearDeviceDeepSeekKey;
    private double _deviceDeepSeekInitial;
    private int _deviceQuotaIntervalMin;
    private string _logs = "点击“读取运行日志”获取设备日志。";
    private string _sdStatus = "尚未读取";
    private DeviceSdFile? _selectedSdFile;
    private int _icsImportDays = 90;
    private string _firmwarePath = string.Empty;
    private double _firmwareProgress;
    private string _firmwareStatus = "请选择应用固件 .bin，不要选择 bootloader 或 partition-table。";
    private bool _powerLockEnabled;
    private string _weatherPingStatus = "尚未测试";
    private string _weatherPingState = "idle";
    private string _mqttPingStatus = "尚未测试";
    private string _mqttPingState = "idle";
    private string _ntpPingStatus = "尚未测试";
    private string _ntpPingState = "idle";
    private bool _isWeatherPingTesting;
    private bool _isMqttPingTesting;
    private bool _isNtpPingTesting;
    private IReadOnlyList<DeviceTask> _latestTasks = [];

    public DeviceManagementViewModel(DeviceProfileSettings profile)
    {
        _profile = profile;
        _httpUrl = profile.HttpUrl;
        _adminToken = profile.AdminToken;
        _weatherHost = profile.WeatherHost;
        _weatherKey = profile.WeatherKey;
        _weatherLocation = profile.WeatherLocation;
        _weatherCity = profile.WeatherCity;
        _weatherIntervalMin = profile.WeatherIntervalMin;
        _mqttHost = profile.MqttHost;
        _mqttPort = profile.MqttPort;
        _mqttTopic = profile.MqttTopic;
        _mqttCommandTopic = profile.MqttCommandTopic;
        _mqttResponseTopic = profile.MqttResponseTopic;
        _mqttQueryIntervalMin = profile.MqttQueryIntervalMin;
        _mqttUser = profile.MqttUser;
        _mqttPassword = profile.MqttPassword;
        _ntpServer1 = profile.NtpServer1;
        _ntpServer2 = profile.NtpServer2;
        _ntpServer3 = profile.NtpServer3;
        _deviceKimiEndpoint = profile.DeviceKimiEndpoint;
        _deviceKimiKey = profile.DeviceKimiKey;
        _deviceDeepSeekEndpoint = profile.DeviceDeepSeekEndpoint;
        _deviceDeepSeekKey = profile.DeviceDeepSeekKey;
        _deviceDeepSeekInitial = profile.DeviceDeepSeekInitial;
        _deviceQuotaIntervalMin = profile.DeviceQuotaIntervalMin;
        _client.SetConnection(_httpUrl, _adminToken);

        RefreshCommand = new AsyncRelayCommand(RefreshAllAsync, () => !IsBusy);
        SaveConfigCommand = new AsyncRelayCommand(SaveConfigAsync, () => !IsBusy);
        RefreshQuotaCommand = new AsyncRelayCommand(RefreshQuotaAsync, () => !IsBusy);
        UploadIcsCommand = new AsyncRelayCommand(UploadIcsAsync, () => !IsBusy);
        DownloadIcsCommand = new AsyncRelayCommand(DownloadIcsAsync, () => !IsBusy);
        ImportIcsCommand = new AsyncRelayCommand(ImportIcsAsync, () => !IsBusy);
        RefreshSdCommand = new AsyncRelayCommand(RefreshSdAsync, () => !IsBusy);
        UploadSdFileCommand = new AsyncRelayCommand(UploadSdFileAsync, () => !IsBusy);
        DownloadSdFileCommand = new AsyncRelayCommand(DownloadSdFileAsync, () => !IsBusy && SelectedSdFile is not null);
        DeleteSdFileCommand = new AsyncRelayCommand(DeleteSdFileAsync, () => !IsBusy && SelectedSdFile is not null);
        ReadLogsCommand = new AsyncRelayCommand(() => ReadLogsAsync(UseSdLog), () => !IsBusy);
        ReadSdLogsCommand = new AsyncRelayCommand(() => ReadLogsAsync(true), () => !IsBusy);
        SaveLogsCommand = new AsyncRelayCommand(SaveLogsAsync, () => !IsBusy);
        DumpPowerStateCommand = new AsyncRelayCommand(DumpPowerStateAsync, () => !IsBusy);
        SelectFirmwareCommand = new RelayCommand(SelectFirmware);
        StartOtaCommand = new AsyncRelayCommand(StartOtaAsync, () => !IsBusy);
        RebootCommand = new AsyncRelayCommand(RebootAsync, () => !IsBusy);
        SetPowerSourceCommand = new AsyncRelayCommand<int>(SetPowerSourceAsync);
        RunPowerTestCommand = new AsyncRelayCommand<bool>(RunPowerTestAsync);
        TogglePowerLockCommand = new AsyncRelayCommand(TogglePowerLockAsync, () => !IsBusy);
        TestWeatherPingCommand = new AsyncRelayCommand(TestWeatherPingAsync, () => !IsWeatherPingTesting);
        TestMqttPingCommand = new AsyncRelayCommand(TestMqttPingAsync, () => !IsMqttPingTesting);
        TestNtpPingCommand = new AsyncRelayCommand(TestNtpPingAsync, () => !IsNtpPingTesting);
        TestAllServicesPingCommand = new AsyncRelayCommand(() => TestAllServicesPingCoreAsync(true), () => !IsAnyPingTesting);
        InitializeLogFeatures();
        InitializeCalendarFeatures();
        InitializeCloudFeatures();

        _stateTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(2) };
        _stateTimer.Tick += async (_, _) => await RefreshStateSafelyAsync();
        _stateTimer.Start();
    }

    public event EventHandler? ProfileUpdated;
    public ObservableCollection<DeviceTask> Tasks { get; } = [];
    public ObservableCollection<DeviceSdFile> SdFiles { get; } = [];
    public AsyncRelayCommand RefreshCommand { get; }
    public AsyncRelayCommand SaveConfigCommand { get; }
    public AsyncRelayCommand RefreshQuotaCommand { get; }
    public AsyncRelayCommand UploadIcsCommand { get; }
    public AsyncRelayCommand DownloadIcsCommand { get; }
    public AsyncRelayCommand ImportIcsCommand { get; }
    public AsyncRelayCommand RefreshSdCommand { get; }
    public AsyncRelayCommand UploadSdFileCommand { get; }
    public AsyncRelayCommand DownloadSdFileCommand { get; }
    public AsyncRelayCommand DeleteSdFileCommand { get; }
    public AsyncRelayCommand ReadLogsCommand { get; }
    public AsyncRelayCommand ReadSdLogsCommand { get; }
    public AsyncRelayCommand SaveLogsCommand { get; }
    public AsyncRelayCommand DumpPowerStateCommand { get; }
    public RelayCommand SelectFirmwareCommand { get; }
    public AsyncRelayCommand StartOtaCommand { get; }
    public AsyncRelayCommand RebootCommand { get; }
    public AsyncRelayCommand<int> SetPowerSourceCommand { get; }
    public AsyncRelayCommand<bool> RunPowerTestCommand { get; }
    public AsyncRelayCommand TogglePowerLockCommand { get; }
    public AsyncRelayCommand TestWeatherPingCommand { get; }
    public AsyncRelayCommand TestMqttPingCommand { get; }
    public AsyncRelayCommand TestNtpPingCommand { get; }
    public AsyncRelayCommand TestAllServicesPingCommand { get; }

    public bool IsBusy { get => _isBusy; private set { if (SetProperty(ref _isBusy, value)) RaiseBusyChanged(); } }
    public bool AutoRefresh { get => _autoRefresh; set => SetProperty(ref _autoRefresh, value); }
    public string HttpUrl { get => _httpUrl; set { if (SetProperty(ref _httpUrl, value)) UpdateConnection(); } }
    public string AdminToken { get => _adminToken; set { if (SetProperty(ref _adminToken, value)) UpdateConnection(); } }
    public string ConnectionText { get => _connectionText; private set => SetProperty(ref _connectionText, value); }
    public string StatusDetail { get => _statusDetail; private set => SetProperty(ref _statusDetail, value); }
    public string ClockText { get => _clockText; private set => SetProperty(ref _clockText, value); }
    public string WifiText { get => _wifiText; private set => SetProperty(ref _wifiText, value); }
    public string BatteryText { get => _batteryText; private set => SetProperty(ref _batteryText, value); }
    public string IndoorText { get => _indoorText; private set => SetProperty(ref _indoorText, value); }
    public string WeatherText { get => _weatherText; private set => SetProperty(ref _weatherText, value); }
    public string ElectricityText { get => _electricityText; private set => SetProperty(ref _electricityText, value); }
    public string ScheduleText { get => _scheduleText; private set => SetProperty(ref _scheduleText, value); }
    public string ServiceSummary { get => _serviceSummary; private set => SetProperty(ref _serviceSummary, value); }
    public string CpuSummary { get => _cpuSummary; private set => SetProperty(ref _cpuSummary, value); }
    public string MemorySummary { get => _memorySummary; private set => SetProperty(ref _memorySummary, value); }
    public string OtaPartitionText { get => _otaPartitionText; private set => SetProperty(ref _otaPartitionText, value); }
    public string WeatherHost { get => _weatherHost; set => SetProperty(ref _weatherHost, value); }
    public string WeatherKey { get => _weatherKey; set => SetProperty(ref _weatherKey, value); }
    public string WeatherLocation { get => _weatherLocation; set => SetProperty(ref _weatherLocation, value); }
    public string WeatherCity { get => _weatherCity; set => SetProperty(ref _weatherCity, value); }
    public int WeatherIntervalMin { get => _weatherIntervalMin; set => SetProperty(ref _weatherIntervalMin, Math.Clamp(value, 5, 360)); }
    public string WeatherKeyStatus => _weatherKeySet ? "设备已保存 Key；本机留空时保持设备原值" : "设备尚未保存 Key";
    public bool ClearWeatherKey { get => _clearWeatherKey; set => SetProperty(ref _clearWeatherKey, value); }
    public string MqttHost { get => _mqttHost; set => SetProperty(ref _mqttHost, value); }
    public int MqttPort { get => _mqttPort; set => SetProperty(ref _mqttPort, Math.Clamp(value, 1, 65535)); }
    public string MqttTopic { get => _mqttTopic; set => SetProperty(ref _mqttTopic, value); }
    public string MqttCommandTopic { get => _mqttCommandTopic; set => SetProperty(ref _mqttCommandTopic, value); }
    public string MqttResponseTopic { get => _mqttResponseTopic; set => SetProperty(ref _mqttResponseTopic, value); }
    public int MqttQueryIntervalMin { get => _mqttQueryIntervalMin; set => SetProperty(ref _mqttQueryIntervalMin, Math.Clamp(value, 1, 1440)); }
    public string MqttUser { get => _mqttUser; set => SetProperty(ref _mqttUser, value); }
    public string MqttPassword { get => _mqttPassword; set => SetProperty(ref _mqttPassword, value); }
    public string MqttPasswordStatus => _mqttPasswordSet ? "设备已保存密码" : "设备未保存密码";
    public bool ClearMqttPassword { get => _clearMqttPassword; set => SetProperty(ref _clearMqttPassword, value); }
    public string NtpServer1 { get => _ntpServer1; set => SetProperty(ref _ntpServer1, value); }
    public string NtpServer2 { get => _ntpServer2; set => SetProperty(ref _ntpServer2, value); }
    public string NtpServer3 { get => _ntpServer3; set => SetProperty(ref _ntpServer3, value); }
    public string DeviceKimiEndpoint { get => _deviceKimiEndpoint; set => SetProperty(ref _deviceKimiEndpoint, value); }
    public string DeviceKimiKey { get => _deviceKimiKey; set => SetProperty(ref _deviceKimiKey, value); }
    public string DeviceKimiKeyStatus => _deviceKimiKeySet ? "设备已保存 Kimi Key" : "设备未保存 Kimi Key";
    public bool ClearDeviceKimiKey { get => _clearDeviceKimiKey; set => SetProperty(ref _clearDeviceKimiKey, value); }
    public string DeviceDeepSeekEndpoint { get => _deviceDeepSeekEndpoint; set => SetProperty(ref _deviceDeepSeekEndpoint, value); }
    public string DeviceDeepSeekKey { get => _deviceDeepSeekKey; set => SetProperty(ref _deviceDeepSeekKey, value); }
    public string DeviceDeepSeekKeyStatus => _deviceDeepSeekKeySet ? "设备已保存 DeepSeek Key" : "设备未保存 DeepSeek Key";
    public bool ClearDeviceDeepSeekKey { get => _clearDeviceDeepSeekKey; set => SetProperty(ref _clearDeviceDeepSeekKey, value); }
    public double DeviceDeepSeekInitial { get => _deviceDeepSeekInitial; set => SetProperty(ref _deviceDeepSeekInitial, double.IsFinite(value) ? Math.Clamp(value, 0.01, 1000000) : 10); }
    public int DeviceQuotaIntervalMin { get => _deviceQuotaIntervalMin; set => SetProperty(ref _deviceQuotaIntervalMin, Math.Clamp(value, 1, 1440)); }
    public string Logs
    {
        get => _logs;
        private set
        {
            if (SetProperty(ref _logs, value)) OnPropertyChanged(nameof(FilteredLogs));
        }
    }
    public string SdStatus { get => _sdStatus; private set => SetProperty(ref _sdStatus, value); }
    public DeviceSdFile? SelectedSdFile { get => _selectedSdFile; set { if (SetProperty(ref _selectedSdFile, value)) { DownloadSdFileCommand.RaiseCanExecuteChanged(); DeleteSdFileCommand.RaiseCanExecuteChanged(); } } }
    public int IcsImportDays
    {
        get => _icsImportDays;
        set
        {
            if (SetProperty(ref _icsImportDays, Math.Clamp(value, 7, 180))) RefreshIcsPreview();
        }
    }
    public string FirmwarePath { get => _firmwarePath; private set => SetProperty(ref _firmwarePath, value); }
    public double FirmwareProgress { get => _firmwareProgress; private set => SetProperty(ref _firmwareProgress, value); }
    public string FirmwareStatus { get => _firmwareStatus; private set => SetProperty(ref _firmwareStatus, value); }
    public string PowerLockText => _powerLockEnabled ? "LVGL 高频锁：开启（点击关闭）" : "LVGL 高频锁：关闭（点击开启）";
    public string WeatherPingStatus { get => _weatherPingStatus; private set => SetProperty(ref _weatherPingStatus, value); }
    public string WeatherPingState { get => _weatherPingState; private set => SetProperty(ref _weatherPingState, value); }
    public string MqttPingStatus { get => _mqttPingStatus; private set => SetProperty(ref _mqttPingStatus, value); }
    public string MqttPingState { get => _mqttPingState; private set => SetProperty(ref _mqttPingState, value); }
    public string NtpPingStatus { get => _ntpPingStatus; private set => SetProperty(ref _ntpPingStatus, value); }
    public string NtpPingState { get => _ntpPingState; private set => SetProperty(ref _ntpPingState, value); }
    public bool IsWeatherPingTesting { get => _isWeatherPingTesting; private set { if (SetProperty(ref _isWeatherPingTesting, value)) RaisePingTestingChanged(); } }
    public bool IsMqttPingTesting { get => _isMqttPingTesting; private set { if (SetProperty(ref _isMqttPingTesting, value)) RaisePingTestingChanged(); } }
    public bool IsNtpPingTesting { get => _isNtpPingTesting; private set { if (SetProperty(ref _isNtpPingTesting, value)) RaisePingTestingChanged(); } }
    public bool IsAnyPingTesting => IsWeatherPingTesting || IsMqttPingTesting || IsNtpPingTesting;

    public void ApplyProfile(DeviceProfileSettings profile)
    {
        WriteProfile();
        _cachedDeviceSchedulesJson = string.Empty;
        _cachedDeviceSchedulesAt = DateTimeOffset.MinValue;
        _lastScheduleSignature = string.Empty;
        _profile = profile;
        HttpUrl = profile.HttpUrl;
        AdminToken = profile.AdminToken;
        WeatherHost = profile.WeatherHost;
        WeatherKey = profile.WeatherKey;
        WeatherLocation = profile.WeatherLocation;
        WeatherCity = profile.WeatherCity;
        WeatherIntervalMin = profile.WeatherIntervalMin;
        MqttHost = profile.MqttHost;
        MqttPort = profile.MqttPort;
        MqttTopic = profile.MqttTopic;
        MqttCommandTopic = profile.MqttCommandTopic;
        MqttResponseTopic = profile.MqttResponseTopic;
        MqttQueryIntervalMin = profile.MqttQueryIntervalMin;
        MqttUser = profile.MqttUser;
        MqttPassword = profile.MqttPassword;
        NtpServer1 = profile.NtpServer1;
        NtpServer2 = profile.NtpServer2;
        NtpServer3 = profile.NtpServer3;
        DeviceKimiEndpoint = profile.DeviceKimiEndpoint;
        DeviceKimiKey = profile.DeviceKimiKey;
        DeviceDeepSeekEndpoint = profile.DeviceDeepSeekEndpoint;
        DeviceDeepSeekKey = profile.DeviceDeepSeekKey;
        DeviceDeepSeekInitial = profile.DeviceDeepSeekInitial;
        DeviceQuotaIntervalMin = profile.DeviceQuotaIntervalMin;
        ClearWeatherKey = ClearMqttPassword = ClearDeviceKimiKey = ClearDeviceDeepSeekKey = false;
        WeatherPingStatus = MqttPingStatus = NtpPingStatus = "尚未测试";
        WeatherPingState = MqttPingState = NtpPingState = "idle";
        ConnectionText = "尚未连接";
        StatusDetail = "已切换本机配置档案，刷新后读取设备状态。";
        UpdateConnection();
    }

    public void WriteProfile()
    {
        _profile.HttpUrl = HttpUrl.Trim();
        _profile.AdminToken = AdminToken;
        _profile.WeatherHost = WeatherHost;
        _profile.WeatherKey = WeatherKey;
        _profile.WeatherLocation = WeatherLocation;
        _profile.WeatherCity = WeatherCity;
        _profile.WeatherIntervalMin = WeatherIntervalMin;
        _profile.MqttHost = MqttHost;
        _profile.MqttPort = MqttPort;
        _profile.MqttTopic = MqttTopic;
        _profile.MqttCommandTopic = MqttCommandTopic;
        _profile.MqttResponseTopic = MqttResponseTopic;
        _profile.MqttQueryIntervalMin = MqttQueryIntervalMin;
        _profile.MqttUser = MqttUser;
        _profile.MqttPassword = MqttPassword;
        _profile.NtpServer1 = NtpServer1;
        _profile.NtpServer2 = NtpServer2;
        _profile.NtpServer3 = NtpServer3;
        _profile.DeviceKimiEndpoint = DeviceKimiEndpoint;
        _profile.DeviceKimiKey = DeviceKimiKey;
        _profile.DeviceDeepSeekEndpoint = DeviceDeepSeekEndpoint;
        _profile.DeviceDeepSeekKey = DeviceDeepSeekKey;
        _profile.DeviceDeepSeekInitial = DeviceDeepSeekInitial;
        _profile.DeviceQuotaIntervalMin = DeviceQuotaIntervalMin;
    }

    private async Task RefreshAllAsync() => await RunExclusiveAsync(async () =>
    {
        await RefreshStateAsync();
        await LoadConfigCoreAsync();
        await RefreshSdCoreAsync();
        StatusDetail = "设备状态、服务配置和 SD 文件已刷新。";
    });

    private async Task RefreshStateSafelyAsync()
    {
        if (!AutoRefresh || IsBusy || _disposed)
        {
            return;
        }
        try { await RefreshStateAsync(); }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested) { }
    }

    private async Task RefreshStateAsync()
    {
        try
        {
            UpdateConnection();
            var state = await _client.GetStateAsync(_disposeCancellation.Token);
            ConnectionText = state.Wifi.State == "connected" ? "设备在线" : "设备可达 · Wi-Fi 未连接";
            ClockText = $"{state.Date} {state.Weekday}  {state.Time}  ·  运行 {state.UptimeSeconds / 3600}h {state.UptimeSeconds % 3600 / 60}m";
            WifiText = $"{state.Wifi.Ssid} · {state.Wifi.Ip} · {state.Wifi.Rssi} dBm · {(state.Wifi.NtpSynced ? "已校时" : "未校时")}";
            BatteryText = state.Power.Valid ? $"{state.Power.Percent:F0}% · {state.Power.Voltage:F2} V{(state.Power.Charging ? " · 充电中" : string.Empty)}" : "无电池数据";
            IndoorText = state.Indoor.Valid ? $"{state.Indoor.Temperature:F1} ℃ · 湿度 {state.Indoor.Humidity:F0}%" : "无传感器数据";
            WeatherText = state.Weather.Valid ? $"{state.Weather.Text} {state.Weather.Temperature:F1} ℃ · {state.Weather.City} · 预警 {state.Weather.Alerts}" : "等待天气数据";
            ElectricityText = state.Electricity.Valid ? $"{state.Electricity.Balance:F2} 度 · 用量 {state.Electricity.Usage:F1} · {(state.Electricity.Low ? "余额不足" : "正常")}" : "等待电费数据";
            ScheduleText = $"今日 {state.Schedule.Today} · 明日 {state.Schedule.Tomorrow} · 共 {state.Schedule.Total} 条";
            TriggerScheduleCacheRefreshIfNeeded(ScheduleText);
            UpdateUtodoStateFromSnapshot(state.Utodo);
            ServiceSummary = $"天气 {FormatService(state.Services.Weather)}  |  MQTT {FormatService(state.Services.Mqtt)}  |  NTP {FormatService(state.Services.Ntp)}";
            var core0 = state.TaskManager.Cores.ElementAtOrDefault(0)?.Percent ?? 0;
            var core1 = state.TaskManager.Cores.ElementAtOrDefault(1)?.Percent ?? 0;
            CpuSummary = $"核心 0 {core0:F1}% · 核心 1 {core1:F1}% · 主频 240 MHz · {(state.PowerModel.SaveMode ? "手动省电" : "正常模式")}";
            var memory = state.TaskManager.Memory;
            MemorySummary = $"内部 RAM {memory.InternalFreeKb:F0}/{memory.InternalTotalKb:F0} KB · 最大块 {memory.InternalLargestKb:F0} KB · PSRAM {memory.PsramFreeKb:F0}/{memory.PsramTotalKb:F0} KB";
            OtaPartitionText = $"运行分区 {state.Ota.Running} · 下次写入 {state.Ota.Next}";
            _latestTasks = state.TaskManager.Tasks;
            if (_isLogPageActive || Tasks.Count == 0)
            {
                ReplaceCollection(Tasks, _latestTasks);
            }
        }
        catch (Exception exception) when (exception is DeviceApiException or ArgumentException)
        {
            ConnectionText = "设备离线";
            if (!IsBusy)
            {
                StatusDetail = exception.Message;
            }
        }
    }

    private async Task SaveConfigAsync() => await RunExclusiveAsync(async () =>
    {
        await _client.SaveQuotaConfigAsync(new DeviceQuotaConfig
        {
            KimiEndpoint = DeviceKimiEndpoint,
            KimiKey = DeviceKimiKey,
            DeepSeekEndpoint = DeviceDeepSeekEndpoint,
            DeepSeekKey = DeviceDeepSeekKey,
            DeepSeekInitial = DeviceDeepSeekInitial,
            IntervalMin = DeviceQuotaIntervalMin
        }, ClearDeviceKimiKey, ClearDeviceDeepSeekKey, _disposeCancellation.Token);
        await _client.SaveConfigAsync(new DeviceConfig
        {
            Weather = new WeatherConfig { Host = WeatherHost, Key = WeatherKey, Location = WeatherLocation, City = WeatherCity, IntervalMin = WeatherIntervalMin },
            Mqtt = new MqttConfig
            {
                Host = MqttHost,
                Port = MqttPort,
                Topic = MqttTopic,
                CommandTopic = MqttCommandTopic,
                ResponseTopic = MqttResponseTopic,
                QueryIntervalMin = MqttQueryIntervalMin,
                User = MqttUser,
                Password = MqttPassword
            },
            Ntp = new NtpConfig { Server1 = NtpServer1, Server2 = NtpServer2, Server3 = NtpServer3 }
        }, ClearWeatherKey, ClearMqttPassword, _disposeCancellation.Token);
        if (ClearWeatherKey) WeatherKey = string.Empty;
        if (ClearMqttPassword) MqttPassword = string.Empty;
        if (ClearDeviceKimiKey) DeviceKimiKey = string.Empty;
        if (ClearDeviceDeepSeekKey) DeviceDeepSeekKey = string.Empty;
        ClearWeatherKey = ClearMqttPassword = ClearDeviceKimiKey = ClearDeviceDeepSeekKey = false;
        await LoadConfigCoreAsync();
        WriteProfile();
        ProfileUpdated?.Invoke(this, EventArgs.Empty);
        StatusDetail = "服务和额度配置已保存到设备，正在执行三项服务 Ping 测试…";
        await TestAllServicesPingCoreAsync(updateStatusDetail: false);
        StatusDetail = $"配置已保存并应用 · Ping：天气({FormatPingShort(WeatherPingState)}) / MQTT({FormatPingShort(MqttPingState)}) / NTP({FormatPingShort(NtpPingState)})";
    });

    private async Task LoadConfigCoreAsync()
    {
        var config = await _client.GetConfigAsync(_disposeCancellation.Token);
        WeatherHost = config.Weather.Host;
        WeatherLocation = config.Weather.Location;
        WeatherCity = config.Weather.City;
        WeatherIntervalMin = config.Weather.IntervalMin;
        _weatherKeySet = config.Weather.KeySet;
        MqttHost = config.Mqtt.Host;
        MqttPort = config.Mqtt.Port;
        MqttTopic = config.Mqtt.Topic;
        MqttCommandTopic = config.Mqtt.CommandTopic;
        MqttResponseTopic = config.Mqtt.ResponseTopic;
        MqttQueryIntervalMin = config.Mqtt.QueryIntervalMin;
        MqttUser = config.Mqtt.User;
        _mqttPasswordSet = config.Mqtt.PasswordSet;
        NtpServer1 = config.Ntp.Server1;
        NtpServer2 = config.Ntp.Server2;
        NtpServer3 = config.Ntp.Server3;
        var quota = await _client.GetQuotaConfigAsync(_disposeCancellation.Token);
        DeviceKimiEndpoint = quota.KimiEndpoint;
        DeviceDeepSeekEndpoint = quota.DeepSeekEndpoint;
        DeviceDeepSeekInitial = quota.DeepSeekInitial;
        DeviceQuotaIntervalMin = quota.IntervalMin;
        _deviceKimiKeySet = quota.KimiKeySet;
        _deviceDeepSeekKeySet = quota.DeepSeekKeySet;
        OnPropertyChanged(nameof(WeatherKeyStatus));
        OnPropertyChanged(nameof(MqttPasswordStatus));
        OnPropertyChanged(nameof(DeviceKimiKeyStatus));
        OnPropertyChanged(nameof(DeviceDeepSeekKeyStatus));
        await LoadUtodoConfigCoreAsync();
    }

    private async Task RefreshQuotaAsync() => await RunExclusiveAsync(async () =>
    {
        await _client.RefreshQuotaAsync(_disposeCancellation.Token);
        StatusDetail = "设备端额度查询已排队，结果稍后显示在设备额度页。";
    });

    private async Task TestWeatherPingAsync()
    {
        if (IsWeatherPingTesting || _disposed) return;
        IsWeatherPingTesting = true;
        WeatherPingState = "testing";
        WeatherPingStatus = "正在测试和风天气连通性…";
        try
        {
            var result = await _pingService.TestWeatherAsync(WeatherHost, WeatherLocation, WeatherKey, _disposeCancellation.Token);
            WeatherPingState = result.State;
            WeatherPingStatus = result.Summary;
            StatusDetail = $"和风天气 Ping：{result.Summary}";
        }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
        {
        }
        finally
        {
            IsWeatherPingTesting = false;
        }
    }

    private async Task TestMqttPingAsync()
    {
        if (IsMqttPingTesting || _disposed) return;
        IsMqttPingTesting = true;
        MqttPingState = "testing";
        MqttPingStatus = "正在测试 MQTT 连通性…";
        try
        {
            var result = await _pingService.TestMqttAsync(MqttHost, MqttPort, _disposeCancellation.Token);
            MqttPingState = result.State;
            MqttPingStatus = result.Summary;
            StatusDetail = $"MQTT Ping：{result.Summary}";
        }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
        {
        }
        finally
        {
            IsMqttPingTesting = false;
        }
    }

    private async Task TestNtpPingAsync()
    {
        if (IsNtpPingTesting || _disposed) return;
        IsNtpPingTesting = true;
        NtpPingState = "testing";
        NtpPingStatus = "正在测试 NTP 服务器…";
        try
        {
            var result = await _pingService.TestNtpAsync([NtpServer1, NtpServer2, NtpServer3], _disposeCancellation.Token);
            NtpPingState = result.State;
            NtpPingStatus = result.Summary;
            StatusDetail = $"NTP Ping：{result.Summary}";
        }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
        {
        }
        finally
        {
            IsNtpPingTesting = false;
        }
    }

    private async Task TestAllServicesPingCoreAsync(bool updateStatusDetail)
    {
        if (_disposed) return;
        if (updateStatusDetail)
        {
            StatusDetail = "正在并发测试和风天气、MQTT 与 NTP 连通性…";
        }

        await Task.WhenAll(TestWeatherPingAsync(), TestMqttPingAsync(), TestNtpPingAsync());

        if (updateStatusDetail)
        {
            StatusDetail = $"全部服务 Ping 完成：天气({FormatPingShort(WeatherPingState)}) / MQTT({FormatPingShort(MqttPingState)}) / NTP({FormatPingShort(NtpPingState)})";
        }
    }

    private void RaisePingTestingChanged()
    {
        OnPropertyChanged(nameof(IsAnyPingTesting));
        TestWeatherPingCommand?.RaiseCanExecuteChanged();
        TestMqttPingCommand?.RaiseCanExecuteChanged();
        TestNtpPingCommand?.RaiseCanExecuteChanged();
        TestAllServicesPingCommand?.RaiseCanExecuteChanged();
    }

    private static string FormatPingShort(string state) => state switch
    {
        "ok" => "正常",
        "warn" => "部分/鉴权异常",
        "error" => "失败",
        "testing" => "测试中",
        _ => "未测试"
    };

    private async Task RefreshSdAsync() => await RunExclusiveAsync(async () =>
    {
        await RefreshSdCoreAsync();
        StatusDetail = "SD 文件列表已刷新。";
    });

    private async Task RefreshSdCoreAsync()
    {
        var info = await _client.GetSdInfoAsync(_disposeCancellation.Token);
        SdStatus = info.Mounted
            ? $"已挂载 {info.Mount} · 已用 {FormatBytes(info.Used)} / {FormatBytes(info.Total)} · 剩余 {FormatBytes(info.Free)}{(info.Truncated ? " · 仅显示前64项" : string.Empty)}"
            : "SD 卡未挂载";
        ReplaceCollection(SdFiles, info.Files);
    }

    private async Task UploadSdFileAsync() => await RunExclusiveAsync(async () =>
    {
        var dialog = new OpenFileDialog();
        if (dialog.ShowDialog() != true) return;
        await _client.UploadSdFileAsync(Path.GetFileName(dialog.FileName), await File.ReadAllBytesAsync(dialog.FileName, _disposeCancellation.Token), _disposeCancellation.Token);
        await RefreshSdCoreAsync();
        StatusDetail = "文件已上传到 /sdcard/data。";
    });

    private async Task DownloadSdFileAsync() => await RunExclusiveAsync(async () =>
    {
        if (SelectedSdFile is null) return;
        var dialog = new SaveFileDialog { FileName = SelectedSdFile.Name };
        if (dialog.ShowDialog() != true) return;
        await File.WriteAllBytesAsync(dialog.FileName, await _client.DownloadSdFileAsync(SelectedSdFile.Name, _disposeCancellation.Token), _disposeCancellation.Token);
        StatusDetail = $"文件已下载到 {dialog.FileName}。";
    });

    private async Task DeleteSdFileAsync() => await RunExclusiveAsync(async () =>
    {
        if (SelectedSdFile is null || !Confirm("删除 SD 文件", $"确定永久删除 /sdcard/data/{SelectedSdFile.Name} 吗？")) return;
        await _client.DeleteSdFileAsync(SelectedSdFile.Name, _disposeCancellation.Token);
        await RefreshSdCoreAsync();
        StatusDetail = "SD 文件已删除。";
    });

    private async Task ReadLogsAsync(bool sdCard) => await RunExclusiveAsync(async () =>
    {
        await ReadLogsCoreAsync(sdCard);
        StatusDetail = sdCard ? "已读取 SD 运行日志。" : "已读取设备内存日志。";
    });

    private async Task SaveLogsAsync() => await RunExclusiveAsync(async () =>
    {
        var dialog = new SaveFileDialog { Filter = "日志|*.log|文本|*.txt", FileName = $"esp32-{DateTime.Now:yyyyMMdd-HHmmss}.log", AddExtension = true, DefaultExt = ".log" };
        if (dialog.ShowDialog() != true) return;
        await File.WriteAllTextAsync(dialog.FileName, Logs, _disposeCancellation.Token);
        StatusDetail = "日志已保存。";
    });

    private async Task DumpPowerStateAsync() => await RunExclusiveAsync(async () =>
    {
        await _client.DumpPowerStateAsync(_disposeCancellation.Token);
        Logs = await _client.GetLogsAsync(false, _disposeCancellation.Token);
        StatusDetail = "电源管理状态已输出到运行日志。";
    });

    private void SelectFirmware()
    {
        var dialog = new OpenFileDialog { Filter = "ESP32 应用固件|*.bin" };
        if (dialog.ShowDialog() == true)
        {
            FirmwarePath = dialog.FileName;
            FirmwareProgress = 0;
            FirmwareStatus = $"已选择 {Path.GetFileName(dialog.FileName)} · {new FileInfo(dialog.FileName).Length / 1024d:F0} KB";
        }
    }

    private async Task StartOtaAsync() => await RunExclusiveAsync(async () =>
    {
        if (!File.Exists(FirmwarePath)) throw new ArgumentException("请先选择有效的应用固件 .bin 文件。");
        if (!Confirm("上传并升级固件", "设备校验固件后会自动重启。升级期间请勿断电，是否继续？")) return;
        var progress = new Progress<double>(value => { FirmwareProgress = value; FirmwareStatus = $"上传中 {value:F0}%"; });
        var content = await File.ReadAllBytesAsync(FirmwarePath, _disposeCancellation.Token);
        await _client.UploadFirmwareAsync(content, progress, _disposeCancellation.Token);
        FirmwareProgress = 100;
        FirmwareStatus = "固件校验通过，设备正在重启到新分区。";
        StatusDetail = FirmwareStatus;
    });

    private async Task RebootAsync() => await RunExclusiveAsync(async () =>
    {
        if (!Confirm("重启设备", "确定立即重启 ESP32 Assistant 吗？")) return;
        try { await _client.RebootAsync(_disposeCancellation.Token); }
        catch (DeviceApiException) { }
        StatusDetail = "重启命令已发送，设备暂时离线属于正常现象。";
    });

    private async Task SetPowerSourceAsync(int mode)
    {
        await _client.SetPowerSourceAsync(mode, _disposeCancellation.Token);
        StatusDetail = "电源来源策略已更新。";
        await RefreshStateAsync();
    }

    private async Task RunPowerTestAsync(bool busy)
    {
        await _client.RunPowerTestAsync(busy, _disposeCancellation.Token);
        StatusDetail = busy ? "已启动核 1 满载测试 10 秒。" : "已启动仅持高频锁测试 10 秒。";
    }

    private async Task TogglePowerLockAsync() => await RunExclusiveAsync(async () =>
    {
        _powerLockEnabled = await _client.SetPowerLockAsync(!_powerLockEnabled, _disposeCancellation.Token);
        OnPropertyChanged(nameof(PowerLockText));
    });

    private async Task RunExclusiveAsync(Func<Task> action)
    {
        if (IsBusy || _disposed) return;
        IsBusy = true;
        try { await action(); }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested) { }
        catch (Exception exception) { StatusDetail = exception.Message; }
        finally { IsBusy = false; }
    }

    private void UpdateConnection()
    {
        try { _client.SetConnection(HttpUrl, AdminToken); }
        catch (ArgumentException) { }
    }

    public Task<DeviceVoiceConfig> GetDeviceVoiceConfigAsync(CancellationToken cancellationToken)
    {
        UpdateConnection();
        return _client.GetVoiceConfigAsync(cancellationToken);
    }

    public Task SaveDeviceVoiceConfigAsync(DeviceVoiceConfig config, bool clearApiKey, bool clearTtsKey, CancellationToken cancellationToken)
    {
        UpdateConnection();
        return _client.SaveVoiceConfigAsync(config, clearApiKey, clearTtsKey, cancellationToken);
    }

    public Task ClearDeviceVoiceHistoryAsync(CancellationToken cancellationToken)
    {
        UpdateConnection();
        return _client.ClearDeviceVoiceHistoryAsync(cancellationToken);
    }

    public Task TestDeviceWakeSoundAsync(CancellationToken cancellationToken)
    {
        UpdateConnection();
        return _client.TestDeviceWakeSoundAsync(cancellationToken);
    }

    private void RaiseBusyChanged()
    {
        RefreshCommand?.RaiseCanExecuteChanged();
        SaveConfigCommand?.RaiseCanExecuteChanged();
        RefreshQuotaCommand?.RaiseCanExecuteChanged();
        SelectIcsCommand?.RaiseCanExecuteChanged();
        PreviewDeviceIcsCommand?.RaiseCanExecuteChanged();
        UploadIcsCommand?.RaiseCanExecuteChanged();
        DownloadIcsCommand?.RaiseCanExecuteChanged();
        ImportIcsCommand?.RaiseCanExecuteChanged();
        RefreshSdCommand?.RaiseCanExecuteChanged();
        UploadSdFileCommand?.RaiseCanExecuteChanged();
        DownloadSdFileCommand?.RaiseCanExecuteChanged();
        DeleteSdFileCommand?.RaiseCanExecuteChanged();
        ReadLogsCommand?.RaiseCanExecuteChanged();
        ReadSdLogsCommand?.RaiseCanExecuteChanged();
        SaveLogsCommand?.RaiseCanExecuteChanged();
        DumpPowerStateCommand?.RaiseCanExecuteChanged();
        StartOtaCommand?.RaiseCanExecuteChanged();
        RebootCommand?.RaiseCanExecuteChanged();
        TogglePowerLockCommand?.RaiseCanExecuteChanged();
        RaiseCloudBusyChanged();
    }

    private static string FormatService(DeviceServiceStatus service) => !service.Attempted ? "未尝试" : service.Ok ? $"正常 {service.LatencyMs}ms" : $"异常 {service.Reason}";
    private static string FormatBytes(long bytes) => bytes >= 1024 * 1024 * 1024 ? $"{bytes / 1073741824d:F2} GB" : $"{bytes / 1048576d:F1} MB";
    private static bool Confirm(string title, string message) => MessageBox.Show(message, title, MessageBoxButton.YesNo, MessageBoxImage.Warning) == MessageBoxResult.Yes;
    private static void ReplaceCollection<T>(ObservableCollection<T> target, IEnumerable<T> values)
    {
        target.Clear();
        foreach (var value in values) target.Add(value);
    }

    public ValueTask DisposeAsync()
    {
        if (_disposed) return ValueTask.CompletedTask;
        _disposed = true;
        _stateTimer.Stop();
        _logTimer.Stop();
        _disposeCancellation.Cancel();
        WriteProfile();
        _client.Dispose();
        _pingService.Dispose();
        _scheduleCacheLock.Dispose();
        _disposeCancellation.Dispose();
        return ValueTask.CompletedTask;
    }
}
