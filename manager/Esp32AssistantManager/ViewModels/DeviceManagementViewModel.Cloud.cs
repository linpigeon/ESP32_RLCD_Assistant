using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class DeviceManagementViewModel
{
    private bool _utodoEnabled = true;
    private string _utodoServerUrl = string.Empty;
    private string _utodoUsername = string.Empty;
    private string _utodoPassword = string.Empty;
    private string _utodoToken = string.Empty;
    private bool _utodoTokenSet;
    private bool _clearUtodoToken;
    private string _utodoDeviceId = "--";
    private int _utodoIntervalMin = 5;
    private bool _utodoPushTts = true;
    private bool _utodoScheduleSync = true;
    private int _utodoDndStart = 23;
    private int _utodoDndEnd = 8;
    private string _utodoStatusSummary = "等待读取设备云同步状态…";
    private string _utodoSseBadgeText = "未知";
    private string _utodoViewModeText = "今日日程";

    private bool _proMorningEnabled = true;
    private int _proMorningHour = 8;
    private int _proMorningMin;
    private bool _proEveningEnabled = true;
    private int _proEveningHour = 22;
    private int _proEveningMin;
    private bool _proAlertWeather = true;
    private bool _proAlertElec = true;
    private int _proElecLowKwh = 15;
    private bool _proAlertBattery = true;
    private int _proBatteryLowPct = 15;
    private bool _proAlertIndoor;
    private bool _proTtsEnabled = true;
    private int _proDndStart = 23;
    private int _proDndEnd = 8;
    private string _proStatusSummary = "等待读取主动简报与异常告警状态…";

    public event EventHandler? UtodoPasswordCleared;

    public AsyncRelayCommand LoadUtodoConfigCommand { get; private set; } = null!;
    public AsyncRelayCommand LoginUtodoCommand { get; private set; } = null!;
    public AsyncRelayCommand SaveUtodoConfigCommand { get; private set; } = null!;
    public AsyncRelayCommand SyncUtodoCommand { get; private set; } = null!;
    public AsyncRelayCommand TestUtodoPushCommand { get; private set; } = null!;
    public AsyncRelayCommand<string> SetUtodoModeCommand { get; private set; } = null!;
    public AsyncRelayCommand SaveProactiveConfigCommand { get; private set; } = null!;
    public AsyncRelayCommand<string> TriggerProactiveCommand { get; private set; } = null!;

    public bool UtodoEnabled { get => _utodoEnabled; set => SetProperty(ref _utodoEnabled, value); }
    public string UtodoServerUrl { get => _utodoServerUrl; set => SetProperty(ref _utodoServerUrl, value); }
    public string UtodoUsername { get => _utodoUsername; set => SetProperty(ref _utodoUsername, value); }
    public string UtodoPassword { get => _utodoPassword; set => SetProperty(ref _utodoPassword, value); }
    public string UtodoToken { get => _utodoToken; set => SetProperty(ref _utodoToken, value); }
    public string UtodoTokenStatus => _utodoTokenSet ? "设备已绑定独立设备令牌（留空保持不变）" : "尚未绑定（输入 UniversityToDo 账号与密码即可一键登录绑定）";
    public bool ClearUtodoToken { get => _clearUtodoToken; set => SetProperty(ref _clearUtodoToken, value); }
    public string UtodoDeviceId { get => _utodoDeviceId; private set => SetProperty(ref _utodoDeviceId, value); }
    public int UtodoIntervalMin { get => _utodoIntervalMin; set => SetProperty(ref _utodoIntervalMin, Math.Clamp(value, 1, 120)); }
    public bool UtodoPushTts { get => _utodoPushTts; set => SetProperty(ref _utodoPushTts, value); }
    public bool UtodoScheduleSync { get => _utodoScheduleSync; set => SetProperty(ref _utodoScheduleSync, value); }
    public int UtodoDndStart { get => _utodoDndStart; set => SetProperty(ref _utodoDndStart, Math.Clamp(value, 0, 23)); }
    public int UtodoDndEnd { get => _utodoDndEnd; set => SetProperty(ref _utodoDndEnd, Math.Clamp(value, 0, 23)); }
    public string UtodoStatusSummary { get => _utodoStatusSummary; private set => SetProperty(ref _utodoStatusSummary, value); }
    public string UtodoSseBadgeText { get => _utodoSseBadgeText; private set => SetProperty(ref _utodoSseBadgeText, value); }
    public string UtodoViewModeText { get => _utodoViewModeText; private set => SetProperty(ref _utodoViewModeText, value); }

    public bool ProMorningEnabled { get => _proMorningEnabled; set => SetProperty(ref _proMorningEnabled, value); }
    public int ProMorningHour { get => _proMorningHour; set => SetProperty(ref _proMorningHour, Math.Clamp(value, 0, 23)); }
    public int ProMorningMin { get => _proMorningMin; set => SetProperty(ref _proMorningMin, Math.Clamp(value, 0, 59)); }
    public bool ProEveningEnabled { get => _proEveningEnabled; set => SetProperty(ref _proEveningEnabled, value); }
    public int ProEveningHour { get => _proEveningHour; set => SetProperty(ref _proEveningHour, Math.Clamp(value, 0, 23)); }
    public int ProEveningMin { get => _proEveningMin; set => SetProperty(ref _proEveningMin, Math.Clamp(value, 0, 59)); }
    public bool ProAlertWeather { get => _proAlertWeather; set => SetProperty(ref _proAlertWeather, value); }
    public bool ProAlertElec { get => _proAlertElec; set => SetProperty(ref _proAlertElec, value); }
    public int ProElecLowKwh { get => _proElecLowKwh; set => SetProperty(ref _proElecLowKwh, Math.Clamp(value, 0, 200)); }
    public bool ProAlertBattery { get => _proAlertBattery; set => SetProperty(ref _proAlertBattery, value); }
    public int ProBatteryLowPct { get => _proBatteryLowPct; set => SetProperty(ref _proBatteryLowPct, Math.Clamp(value, 5, 50)); }
    public bool ProAlertIndoor { get => _proAlertIndoor; set => SetProperty(ref _proAlertIndoor, value); }
    public bool ProTtsEnabled { get => _proTtsEnabled; set => SetProperty(ref _proTtsEnabled, value); }
    public int ProDndStart { get => _proDndStart; set => SetProperty(ref _proDndStart, Math.Clamp(value, 0, 23)); }
    public int ProDndEnd { get => _proDndEnd; set => SetProperty(ref _proDndEnd, Math.Clamp(value, 0, 23)); }
    public string ProStatusSummary { get => _proStatusSummary; private set => SetProperty(ref _proStatusSummary, value); }

    private void InitializeCloudFeatures()
    {
        LoadUtodoConfigCommand = new AsyncRelayCommand(LoadUtodoConfigAsync, () => !IsBusy);
        LoginUtodoCommand = new AsyncRelayCommand(LoginUtodoAsync, () => !IsBusy);
        SaveUtodoConfigCommand = new AsyncRelayCommand(SaveUtodoConfigAsync, () => !IsBusy);
        SyncUtodoCommand = new AsyncRelayCommand(SyncUtodoAsync, () => !IsBusy);
        TestUtodoPushCommand = new AsyncRelayCommand(TestUtodoPushAsync, () => !IsBusy);
        SetUtodoModeCommand = new AsyncRelayCommand<string>(SetUtodoModeAsync);
        SaveProactiveConfigCommand = new AsyncRelayCommand(SaveProactiveConfigAsync, () => !IsBusy);
        TriggerProactiveCommand = new AsyncRelayCommand<string>(TriggerProactiveAsync);
    }

    private void RaiseCloudBusyChanged()
    {
        LoadUtodoConfigCommand?.RaiseCanExecuteChanged();
        LoginUtodoCommand?.RaiseCanExecuteChanged();
        SaveUtodoConfigCommand?.RaiseCanExecuteChanged();
        SyncUtodoCommand?.RaiseCanExecuteChanged();
        TestUtodoPushCommand?.RaiseCanExecuteChanged();
        SaveProactiveConfigCommand?.RaiseCanExecuteChanged();
    }

    private void UpdateUtodoStateFromSnapshot(DeviceUtodoState u)
    {
        UtodoViewModeText = u.Mode switch
        {
            1 => "云端待办",
            2 => "整月日历",
            _ => "今日日程"
        };

        if (!u.Configured)
        {
            UtodoSseBadgeText = "未配对";
            UtodoStatusSummary = $"右栏：{UtodoViewModeText} · 尚未配对 UniversityToDo 云服务端";
            return;
        }

        UtodoSseBadgeText = u.SseOnline ? "SSE 在线" : "轮询模式";
        if (!u.Valid)
        {
            var err = string.IsNullOrWhiteSpace(u.LastError) ? "正在同步…" : u.LastError;
            UtodoStatusSummary = $"{UtodoSseBadgeText} · 右栏：{UtodoViewModeText} · {err}";
            return;
        }

        UtodoStatusSummary =
            $"{UtodoSseBadgeText} · 右栏：{UtodoViewModeText} · 待办 {u.TotalPending}（逾期 {u.Overdue} / 今日 {u.DueToday} / 3日内 {u.Due3Days}）· 云课表 {u.ScheduleCount} 条 · rev {u.ServerRev}";
    }

    private async Task LoadUtodoConfigCoreAsync()
    {
        try
        {
            var cfg = await _client.GetUtodoConfigAsync(_disposeCancellation.Token);
            UtodoEnabled = cfg.Enabled;
            UtodoServerUrl = cfg.ServerUrl;
            UtodoDeviceId = string.IsNullOrWhiteSpace(cfg.DeviceId) ? "--" : cfg.DeviceId;
            UtodoIntervalMin = cfg.IntervalMin;
            UtodoPushTts = cfg.PushTts;
            UtodoScheduleSync = cfg.ScheduleSync;
            UtodoDndStart = cfg.DndStart;
            UtodoDndEnd = cfg.DndEnd;
            _utodoTokenSet = cfg.TokenSet;
            UtodoToken = string.Empty;
            ClearUtodoToken = false;
            OnPropertyChanged(nameof(UtodoTokenStatus));
        }
        catch (DeviceApiException)
        {
            // 旧固件可能尚未包含 /api/utodo/config，不阻塞主刷新流程
        }
        await LoadProactiveConfigCoreAsync();
    }

    private async Task LoadProactiveConfigCoreAsync()
    {
        try
        {
            var p = await _client.GetProactiveConfigAsync(_disposeCancellation.Token);
            ProMorningEnabled = p.MorningEnabled;
            ProMorningHour = p.MorningHour;
            ProMorningMin = p.MorningMin;
            ProEveningEnabled = p.EveningEnabled;
            ProEveningHour = p.EveningHour;
            ProEveningMin = p.EveningMin;
            ProAlertWeather = p.AlertWeather;
            ProAlertElec = p.AlertElec;
            ProElecLowKwh = p.ElecLowKwh;
            ProAlertBattery = p.AlertBattery;
            ProBatteryLowPct = p.BatteryLowPct;
            ProAlertIndoor = p.AlertIndoor;
            ProTtsEnabled = p.TtsEnabled;
            ProDndStart = p.DndStart;
            ProDndEnd = p.DndEnd;
            var rt = p.Runtime ?? new DeviceProactiveRuntime();
            var morningTxt = rt.MorningDone ? "今日已播" : "待播";
            var eveningTxt = rt.EveningDone ? "今日已播" : "待播";
            ProStatusSummary = $"早安简报({ProMorningHour:00}:{ProMorningMin:00}) {morningTxt} · 晚间预告({ProEveningHour:00}:{ProEveningMin:00}) {eveningTxt} · 电费阈值 ≤{ProElecLowKwh}度 · 今日异常告警 {rt.AlertsToday} 次";
        }
        catch (DeviceApiException)
        {
            // 旧固件未包含 /api/proactive/config 时忽略
        }
    }

    private async Task LoadUtodoConfigAsync() => await RunExclusiveAsync(async () =>
    {
        UpdateConnection();
        await LoadUtodoConfigCoreAsync();
        await RefreshStateAsync();
        StatusDetail = "已读取设备云服务配置与同步状态。";
    });

    private async Task LoginUtodoAsync() => await RunExclusiveAsync(async () =>
    {
        if (string.IsNullOrWhiteSpace(UtodoServerUrl) ||
            string.IsNullOrWhiteSpace(UtodoUsername) ||
            string.IsNullOrEmpty(UtodoPassword))
        {
            throw new ArgumentException("请填写 Cloud Server 地址、账号和密码。");
        }

        UpdateConnection();
        if (string.IsNullOrWhiteSpace(UtodoDeviceId) || UtodoDeviceId == "--")
        {
            await LoadUtodoConfigCoreAsync();
        }

        var login = await _client.LoginUtodoCloudAsync(
            UtodoServerUrl,
            UtodoUsername,
            UtodoPassword,
            UtodoDeviceId,
            _disposeCancellation.Token);

        UtodoPassword = string.Empty;
        UtodoPasswordCleared?.Invoke(this, EventArgs.Empty);

        UtodoEnabled = true;
        await _client.SaveUtodoConfigAsync(new DeviceUtodoConfig
        {
            Enabled = true,
            ServerUrl = UtodoServerUrl,
            Token = login.Token,
            IntervalMin = UtodoIntervalMin,
            PushTts = UtodoPushTts,
            ScheduleSync = UtodoScheduleSync,
            DndStart = UtodoDndStart,
            DndEnd = UtodoDndEnd
        }, clearToken: false, _disposeCancellation.Token);

        await LoadUtodoConfigCoreAsync();
        var res = await _client.SyncUtodoAsync(_disposeCancellation.Token);
        await RefreshStateAsync();
        var accountLabel = string.IsNullOrWhiteSpace(login.DisplayName) ? login.UserId : $"{login.DisplayName} ({login.UserId})";
        StatusDetail = $"账号 {accountLabel} 登录并绑定成功：待办 {res.TotalPending} 项，云课表 {res.ScheduleCount} 条（rev {res.ServerRev}）。";
    });

    private async Task SaveUtodoConfigAsync() => await RunExclusiveAsync(async () =>
    {
        UpdateConnection();
        await _client.SaveUtodoConfigAsync(new DeviceUtodoConfig
        {
            Enabled = UtodoEnabled,
            ServerUrl = UtodoServerUrl,
            Token = UtodoToken,
            IntervalMin = UtodoIntervalMin,
            PushTts = UtodoPushTts,
            ScheduleSync = UtodoScheduleSync,
            DndStart = UtodoDndStart,
            DndEnd = UtodoDndEnd
        }, ClearUtodoToken, _disposeCancellation.Token);
        if (ClearUtodoToken) UtodoToken = string.Empty;
        ClearUtodoToken = false;
        await LoadUtodoConfigCoreAsync();
        await RefreshStateAsync();
        StatusDetail = "云同步、云课表与云推送配置已保存到设备并立即生效。";
    });

    private async Task SyncUtodoAsync() => await RunExclusiveAsync(async () =>
    {
        UpdateConnection();
        var res = await _client.SyncUtodoAsync(_disposeCancellation.Token);
        _cachedDeviceSchedulesAt = DateTimeOffset.MinValue;
        await RefreshStateAsync();
        StatusDetail = $"云端同步完成：待办 {res.TotalPending} 项（逾期 {res.Overdue} / 今日 {res.DueToday}），云课表 {res.ScheduleCount} 条（rev {res.ServerRev}）。";
    });

    private async Task TestUtodoPushAsync() => await RunExclusiveAsync(async () =>
    {
        UpdateConnection();
        await _client.TestUtodoPushAsync("云推送测试", "来自上位机管理中心的实时云推送测试提醒", _disposeCancellation.Token);
        StatusDetail = "已触发板端云推送测试弹窗（非免打扰时段将同步语音播报）。";
    });

    private async Task SetUtodoModeAsync(string? mode) => await RunExclusiveAsync(async () =>
    {
        var target = string.IsNullOrWhiteSpace(mode) ? "todo" : mode.Trim();
        UpdateConnection();
        await _client.SetUtodoModeAsync(target, _disposeCancellation.Token);
        await RefreshStateAsync();
        StatusDetail = $"已切换设备右栏视图为「{UtodoViewModeText}」。";
    });

    private async Task SaveProactiveConfigAsync() => await RunExclusiveAsync(async () =>
    {
        UpdateConnection();
        await _client.SaveProactiveConfigAsync(new DeviceProactiveConfig
        {
            MorningEnabled = ProMorningEnabled,
            MorningHour = ProMorningHour,
            MorningMin = ProMorningMin,
            EveningEnabled = ProEveningEnabled,
            EveningHour = ProEveningHour,
            EveningMin = ProEveningMin,
            AlertWeather = ProAlertWeather,
            AlertElec = ProAlertElec,
            ElecLowKwh = ProElecLowKwh,
            AlertBattery = ProAlertBattery,
            BatteryLowPct = ProBatteryLowPct,
            AlertIndoor = ProAlertIndoor,
            TtsEnabled = ProTtsEnabled,
            DndStart = ProDndStart,
            DndEnd = ProDndEnd
        }, _disposeCancellation.Token);
        await LoadProactiveConfigCoreAsync();
        StatusDetail = "主动语音简报与异常告警配置已保存到设备并立即生效。";
    });

    private async Task TriggerProactiveAsync(string? kind) => await RunExclusiveAsync(async () =>
    {
        var target = string.IsNullOrWhiteSpace(kind) ? "auto" : kind.Trim();
        UpdateConnection();
        var res = await _client.TriggerProactiveAsync(target, _disposeCancellation.Token);
        await LoadProactiveConfigCoreAsync();
        var label = target switch
        {
            "morning" => "早安简报",
            "evening" => "晚间预告",
            "test_alert" => "异常告警测试",
            _ => "语音简报"
        };
        StatusDetail = string.IsNullOrWhiteSpace(res.Text)
            ? $"已触发板端{label}。"
            : $"已触发{label}：{res.Text}";
    });
}
