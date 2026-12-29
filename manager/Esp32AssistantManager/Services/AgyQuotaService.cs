using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace Esp32AssistantManager.Services;

public sealed record AgyQuotaSnapshot(
    double? PrimaryRemainingPercent,
    DateTimeOffset? PrimaryResetAt,
    double? FiveHourRemainingPercent,
    DateTimeOffset? FiveHourResetAt,
    string ModelName,
    string PlanTier,
    string Source,
    DateTimeOffset UpdatedAt);

/// <summary>
/// 合规的 Google Antigravity (AGY) 额度采集服务：
/// 1) 首选被动接收官方 agy CLI statusLine 写入的本地 JSON 快照（零额外云端请求、零轮询）；
/// 2) 仅在用户手动触发时调用一次未修改的官方 `agy -p /usage --output-format json`；
/// 3) 严禁读取或复用 AGY OAuth Token，严禁探测未公开的本地 language_server RPC。
/// </summary>
public sealed class AgyQuotaService : IDisposable
{
    private static readonly IReadOnlyDictionary<string, string> AgyQueryEnvironment =
        new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase)
        {
            // 官方禁用 agy 自动更新检查（每 15 分钟会拉起后台更新子/孙进程导致 Windows Terminal 闪窗）
            ["AGY_CLI_DISABLE_AUTO_UPDATE"] = "true"
        };

    private readonly string _dataDir;
    private readonly string _statusFilePath;
    private readonly string _bridgeScriptPath;
    private readonly string _agySettingsPath;
    private FileSystemWatcher? _watcher;
    private Action<AgyQuotaSnapshot>? _onUpdated;
    private long _lastReadTicks;
    private bool _disposed;

    public AgyQuotaService(string? dataDir = null, string? agySettingsPath = null)
    {
        _dataDir = string.IsNullOrWhiteSpace(dataDir)
            ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Esp32AssistantManager")
            : dataDir;
        _statusFilePath = Path.Combine(_dataDir, "agy_status.json");
        _bridgeScriptPath = Path.Combine(_dataDir, "agy-statusline-bridge.ps1");
        _agySettingsPath = string.IsNullOrWhiteSpace(agySettingsPath)
            ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".gemini", "antigravity-cli", "settings.json")
            : agySettingsPath;
    }

    public string StatusFilePath => _statusFilePath;
    public string BridgeScriptPath => _bridgeScriptPath;
    public string AgySettingsPath => _agySettingsPath;

    public void StartWatching(Action<AgyQuotaSnapshot> onUpdated)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        _onUpdated = onUpdated;
        Directory.CreateDirectory(_dataDir);

        TryEmitFromStatusFile();

        _watcher?.Dispose();
        _watcher = new FileSystemWatcher(_dataDir, Path.GetFileName(_statusFilePath))
        {
            NotifyFilter = NotifyFilters.LastWrite | NotifyFilters.CreationTime | NotifyFilters.FileName | NotifyFilters.Size,
            EnableRaisingEvents = true
        };
        _watcher.Changed += OnStatusFileChanged;
        _watcher.Created += OnStatusFileChanged;
        _watcher.Renamed += OnStatusFileChanged;
    }

    private void OnStatusFileChanged(object sender, FileSystemEventArgs e)
    {
        var nowTicks = DateTimeOffset.UtcNow.Ticks;
        var prev = Interlocked.Exchange(ref _lastReadTicks, nowTicks);
        if (nowTicks - prev < TimeSpan.FromMilliseconds(250).Ticks)
        {
            return;
        }

        _ = Task.Run(async () =>
        {
            await Task.Delay(120).ConfigureAwait(false);
            TryEmitFromStatusFile();
        });
    }

    public AgyQuotaSnapshot? TryLoadCachedSnapshot()
    {
        if (!File.Exists(_statusFilePath))
        {
            return null;
        }

        try
        {
            var json = File.ReadAllText(_statusFilePath, Encoding.UTF8);
            var mtime = new DateTimeOffset(File.GetLastWriteTimeUtc(_statusFilePath), TimeSpan.Zero);
            return ParseAgyJson(json, mtime, "AGY statusLine");
        }
        catch (Exception)
        {
            return null;
        }
    }

    private void TryEmitFromStatusFile()
    {
        var snapshot = TryLoadCachedSnapshot();
        if (snapshot is not null && (snapshot.PrimaryRemainingPercent.HasValue || snapshot.FiveHourRemainingPercent.HasValue))
        {
            _onUpdated?.Invoke(snapshot);
        }
    }

    /// <summary>
    /// 安装官方 agy CLI 支持的 statusLine 桥接脚本，并安全合并至 ~/.gemini/antigravity-cli/settings.json。
    /// 仅被动接收 agy 每次正常交互推给 statusLine 的 JSON，不发起任何额外网络请求。
    /// </summary>
    public string InstallStatusLineBridge()
    {
        Directory.CreateDirectory(_dataDir);

        var escapedStatusPath = _statusFilePath.Replace("'", "''");
        var script = $$"""
            # Official Google Antigravity CLI (agy) statusLine passive bridge
            # Writes the official statusLine JSON payload from stdin to local cache for ESP32 Assistant Manager.
            # Zero extra cloud requests, zero OAuth token access, zero polling.
            $ErrorActionPreference = 'SilentlyContinue'
            $raw = [Console]::In.ReadToEnd()
            if ([string]::IsNullOrWhiteSpace($raw)) { exit 0 }

            $target = '{{escapedStatusPath}}'
            $tmp = "$target.tmp"
            [System.IO.File]::WriteAllText($tmp, $raw, [System.Text.UTF8Encoding]::new($false))
            Move-Item -Force -Path $tmp -Destination $target

            try {
                $obj = $raw | ConvertFrom-Json
                $model = if ($obj.model -and $obj.model.display_name) { $obj.model.display_name } elseif ($obj.model -and $obj.model.id) { $obj.model.id } else { 'AGY' }
                $pctText = ''
                if ($obj.quota -and $null -ne $obj.quota.remaining_fraction) {
                    $pct = [math]::Round([double]$obj.quota.remaining_fraction * 100.0)
                    $pctText = " | Quota $pct%"
                }
                Write-Output "$model$pctText"
            } catch {
                Write-Output 'AGY'
            }
            """;
        File.WriteAllText(_bridgeScriptPath, script, new UTF8Encoding(false));

        var settingsDir = Path.GetDirectoryName(_agySettingsPath);
        if (!string.IsNullOrWhiteSpace(settingsDir))
        {
            Directory.CreateDirectory(settingsDir);
        }

        JsonObject root;
        if (File.Exists(_agySettingsPath))
        {
            var existing = File.ReadAllText(_agySettingsPath, Encoding.UTF8);
            root = string.IsNullOrWhiteSpace(existing)
                ? new JsonObject()
                : JsonNode.Parse(existing)?.AsObject()
                  ?? throw new InvalidOperationException("~/.gemini/antigravity-cli/settings.json 根节点不是 JSON 对象。");
        }
        else
        {
            root = new JsonObject();
        }

        var command = $"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File \"{_bridgeScriptPath}\"";
        root["statusLine"] = new JsonObject
        {
            ["type"] = "command",
            ["command"] = command
        };

        var formatted = root.ToJsonString(new JsonSerializerOptions { WriteIndented = true });
        var tempSettings = _agySettingsPath + ".tmp";
        File.WriteAllText(tempSettings, formatted, new UTF8Encoding(false));
        File.Move(tempSettings, _agySettingsPath, overwrite: true);

        return $"已生成桥接脚本并写入 {_agySettingsPath}；正常使用 agy CLI 时将自动被动同步 Gemini 额度。";
    }

    /// <summary>
    /// 手动按需调用一次官方未修改的 `agy -p /usage --output-format json`（不用于后台定时轮询）。
    /// </summary>
    public async Task<AgyQuotaSnapshot> QueryUsageOnceAsync(string agyExecutable, CancellationToken cancellationToken = default)
    {
        var exe = ResolveAgyExecutable(agyExecutable);
        if (exe.IndexOfAny(['\r', '\n', '&', '|', ';', '>', '<']) >= 0)
        {
            throw new ArgumentException("AGY CLI 路径包含非法字符。");
        }

        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeoutCts.CancelAfter(TimeSpan.FromSeconds(15));
        Directory.CreateDirectory(_dataDir);

        HiddenProcessResult runResult;
        try
        {
            // 优先使用官方轻量子命令 `agy usage --json`（不启动完整对话会话与工作区 Hook/MCP），
            // 并以 DETACHED_PROCESS + 隐藏桌面 + AGY_CLI_DISABLE_AUTO_UPDATE=true 运行，
            // 避免 conhost.exe 与 15 分钟自动更新子进程触发终端闪窗。
            runResult = await HiddenProcessRunner.RunAsync(
                exe,
                ["usage", "--json"],
                timeoutCts.Token,
                workingDirectory: _dataDir,
                detachedProcess: true,
                environmentOverrides: AgyQueryEnvironment).ConfigureAwait(false);

            if (runResult.ExitCode != 0 && LooksLikeUnsupportedUsageSubcommand(runResult))
            {
                runResult = await HiddenProcessRunner.RunAsync(
                    exe,
                    ["-p", "/usage", "--output-format", "json"],
                    timeoutCts.Token,
                    workingDirectory: _dataDir,
                    detachedProcess: true,
                    environmentOverrides: AgyQueryEnvironment).ConfigureAwait(false);
            }
        }
        catch (Win32Exception exception)
        {
            throw new QuotaServiceException(
                $"本机未找到官方 agy CLI（{exe}）。请先安装 Google Antigravity CLI，或使用 statusLine 桥接文件。",
                exception);
        }
        catch (OperationCanceledException exception) when (!cancellationToken.IsCancellationRequested)
        {
            throw new QuotaServiceException("调用官方 agy usage 超时（15 秒）。", exception);
        }

        var stdout = runResult.StandardOutput;
        var stderr = runResult.StandardError;
        if (runResult.ExitCode != 0)
        {
            var detail = string.IsNullOrWhiteSpace(stderr) ? stdout : stderr;
            detail = detail.ReplaceLineEndings(" ").Trim();
            throw new QuotaServiceException(
                $"官方 agy /usage 返回退出码 {runResult.ExitCode}：{detail[..Math.Min(detail.Length, 180)]}");
        }

        var now = DateTimeOffset.Now;
        var snapshot = ParseAgyJson(stdout, now, "AGY /usage")
            ?? throw new QuotaServiceException("未在 agy /usage 输出中解析到 Gemini 配额字段。");

        try
        {
            Directory.CreateDirectory(_dataDir);
            var tmp = _statusFilePath + ".tmp";
            File.WriteAllText(tmp, stdout, new UTF8Encoding(false));
            File.Move(tmp, _statusFilePath, overwrite: true);
        }
        catch
        {
            // 缓存写入失败不影响本次结果
        }

        return snapshot;
    }

    public static AgyQuotaSnapshot? ParseAgyJson(string rawJson, DateTimeOffset referenceTime, string source = "AGY")
    {
        if (string.IsNullOrWhiteSpace(rawJson))
        {
            return null;
        }

        var trimmed = ExtractJsonPayload(rawJson);
        if (trimmed is null)
        {
            return null;
        }

        using var doc = JsonDocument.Parse(trimmed);
        var root = doc.RootElement;
        if (root.ValueKind != JsonValueKind.Object)
        {
            return null;
        }

        var modelName = ReadModelName(root);
        var planTier = ReadString(root, "plan_tier", "planTier", "tier") ?? string.Empty;

        double? primaryPct = null;
        DateTimeOffset? primaryReset = null;
        double? fiveHourPct = null;
        DateTimeOffset? fiveHourReset = null;

        // 0) 官方 `agy -p /usage --output-format json` 真实结构：command.data.groups[].buckets[]
        if (TryGetPropertyIgnoreCase(root, "command", out var cmdEl) && cmdEl.ValueKind == JsonValueKind.Object &&
            TryGetPropertyIgnoreCase(cmdEl, "data", out var dataEl) && dataEl.ValueKind == JsonValueKind.Object)
        {
            ExtractGroupsContainer(dataEl, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);
        }
        ExtractGroupsContainer(root, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);

        // 1) 官方 statusLine 常见结构：{ "quota": { "remaining_fraction": 0.82, "reset_time": "...", "reset_in_seconds": 14400 } }
        if (TryGetPropertyIgnoreCase(root, "quota", out var quotaEl))
        {
            if (quotaEl.ValueKind == JsonValueKind.Object)
            {
                ExtractQuotaBuckets(quotaEl, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);
            }
            else if (quotaEl.ValueKind == JsonValueKind.Array)
            {
                ExtractQuotaArray(quotaEl, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);
            }
        }

        // 2) 官方 /usage JSON 结构（buckets / pools / quotas / models / usages / gemini）
        foreach (var arrayName in new[] { "buckets", "pools", "quotas", "models", "usages", "quota_buckets", "quotaBuckets" })
        {
            if (TryGetPropertyIgnoreCase(root, arrayName, out var arrEl))
            {
                if (arrEl.ValueKind == JsonValueKind.Array)
                {
                    ExtractQuotaArray(arrEl, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);
                }
                else if (arrEl.ValueKind == JsonValueKind.Object)
                {
                    ExtractQuotaBuckets(arrEl, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);
                }
            }
        }

        if (TryGetPropertyIgnoreCase(root, "gemini", out var geminiEl) && geminiEl.ValueKind == JsonValueKind.Object)
        {
            ExtractQuotaBuckets(geminiEl, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);
        }

        if (!primaryPct.HasValue && !fiveHourPct.HasValue)
        {
            var direct = ReadSingleQuotaEntry(root, referenceTime);
            if (direct.Percent.HasValue)
            {
                primaryPct = direct.Percent;
                primaryReset = direct.ResetAt;
            }
        }

        if (!primaryPct.HasValue && !fiveHourPct.HasValue)
        {
            return null;
        }

        if (!primaryPct.HasValue && fiveHourPct.HasValue)
        {
            primaryPct = fiveHourPct;
            primaryReset = fiveHourReset;
            fiveHourPct = null;
            fiveHourReset = null;
        }

        return new AgyQuotaSnapshot(
            primaryPct,
            primaryReset,
            fiveHourPct,
            fiveHourReset,
            modelName,
            planTier,
            source,
            referenceTime);
    }

    public static string ResolveAgyExecutable(string? configured)
    {
        var raw = string.IsNullOrWhiteSpace(configured) ? "agy" : configured.Trim();
        if (!string.Equals(raw, "agy", StringComparison.OrdinalIgnoreCase) &&
            !string.Equals(raw, "agy.exe", StringComparison.OrdinalIgnoreCase))
        {
            return raw;
        }

        var defaultPath = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "agy", "bin", "agy.exe");
        return File.Exists(defaultPath) ? defaultPath : raw;
    }

    private static bool LooksLikeUnsupportedUsageSubcommand(HiddenProcessResult result)
    {
        var combined = $"{result.StandardError} {result.StandardOutput}";
        return combined.Contains("unknown command", StringComparison.OrdinalIgnoreCase) ||
               combined.Contains("unknown flag", StringComparison.OrdinalIgnoreCase) ||
               combined.Contains("flag provided but not defined", StringComparison.OrdinalIgnoreCase);
    }

    private static void ExtractGroupsContainer(
        JsonElement container,
        DateTimeOffset referenceTime,
        ref double? primaryPct,
        ref DateTimeOffset? primaryReset,
        ref double? fiveHourPct,
        ref DateTimeOffset? fiveHourReset)
    {
        if (!TryGetPropertyIgnoreCase(container, "groups", out var groupsEl) || groupsEl.ValueKind != JsonValueKind.Array)
        {
            return;
        }

        foreach (var group in groupsEl.EnumerateArray())
        {
            if (group.ValueKind != JsonValueKind.Object)
            {
                continue;
            }

            var groupName = (ReadString(group, "name", "id", "title") ?? string.Empty).ToLowerInvariant();
            if (groupName.Contains("claude", StringComparison.Ordinal) || groupName.Contains("gpt", StringComparison.Ordinal))
            {
                continue;
            }
            if (!string.IsNullOrEmpty(groupName) && !groupName.Contains("gemini", StringComparison.Ordinal))
            {
                continue;
            }

            if (TryGetPropertyIgnoreCase(group, "buckets", out var bucketsEl) && bucketsEl.ValueKind == JsonValueKind.Array)
            {
                ExtractQuotaArray(bucketsEl, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);
            }
        }
    }

    private static string? ExtractJsonPayload(string raw)
    {
        var start = raw.IndexOf('{');
        var end = raw.LastIndexOf('}');
        if (start < 0 || end <= start)
        {
            return null;
        }
        return raw.Substring(start, end - start + 1);
    }

    private static void ExtractQuotaBuckets(
        JsonElement obj,
        DateTimeOffset referenceTime,
        ref double? primaryPct,
        ref DateTimeOffset? primaryReset,
        ref double? fiveHourPct,
        ref DateTimeOffset? fiveHourReset)
    {
        var single = ReadSingleQuotaEntry(obj, referenceTime);
        if (single.Percent.HasValue && !primaryPct.HasValue)
        {
            primaryPct = single.Percent;
            primaryReset = single.ResetAt;
        }

        foreach (var prop in obj.EnumerateObject())
        {
            if (prop.Value.ValueKind == JsonValueKind.Array)
            {
                ExtractQuotaArray(prop.Value, referenceTime, ref primaryPct, ref primaryReset, ref fiveHourPct, ref fiveHourReset);
                continue;
            }
            if (prop.Value.ValueKind != JsonValueKind.Object)
            {
                continue;
            }

            var key = prop.Name.ToLowerInvariant();
            if (key.Contains("claude", StringComparison.Ordinal) || key.Contains("gpt", StringComparison.Ordinal))
            {
                continue;
            }

            var entry = ReadSingleQuotaEntry(prop.Value, referenceTime);
            if (!entry.Percent.HasValue)
            {
                continue;
            }

            if (key.Contains("5h", StringComparison.Ordinal) || key.Contains("five", StringComparison.Ordinal) || key.Contains("short", StringComparison.Ordinal))
            {
                fiveHourPct ??= entry.Percent;
                fiveHourReset ??= entry.ResetAt;
            }
            else if (key.Contains("gemini", StringComparison.Ordinal) || key.Contains("week", StringComparison.Ordinal) ||
                     key.Contains("month", StringComparison.Ordinal) || key.Contains("primary", StringComparison.Ordinal) || !primaryPct.HasValue)
            {
                primaryPct ??= entry.Percent;
                primaryReset ??= entry.ResetAt;
            }
        }
    }

    private static void ExtractQuotaArray(
        JsonElement arr,
        DateTimeOffset referenceTime,
        ref double? primaryPct,
        ref DateTimeOffset? primaryReset,
        ref double? fiveHourPct,
        ref DateTimeOffset? fiveHourReset)
    {
        var candidates = new List<(string Label, double Percent, DateTimeOffset? ResetAt, bool IsGemini, bool IsFiveHour)>();
        foreach (var item in arr.EnumerateArray())
        {
            if (item.ValueKind != JsonValueKind.Object)
            {
                continue;
            }

            var label = (ReadString(item, "model", "model_id", "modelId", "model_group", "modelGroup", "name", "pool", "window", "label", "id") ?? string.Empty).ToLowerInvariant();
            if (label.Contains("claude", StringComparison.Ordinal) || label.Contains("gpt", StringComparison.Ordinal))
            {
                continue;
            }

            var entry = ReadSingleQuotaEntry(item, referenceTime);
            if (!entry.Percent.HasValue)
            {
                continue;
            }

            var isGemini = label.Contains("gemini", StringComparison.Ordinal);
            var window = (ReadString(item, "window") ?? string.Empty).ToLowerInvariant();
            var isFiveHour = window == "5h" ||
                             label.Contains("5h", StringComparison.Ordinal) ||
                             label.Contains("5-hour", StringComparison.Ordinal) ||
                             label.Contains("five", StringComparison.Ordinal);
            candidates.Add((label, entry.Percent.Value, entry.ResetAt, isGemini, isFiveHour));
        }

        if (candidates.Count == 0)
        {
            return;
        }

        var preferred = candidates.Any(c => c.IsGemini) ? candidates.Where(c => c.IsGemini).ToList() : candidates;
        var shortWin = preferred.FirstOrDefault(c => c.IsFiveHour);
        var mainWin = preferred.FirstOrDefault(c => !c.IsFiveHour);

        if (mainWin != default)
        {
            primaryPct ??= mainWin.Percent;
            primaryReset ??= mainWin.ResetAt;
        }
        if (shortWin != default)
        {
            fiveHourPct ??= shortWin.Percent;
            fiveHourReset ??= shortWin.ResetAt;
        }
        if (!primaryPct.HasValue && preferred.Count > 0)
        {
            primaryPct = preferred[0].Percent;
            primaryReset = preferred[0].ResetAt;
        }
    }

    private static (double? Percent, DateTimeOffset? ResetAt) ReadSingleQuotaEntry(JsonElement obj, DateTimeOffset referenceTime)
    {
        double? pct = null;

        if (TryReadDouble(obj, out var remFrac, "remaining_fraction", "remainingFraction"))
        {
            pct = remFrac <= 1.0 ? remFrac * 100.0 : remFrac;
        }
        else if (TryReadDouble(obj, out var remPct, "remaining_percent", "remainingPercent", "percent_remaining", "percent"))
        {
            pct = remPct;
        }
        else if (TryReadDouble(obj, out var usedRatio, "used_ratio", "usedRatio", "used_fraction", "usedFraction"))
        {
            var ratio = usedRatio <= 1.0 ? usedRatio : usedRatio / 100.0;
            pct = (1.0 - ratio) * 100.0;
        }
        else if (TryReadDouble(obj, out var usedPct, "used_percent", "usedPercent"))
        {
            pct = 100.0 - usedPct;
        }

        if (pct.HasValue)
        {
            pct = Math.Clamp(pct.Value, 0.0, 100.0);
        }

        DateTimeOffset? resetAt = null;
        var resetStr = ReadString(obj, "reset_time", "resetTime", "reset_at", "resetAt");
        if (!string.IsNullOrWhiteSpace(resetStr) && DateTimeOffset.TryParse(resetStr, CultureInfo.InvariantCulture, DateTimeStyles.AssumeUniversal, out var parsedReset) &&
            parsedReset.ToUnixTimeSeconds() > 86400)
        {
            resetAt = parsedReset;
        }
        else if (TryReadDouble(obj, out var resetUnix, "reset_at", "resetAt") && resetUnix > 1_000_000_000)
        {
            resetAt = DateTimeOffset.FromUnixTimeSeconds((long)resetUnix);
        }
        else if (TryReadDouble(obj, out var resetSecs, "reset_in_seconds", "resetInSeconds") && resetSecs > 0)
        {
            resetAt = referenceTime.AddSeconds(resetSecs);
        }

        return (pct, resetAt);
    }

    private static string ReadModelName(JsonElement root)
    {
        if (TryGetPropertyIgnoreCase(root, "model", out var modelEl))
        {
            if (modelEl.ValueKind == JsonValueKind.String)
            {
                return modelEl.GetString() ?? string.Empty;
            }
            if (modelEl.ValueKind == JsonValueKind.Object)
            {
                return ReadString(modelEl, "display_name", "displayName", "id", "name") ?? string.Empty;
            }
        }
        return string.Empty;
    }

    private static bool TryGetPropertyIgnoreCase(JsonElement obj, string name, out JsonElement value)
    {
        if (obj.TryGetProperty(name, out value))
        {
            return true;
        }
        foreach (var prop in obj.EnumerateObject())
        {
            if (string.Equals(prop.Name, name, StringComparison.OrdinalIgnoreCase))
            {
                value = prop.Value;
                return true;
            }
        }
        value = default;
        return false;
    }

    private static string? ReadString(JsonElement obj, params string[] names)
    {
        foreach (var name in names)
        {
            if (TryGetPropertyIgnoreCase(obj, name, out var el) && el.ValueKind == JsonValueKind.String)
            {
                return el.GetString();
            }
        }
        return null;
    }

    private static bool TryReadDouble(JsonElement obj, out double result, params string[] names)
    {
        foreach (var name in names)
        {
            if (!TryGetPropertyIgnoreCase(obj, name, out var el))
            {
                continue;
            }
            if (el.ValueKind == JsonValueKind.Number && el.TryGetDouble(out var d) && double.IsFinite(d))
            {
                result = d;
                return true;
            }
            if (el.ValueKind == JsonValueKind.String &&
                double.TryParse(el.GetString(), NumberStyles.Float, CultureInfo.InvariantCulture, out var parsed) &&
                double.IsFinite(parsed))
            {
                result = parsed;
                return true;
            }
        }
        result = 0;
        return false;
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }
        _disposed = true;
        _watcher?.Dispose();
        _watcher = null;
    }
}
