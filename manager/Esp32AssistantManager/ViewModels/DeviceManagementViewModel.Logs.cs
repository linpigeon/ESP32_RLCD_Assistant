using System.Windows.Threading;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class DeviceManagementViewModel
{
    private readonly DispatcherTimer _logTimer = new() { Interval = TimeSpan.FromMilliseconds(2500) };
    private bool _isLogPageActive;
    private bool _logRefreshInProgress;
    private bool _useSdLog;
    private bool _autoLogRefresh = true;
    private bool _autoScrollLogs = true;
    private string _logFilter = string.Empty;
    private string _lastLogRefreshText = "尚未读取";
    private string _logRefreshStatus = "打开页面后自动读取设备日志";

    public RelayCommand ClearLogsCommand { get; private set; } = null!;
    public bool UseSdLog
    {
        get => _useSdLog;
        set
        {
            if (SetProperty(ref _useSdLog, value))
            {
                OnPropertyChanged(nameof(LogSourceText));
                OnPropertyChanged(nameof(SelectedLogSourceIndex));
                if (_isLogPageActive) _ = RefreshLogsSafelyAsync();
            }
        }
    }
    public int SelectedLogSourceIndex
    {
        get => UseSdLog ? 1 : 0;
        set => UseSdLog = value == 1;
    }
    public string LogSourceText => UseSdLog ? "SD 卡日志" : "设备内存日志";
    public bool AutoLogRefresh { get => _autoLogRefresh; set => SetProperty(ref _autoLogRefresh, value); }
    public bool AutoScrollLogs { get => _autoScrollLogs; set => SetProperty(ref _autoScrollLogs, value); }
    public string LogFilter
    {
        get => _logFilter;
        set
        {
            if (SetProperty(ref _logFilter, value)) OnPropertyChanged(nameof(FilteredLogs));
        }
    }
    public string FilteredLogs => FilterLogText(Logs, LogFilter);
    public string LastLogRefreshText { get => _lastLogRefreshText; private set => SetProperty(ref _lastLogRefreshText, value); }
    public string LogRefreshStatus { get => _logRefreshStatus; private set => SetProperty(ref _logRefreshStatus, value); }

    public static string FilterLogText(string logs, string filter)
    {
        if (string.IsNullOrWhiteSpace(filter)) return logs;
        return string.Join(Environment.NewLine,
            logs.ReplaceLineEndings("\n").Split('\n')
                .Where(line => line.Contains(filter.Trim(), StringComparison.OrdinalIgnoreCase)));
    }

    private void InitializeLogFeatures()
    {
        ClearLogsCommand = new RelayCommand(() =>
        {
            Logs = string.Empty;
            LogRefreshStatus = "已清空本机显示，设备日志未修改";
        });
        _logTimer.Tick += async (_, _) => await RefreshLogsSafelyAsync();
    }

    public void SetLogPageActive(bool active)
    {
        _isLogPageActive = active;
        if (active)
        {
            if (_latestTasks.Count > 0)
            {
                ReplaceCollection(Tasks, _latestTasks);
            }
            if (!_disposed && !_logTimer.IsEnabled)
            {
                _logTimer.Start();
            }
            _ = RefreshLogsSafelyAsync();
        }
        else
        {
            _logTimer.Stop();
        }
    }

    private async Task RefreshLogsSafelyAsync()
    {
        if (!_isLogPageActive || !AutoLogRefresh || IsBusy || _logRefreshInProgress || _disposed) return;
        _logRefreshInProgress = true;
        try
        {
            await ReadLogsCoreAsync(UseSdLog);
        }
        catch (Exception exception)
        {
            LogRefreshStatus = $"刷新失败：{exception.Message}";
        }
        finally
        {
            _logRefreshInProgress = false;
        }
    }

    private async Task ReadLogsCoreAsync(bool sdCard)
    {
        var text = await _client.GetLogsAsync(sdCard, _disposeCancellation.Token);
        Logs = text;
        LastLogRefreshText = $"最近刷新 {DateTime.Now:HH:mm:ss}";
        LogRefreshStatus = $"{LogSourceText} · {text.ReplaceLineEndings("\n").Split('\n').Length} 行";
    }
}
