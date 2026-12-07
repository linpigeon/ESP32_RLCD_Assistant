using System.Collections.ObjectModel;
using System.Globalization;
using System.IO;
using System.Text;
using System.Text.Json;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;
using Microsoft.Win32;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class DeviceManagementViewModel
{
    private readonly SemaphoreSlim _scheduleCacheLock = new(1, 1);
    private string _icsContent = string.Empty;
    private string _icsSourceText = "尚未选择 ICS 文件";
    private string _icsPreviewSummary = "选择 ICS 文件后显示日程预览";
    private string _cachedDeviceSchedulesJson = string.Empty;
    private DateTimeOffset _cachedDeviceSchedulesAt = DateTimeOffset.MinValue;
    private string _lastScheduleSignature = string.Empty;

    public ObservableCollection<IcsEventPreview> IcsEvents { get; } = [];
    public AsyncRelayCommand SelectIcsCommand { get; private set; } = null!;
    public AsyncRelayCommand PreviewDeviceIcsCommand { get; private set; } = null!;
    public string IcsSourceText { get => _icsSourceText; private set => SetProperty(ref _icsSourceText, value); }
    public string IcsPreviewSummary { get => _icsPreviewSummary; private set => SetProperty(ref _icsPreviewSummary, value); }

    private void InitializeCalendarFeatures()
    {
        SelectIcsCommand = new AsyncRelayCommand(SelectIcsAsync, () => !IsBusy);
        PreviewDeviceIcsCommand = new AsyncRelayCommand(PreviewDeviceIcsAsync, () => !IsBusy);
    }

    private async Task SelectIcsAsync()
    {
        var dialog = new OpenFileDialog { Filter = "iCalendar|*.ics|所有文件|*.*" };
        if (dialog.ShowDialog() != true) return;
        var bytes = await File.ReadAllBytesAsync(dialog.FileName, _disposeCancellation.Token);
        _icsContent = IcsPreviewService.DecodeIcsBytes(bytes);
        IcsSourceText = $"{dialog.FileName}（{FormatIcsSize(bytes.Length)}）";
        RefreshIcsPreview();
        StatusDetail = "ICS 已在本地解析预览，尚未修改设备。";
    }

    private void RefreshIcsPreview()
    {
        IcsEvents.Clear();
        if (string.IsNullOrWhiteSpace(_icsContent))
        {
            IcsPreviewSummary = "选择 ICS 文件后显示日程预览";
            return;
        }
        try
        {
            var result = IcsPreviewService.Parse(_icsContent, DateTime.Today, IcsImportDays);
            foreach (var item in result.Events) IcsEvents.Add(item);
            IcsPreviewSummary = $"预览 {result.Events.Count} 条日程" +
                (result.Warnings.Count > 0 ? $" · {result.Warnings.Count} 条警告：{string.Join("；", result.Warnings.Take(2))}" : string.Empty);
        }
        catch (Exception exception)
        {
            IcsPreviewSummary = $"ICS 解析失败：{exception.Message}";
        }
    }

    private async Task UploadIcsAsync() => await RunExclusiveAsync(async () =>
    {
        if (string.IsNullOrWhiteSpace(_icsContent)) throw new ArgumentException("请先选择需要上传的 ICS 文件。");
        UpdateConnection();
        await _client.UploadIcsAsync(Encoding.UTF8.GetBytes(_icsContent), _disposeCancellation.Token);
        StatusDetail = "ICS 已保存到设备 SD 卡；确认预览后可继续解析导入。";
    });

    private async Task PreviewDeviceIcsAsync() => await RunExclusiveAsync(async () =>
    {
        UpdateConnection();
        IcsSourceText = "正在从设备读取 /sdcard/calendar/calendar.ics…";
        try
        {
            var bytes = await _client.DownloadIcsAsync(_disposeCancellation.Token);
            _icsContent = IcsPreviewService.DecodeIcsBytes(bytes);
            IcsSourceText = $"设备 /sdcard/calendar/calendar.ics（{FormatIcsSize(bytes.Length)}）";
            RefreshIcsPreview();
            StatusDetail = $"已读取设备 ICS（{FormatIcsSize(bytes.Length)}）并生成本地预览。";
        }
        catch (Exception exception) when (exception is not OperationCanceledException)
        {
            _icsContent = string.Empty;
            IcsEvents.Clear();
            IcsSourceText = "读取设备 /sdcard/calendar/calendar.ics 失败";
            IcsPreviewSummary = $"读取设备 ICS 失败：{exception.Message}";
            throw;
        }
    });

    private async Task DownloadIcsAsync() => await RunExclusiveAsync(async () =>
    {
        var dialog = new SaveFileDialog { Filter = "iCalendar|*.ics", FileName = "calendar.ics", AddExtension = true, DefaultExt = ".ics" };
        if (dialog.ShowDialog() != true) return;
        UpdateConnection();
        try
        {
            var bytes = await _client.DownloadIcsAsync(_disposeCancellation.Token);
            await File.WriteAllBytesAsync(dialog.FileName, bytes, _disposeCancellation.Token);
            _icsContent = IcsPreviewService.DecodeIcsBytes(bytes);
            IcsSourceText = $"设备 /sdcard/calendar/calendar.ics（{FormatIcsSize(bytes.Length)}）→ {dialog.FileName}";
            RefreshIcsPreview();
            StatusDetail = "设备 ICS 原文件已下载并预览。";
        }
        catch (Exception exception) when (exception is not OperationCanceledException)
        {
            IcsPreviewSummary = $"下载设备 ICS 失败：{exception.Message}";
            throw;
        }
    });

    private async Task ImportIcsAsync() => await RunExclusiveAsync(async () =>
    {
        if (!Confirm("解析并覆盖日程", $"将解析设备 SD 卡中的 ICS，并覆盖全部日程（窗口 {IcsImportDays} 天）。设备会先自动备份，是否继续？")) return;
        UpdateConnection();
        await _client.ImportIcsAsync(IcsImportDays, _disposeCancellation.Token);
        StatusDetail = "ICS 解析导入完成，旧日程备份保留在 SD 卡。";
        _cachedDeviceSchedulesAt = DateTimeOffset.MinValue;
        await RefreshStateAsync();
    });

    private static string FormatIcsSize(long bytes) =>
        bytes >= 1024 * 1024 ? $"{bytes / 1048576d:F2} MB"
        : bytes >= 1024 ? $"{bytes / 1024d:F1} KB"
        : $"{bytes} B";

    public async Task<IReadOnlyList<string>> GetUpcomingScheduleLinesAsync(CancellationToken cancellationToken)
    {
        await RefreshCachedSchedulesIfStaleAsync(force: false, cancellationToken).ConfigureAwait(false);
        var today = DateTime.Today;
        var json = _cachedDeviceSchedulesJson;
        if (!string.IsNullOrWhiteSpace(json))
        {
            var fromDevice = FormatDeviceSchedulesForContext(json, today);
            if (fromDevice.Count > 0)
            {
                return fromDevice;
            }
        }

        IcsEventPreview[] previewSnapshot = [];
        var dispatcher = System.Windows.Application.Current?.Dispatcher;
        if (dispatcher is null || dispatcher.CheckAccess())
        {
            previewSnapshot = IcsEvents.ToArray();
        }
        else
        {
            await dispatcher.InvokeAsync(() => previewSnapshot = IcsEvents.ToArray());
        }

        return FormatIcsPreviewsForContext(previewSnapshot, today);
    }

    private void TriggerScheduleCacheRefreshIfNeeded(string scheduleSignature)
    {
        var changed = !string.Equals(_lastScheduleSignature, scheduleSignature, StringComparison.Ordinal);
        _lastScheduleSignature = scheduleSignature;
        if (!changed && DateTimeOffset.UtcNow - _cachedDeviceSchedulesAt < TimeSpan.FromMinutes(3))
        {
            return;
        }

        _ = Task.Run(async () =>
        {
            try
            {
                await RefreshCachedSchedulesIfStaleAsync(force: changed, _disposeCancellation.Token).ConfigureAwait(false);
            }
            catch
            {
            }
        });
    }

    private async Task RefreshCachedSchedulesIfStaleAsync(bool force, CancellationToken cancellationToken)
    {
        if (_disposed)
        {
            return;
        }

        if (!force && DateTimeOffset.UtcNow - _cachedDeviceSchedulesAt < TimeSpan.FromSeconds(60))
        {
            return;
        }

        if (!await _scheduleCacheLock.WaitAsync(0, cancellationToken).ConfigureAwait(false))
        {
            return;
        }

        try
        {
            if (!force && DateTimeOffset.UtcNow - _cachedDeviceSchedulesAt < TimeSpan.FromSeconds(60))
            {
                return;
            }

            UpdateConnection();
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken, _disposeCancellation.Token);
            timeout.CancelAfter(TimeSpan.FromMilliseconds(2500));
            var json = await _client.GetSchedulesAsync(timeout.Token).ConfigureAwait(false);
            if (!string.IsNullOrWhiteSpace(json))
            {
                _cachedDeviceSchedulesJson = json;
                _cachedDeviceSchedulesAt = DateTimeOffset.UtcNow;
            }
        }
        catch
        {
        }
        finally
        {
            _scheduleCacheLock.Release();
        }
    }

    public static IReadOnlyList<string> FormatIcsPreviewsForContext(
        IEnumerable<IcsEventPreview> events,
        DateTime today,
        int daysAhead = 14,
        int maxItems = 15)
    {
        var startDate = today.Date;
        var endDate = startDate.AddDays(daysAhead + 1);
        return events
            .Where(item => item.End >= startDate && item.Start < endDate)
            .OrderBy(item => item.Start)
            .Take(maxItems)
            .Select(item =>
            {
                var rel = FormatRelativeDateTag(item.Start.Date, startDate);
                var location = string.IsNullOrWhiteSpace(item.Location) ? string.Empty : $"（地点：{item.Location.Trim()}）";
                return $"{item.Start:yyyy-MM-dd}{rel} {item.TimeText} {item.Summary.Trim()}{location}";
            })
            .ToList();
    }

    public static IReadOnlyList<string> FormatDeviceSchedulesForContext(
        string json,
        DateTime today,
        int daysAhead = 14,
        int maxItems = 15)
    {
        if (string.IsNullOrWhiteSpace(json))
        {
            return [];
        }

        try
        {
            using var doc = JsonDocument.Parse(json);
            JsonElement arrayElement;
            if (doc.RootElement.ValueKind == JsonValueKind.Array)
            {
                arrayElement = doc.RootElement;
            }
            else if (doc.RootElement.ValueKind == JsonValueKind.Object &&
                     TryGetArrayProperty(doc.RootElement, out arrayElement, "items", "events", "schedules"))
            {
            }
            else
            {
                return [];
            }

            var startDate = today.Date;
            var endDate = startDate.AddDays(daysAhead);
            var dated = new List<(DateTime SortKey, string Line)>();
            var undated = new List<string>();

            foreach (var item in arrayElement.EnumerateArray())
            {
                if (item.ValueKind != JsonValueKind.Object)
                {
                    continue;
                }

                var title = GetFirstString(item, "title", "summary", "text", "name", "content");
                if (string.IsNullOrWhiteSpace(title))
                {
                    continue;
                }

                var location = GetFirstString(item, "location", "place", "room");
                var locationText = string.IsNullOrWhiteSpace(location) ? string.Empty : $"（地点：{location}）";
                var allDay = GetFirstBool(item, "all_day", "allDay", "allday");

                if (TryExtractDateTime(item, out var eventDate, out var timeText, allDay))
                {
                    if (eventDate.Date < startDate || eventDate.Date > endDate)
                    {
                        continue;
                    }

                    var rel = FormatRelativeDateTag(eventDate.Date, startDate);
                    var displayTime = string.IsNullOrWhiteSpace(timeText) ? (allDay ? "全天" : string.Empty) : timeText;
                    var timePart = string.IsNullOrEmpty(displayTime) ? string.Empty : $" {displayTime}";
                    dated.Add((eventDate, $"{eventDate:yyyy-MM-dd}{rel}{timePart} {title}{locationText}"));
                }
                else
                {
                    var rawDate = GetFirstString(item, "date", "day", "start");
                    var rawTime = GetFirstString(item, "time", "start_time");
                    var prefix = string.Join(" ", new[] { rawDate, rawTime }.Where(s => !string.IsNullOrWhiteSpace(s)));
                    undated.Add(string.IsNullOrEmpty(prefix) ? $"{title}{locationText}" : $"{prefix} {title}{locationText}");
                }
            }

            if (dated.Count > 0)
            {
                return dated
                    .OrderBy(entry => entry.SortKey)
                    .Take(maxItems)
                    .Select(entry => entry.Line)
                    .ToList();
            }

            return undated.Take(maxItems).ToList();
        }
        catch (JsonException)
        {
            return [];
        }
    }

    private static bool TryGetArrayProperty(JsonElement obj, out JsonElement array, params string[] names)
    {
        foreach (var name in names)
        {
            if (obj.TryGetProperty(name, out var prop) && prop.ValueKind == JsonValueKind.Array)
            {
                array = prop;
                return true;
            }
        }
        array = default;
        return false;
    }

    private static string GetFirstString(JsonElement obj, params string[] names)
    {
        foreach (var name in names)
        {
            if (obj.TryGetProperty(name, out var prop))
            {
                if (prop.ValueKind == JsonValueKind.String)
                {
                    var text = prop.GetString()?.Trim();
                    if (!string.IsNullOrEmpty(text))
                    {
                        return text;
                    }
                }
                else if (prop.ValueKind == JsonValueKind.Number)
                {
                    return prop.GetRawText();
                }
            }
        }
        return string.Empty;
    }

    private static bool GetFirstBool(JsonElement obj, params string[] names)
    {
        foreach (var name in names)
        {
            if (obj.TryGetProperty(name, out var prop))
            {
                if (prop.ValueKind == JsonValueKind.True) return true;
                if (prop.ValueKind == JsonValueKind.False) return false;
                if (prop.ValueKind == JsonValueKind.Number && prop.TryGetInt32(out var num)) return num != 0;
            }
        }
        return false;
    }

    private static bool TryExtractDateTime(JsonElement item, out DateTime sortDateTime, out string timeText, bool allDay)
    {
        sortDateTime = default;
        timeText = string.Empty;

        var dateStr = GetFirstString(item, "date", "day", "start_date", "startDate", "ymd");
        var startTimeStr = GetFirstString(item, "time", "start_time", "startTime");
        var endTimeStr = GetFirstString(item, "end_time", "endTime");

        DateTime baseDate = default;
        var hasDate = false;
        if (!string.IsNullOrEmpty(dateStr))
        {
            hasDate = TryParseDateOnly(dateStr, out baseDate);
        }
        else if (item.TryGetProperty("year", out var yEl) && yEl.TryGetInt32(out var y) &&
                 item.TryGetProperty("month", out var mEl) && mEl.TryGetInt32(out var m) &&
                 item.TryGetProperty("day", out var dEl) && dEl.TryGetInt32(out var d) &&
                 y >= 2000 && m is >= 1 and <= 12 && d is >= 1 and <= 31)
        {
            try
            {
                baseDate = new DateTime(y, m, d);
                hasDate = true;
            }
            catch (ArgumentOutOfRangeException)
            {
            }
        }

        if (!hasDate)
        {
            var isoStart = GetFirstString(item, "start", "dtstart", "begin");
            if (DateTime.TryParse(isoStart, CultureInfo.InvariantCulture, DateTimeStyles.AssumeLocal, out var parsedStart))
            {
                baseDate = parsedStart.Date;
                hasDate = true;
                if (string.IsNullOrEmpty(startTimeStr) && !allDay && (parsedStart.Hour != 0 || parsedStart.Minute != 0))
                {
                    startTimeStr = parsedStart.ToString("HH:mm");
                }
            }
            var isoEnd = GetFirstString(item, "end", "dtend");
            if (string.IsNullOrEmpty(endTimeStr) &&
                DateTime.TryParse(isoEnd, CultureInfo.InvariantCulture, DateTimeStyles.AssumeLocal, out var parsedEnd) &&
                !allDay && (parsedEnd.Hour != 0 || parsedEnd.Minute != 0))
            {
                endTimeStr = parsedEnd.ToString("HH:mm");
            }
        }

        if (!hasDate)
        {
            return false;
        }

        if (string.IsNullOrEmpty(startTimeStr) &&
            item.TryGetProperty("hour", out var hEl) && hEl.TryGetInt32(out var hour) && hour is >= 0 and <= 23)
        {
            var minute = item.TryGetProperty("minute", out var minEl) && minEl.TryGetInt32(out var min) && min is >= 0 and <= 59 ? min : 0;
            startTimeStr = $"{hour:D2}:{minute:D2}";
        }
        else if (string.IsNullOrEmpty(startTimeStr) &&
                 item.TryGetProperty("hhmm", out var hhmmEl) && hhmmEl.TryGetInt32(out var hhmm) && hhmm is >= 0 and <= 2359)
        {
            startTimeStr = $"{hhmm / 100:D2}:{hhmm % 100:D2}";
        }

        if (allDay)
        {
            sortDateTime = baseDate;
            timeText = "全天";
            return true;
        }

        if (TimeSpan.TryParse(startTimeStr, CultureInfo.InvariantCulture, out var startTs))
        {
            sortDateTime = baseDate.Add(startTs);
            timeText = !string.IsNullOrEmpty(endTimeStr) && TimeSpan.TryParse(endTimeStr, CultureInfo.InvariantCulture, out var endTs)
                ? $"{startTs:hh\\:mm}-{endTs:hh\\:mm}"
                : $"{startTs:hh\\:mm}";
        }
        else
        {
            sortDateTime = baseDate;
            timeText = startTimeStr;
        }

        return true;
    }

    private static bool TryParseDateOnly(string text, out DateTime date)
    {
        string[] formats = ["yyyy-MM-dd", "yyyy/MM/dd", "yyyyMMdd", "yyyy-M-d", "yyyy/M/d"];
        if (DateTime.TryParseExact(text.Trim(), formats, CultureInfo.InvariantCulture, DateTimeStyles.None, out date))
        {
            date = date.Date;
            return true;
        }
        if (DateTime.TryParse(text.Trim(), CultureInfo.InvariantCulture, DateTimeStyles.AssumeLocal, out date))
        {
            date = date.Date;
            return true;
        }
        return false;
    }

    private static string FormatRelativeDateTag(DateTime date, DateTime today)
    {
        var diff = (date.Date - today.Date).Days;
        return diff switch
        {
            0 => "（今天）",
            1 => "（明天）",
            2 => "（后天）",
            _ => string.Empty
        };
    }
}
