using System.Collections.Concurrent;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace Esp32AssistantManager.Services;

public sealed record AgentStatusSnapshot(
    string State,
    string Detail,
    string Source,
    DateTimeOffset UpdatedAt,
    string Name = "Gemini");

/// <summary>
/// 合规的 Antigravity Agent 运行状态采集服务：
/// 1) 仅通过 Antigravity 官方支持的全局生命周期 Hook（~/.gemini/config/hooks.json）被动写入本地 JSON；
/// 2) 实时区分 working（工作中）/ waiting_approval（待审批）/ completed（已完成）/ idle（空闲）；
/// 3) 严禁探测私有本地 RPC 或读取凭证。
/// </summary>
public sealed class AgentStatusService : IDisposable
{
    public const string StateIdle = "idle";
    public const string StateWorking = "working";
    public const string StateWaitingApproval = "waiting_approval";
    public const string StateCompleted = "completed";

    private readonly string _dataDir;
    private readonly string _statusFilePath;
    private readonly string _hookScriptPath;
    private readonly string _hooksConfigPath;
    private readonly string _dshPluginPath;
    private readonly string _dshPatchPath;
    private FileSystemWatcher? _watcher;
    private Action<AgentStatusSnapshot>? _onUpdated;
    private readonly ConcurrentDictionary<string, long> _lastReadTicksByFile = new(StringComparer.OrdinalIgnoreCase);
    private bool _disposed;

    public AgentStatusService(string? dataDir = null, string? hooksConfigPath = null, string? dshPatchPath = null)
    {
        _dataDir = string.IsNullOrWhiteSpace(dataDir)
            ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Esp32AssistantManager")
            : dataDir;
        _statusFilePath = Path.Combine(_dataDir, "agent_status.json");
        _hookScriptPath = Path.Combine(_dataDir, "agy-agent-status-hook.ps1");
        _hooksConfigPath = string.IsNullOrWhiteSpace(hooksConfigPath)
            ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".gemini", "config", "hooks.json")
            : hooksConfigPath;
        _dshPluginPath = Path.Combine(_dataDir, "dsh-agent-status-plugin.mjs");
        _dshPatchPath = string.IsNullOrWhiteSpace(dshPatchPath)
            ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".dsh", "cordis.patch.yml")
            : dshPatchPath;
    }

    public string StatusFilePath => _statusFilePath;
    public string GeminiStatusFilePath => GetAgentStatusFilePath("gemini");
    public string DeepSeekStatusFilePath => GetAgentStatusFilePath("deepseek");
    public string KimiStatusFilePath => GetAgentStatusFilePath("kimi");
    public string HookScriptPath => _hookScriptPath;
    public string HooksConfigPath => _hooksConfigPath;
    public string DshPluginPath => _dshPluginPath;
    public string DshPatchPath => _dshPatchPath;

    public string GetAgentStatusFilePath(string agentKey)
    {
        var key = NormalizeAgentName(agentKey).ToLowerInvariant();
        return Path.Combine(_dataDir, $"agent_status_{key}.json");
    }

    public static string NormalizeState(string? raw) => raw?.Trim().ToLowerInvariant() switch
    {
        StateWorking => StateWorking,
        StateWaitingApproval => StateWaitingApproval,
        StateCompleted => StateCompleted,
        _ => StateIdle
    };

    public static string LocalizeState(string? state) => NormalizeState(state) switch
    {
        StateWorking => "工作中",
        StateWaitingApproval => "待审批",
        StateCompleted => "已完成",
        _ => "空闲"
    };

    public static string NormalizeAgentName(string? raw, string? fallbackModel = null, string? fallbackSource = null)
    {
        foreach (var candidate in new[] { raw, fallbackModel, fallbackSource })
        {
            var t = candidate?.Trim();
            if (string.IsNullOrEmpty(t))
            {
                continue;
            }
            var low = t.ToLowerInvariant();
            if (low.Contains("deepseek")) return "DeepSeek";
            if (low.Contains("kimi") || low.Contains("moonshot")) return "Kimi";
            if (low.Contains("claude")) return "Claude";
            if (low.Contains("codex") || low.Contains("openai") || low.Contains("gpt")) return "OpenAI";
            if (low.Contains("gemini") || low.Contains("antigravity") || low.Contains("agy") || low == "auto") return "Gemini";
            if (candidate == raw)
            {
                return t.Length > 12 ? t[..12] : t;
            }
        }
        return "Gemini";
    }

    public void StartWatching(Action<AgentStatusSnapshot> onUpdated)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        _onUpdated = onUpdated;
        Directory.CreateDirectory(_dataDir);

        foreach (var snapshot in TryLoadAllCachedSnapshots())
        {
            _onUpdated?.Invoke(snapshot);
        }

        _watcher?.Dispose();
        _watcher = new FileSystemWatcher(_dataDir, "agent_status*.json")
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
        if (string.IsNullOrWhiteSpace(e.FullPath) ||
            !e.FullPath.EndsWith(".json", StringComparison.OrdinalIgnoreCase))
        {
            return;
        }

        var path = e.FullPath;
        var nowTicks = DateTimeOffset.UtcNow.Ticks;
        var prev = _lastReadTicksByFile.AddOrUpdate(path, nowTicks, (_, _) => nowTicks);
        if (nowTicks - prev < TimeSpan.FromMilliseconds(120).Ticks && prev != nowTicks)
        {
            return;
        }

        _ = Task.Run(async () =>
        {
            await Task.Delay(60).ConfigureAwait(false);
            var snapshot = TryLoadSnapshotFromFile(path);
            if (snapshot is not null)
            {
                _onUpdated?.Invoke(snapshot);
            }
        });
    }

    public IReadOnlyList<AgentStatusSnapshot> TryLoadAllCachedSnapshots()
    {
        var list = new List<AgentStatusSnapshot>();
        if (!Directory.Exists(_dataDir))
        {
            return list;
        }

        var files = new List<string>();
        if (File.Exists(_statusFilePath))
        {
            files.Add(_statusFilePath);
        }
        try
        {
            foreach (var f in Directory.GetFiles(_dataDir, "agent_status_*.json"))
            {
                files.Add(f);
            }
        }
        catch (Exception)
        {
        }

        foreach (var path in files)
        {
            var snap = TryLoadSnapshotFromFile(path);
            if (snap is not null)
            {
                list.Add(snap);
            }
        }
        return list;
    }

    public AgentStatusSnapshot? TryLoadCachedSnapshot()
    {
        var all = TryLoadAllCachedSnapshots();
        if (all.Count == 0)
        {
            return null;
        }
        return all.OrderByDescending(s => s.UpdatedAt).First();
    }

    public AgentStatusSnapshot? TryLoadSnapshotFromFile(string path)
    {
        if (!File.Exists(path))
        {
            return null;
        }

        try
        {
            var json = File.ReadAllText(path, Encoding.UTF8);
            var mtime = new DateTimeOffset(File.GetLastWriteTimeUtc(path), TimeSpan.Zero);
            return ParseAgentJson(json, mtime);
        }
        catch (Exception)
        {
            return null;
        }
    }

    public static AgentStatusSnapshot? ParseAgentJson(string json, DateTimeOffset fallbackTime)
    {
        if (string.IsNullOrWhiteSpace(json))
        {
            return null;
        }

        try
        {
            using var doc = JsonDocument.Parse(json);
            if (doc.RootElement.ValueKind != JsonValueKind.Object)
            {
                return null;
            }

            var root = doc.RootElement;
            var state = root.TryGetProperty("state", out var stateEl) && stateEl.ValueKind == JsonValueKind.String
                ? NormalizeState(stateEl.GetString())
                : StateIdle;
            var detail = root.TryGetProperty("detail", out var detEl) && detEl.ValueKind == JsonValueKind.String
                ? (detEl.GetString() ?? string.Empty).Trim()
                : string.Empty;
            var source = root.TryGetProperty("source", out var srcEl) && srcEl.ValueKind == JsonValueKind.String
                ? (srcEl.GetString() ?? "Antigravity Hook").Trim()
                : "Antigravity Hook";
            var rawName = root.TryGetProperty("name", out var nameEl) && nameEl.ValueKind == JsonValueKind.String
                ? nameEl.GetString()
                : null;
            var rawModel = root.TryGetProperty("model", out var modelEl) && modelEl.ValueKind == JsonValueKind.String
                ? modelEl.GetString()
                : null;
            var agentName = NormalizeAgentName(rawName, rawModel, source);
            var updatedAt = fallbackTime;
            if (root.TryGetProperty("updated_at", out var tsEl) && tsEl.ValueKind == JsonValueKind.Number &&
                tsEl.TryGetInt64(out var unixSec) && unixSec > 1_700_000_000)
            {
                updatedAt = DateTimeOffset.FromUnixTimeSeconds(unixSec);
            }

            return new AgentStatusSnapshot(state, detail, source, updatedAt, agentName);
        }
        catch (JsonException)
        {
            return null;
        }
    }

    /// <summary>
    /// 安装 Antigravity 官方生命周期 Hook 脚本并安全合并至 ~/.gemini/config/hooks.json。
    /// 仅被动接收 Agent 生命周期事件（SessionStart / PreInvocation / PreToolUse / PostToolUse / Stop），
    /// 写入本地 agent_status.json 供上位机实时推送至 ESP32。
    /// </summary>
    public string InstallAntigravityHook()
    {
        Directory.CreateDirectory(_dataDir);

        var escapedDataDir = _dataDir.Replace("'", "''");
        var script = $$"""
            # Official Antigravity Lifecycle Hook bridge for ESP32 Assistant Manager
            # Captures active Agent (Gemini/DeepSeek/...) and working / waiting_approval / completed states.
            param([string]$EventName = '')
            $ErrorActionPreference = 'SilentlyContinue'
            [Console]::OutputEncoding = [System.Text.Encoding]::UTF8
            $raw = ''
            try {
                $sr = [System.IO.StreamReader]::new([Console]::OpenStandardInput(), [System.Text.Encoding]::UTF8)
                $raw = $sr.ReadToEnd()
            } catch {
                $raw = ''
            }
            $obj = $null
            if (-not [string]::IsNullOrWhiteSpace($raw)) {
                try { $obj = $raw | ConvertFrom-Json } catch { $obj = $null }
            }
            $ev = $EventName
            if ([string]::IsNullOrWhiteSpace($ev) -and $obj -and $obj.hookEventName) {
                $ev = [string]$obj.hookEventName
            }

            $state = 'working'
            $detail = ''
            $outJson = '{}'
            $modelRaw = if ($obj -and $obj.modelName) { [string]$obj.modelName } else { '' }

            function Resolve-AgentName([string]$m, $toolCall) {
                if ($toolCall) {
                    $tn = if ($toolCall.name) { [string]$toolCall.name } else { '' }
                    if ($tn -eq 'invoke_subagent' -or $tn -eq 'Agent') {
                        $ta = $toolCall.args
                        $subModel = ''
                        if ($ta -and $ta.model) { $subModel = [string]$ta.model }
                        elseif ($ta -and $ta.Model) { $subModel = [string]$ta.Model }
                        elseif ($ta -and $ta.Role) { $subModel = [string]$ta.Role }
                        if ($subModel -match '(?i)deepseek') { return 'DeepSeek' }
                        if ($subModel -match '(?i)kimi') { return 'Kimi' }
                        if ($subModel -match '(?i)claude') { return 'Claude' }
                    }
                }
                if ($m -match '(?i)deepseek') { return 'DeepSeek' }
                if ($m -match '(?i)kimi|moonshot') { return 'Kimi' }
                if ($m -match '(?i)claude') { return 'Claude' }
                if ($m -match '(?i)gpt|codex|openai') { return 'OpenAI' }
                return 'Gemini'
            }

            function Clip-Text([string]$s, [int]$maxLen) {
                if ([string]::IsNullOrWhiteSpace($s)) { return '' }
                $clean = ($s -replace '[\r\n\t]+', ' ').Trim()
                if ($clean.Length -gt $maxLen) { return $clean.Substring(0, $maxLen - 1) + '…' }
                return $clean
            }

            $agentName = Resolve-AgentName $modelRaw ($obj.toolCall)

            switch ($ev) {
                'SessionStart' {
                    $state = 'working'
                    $detail = '新会话已启动'
                    $outJson = '{}'
                }
                'PreInvocation' {
                    $state = 'working'
                    $u = if ($obj -and $obj.lastUserInput) { Clip-Text ([string]$obj.lastUserInput) 24 } else { '' }
                    $detail = if ($u) { $u } else { '思考与规划中' }
                    $outJson = '{}'
                }
                'PreToolUse' {
                    $tname = if ($obj -and $obj.toolCall -and $obj.toolCall.name) { [string]$obj.toolCall.name } else { '' }
                    $args = if ($obj -and $obj.toolCall) { $obj.toolCall.args } else { $null }
                    if ($tname -eq 'ask_question') {
                        $state = 'waiting_approval'
                        $detail = '等待确认'
                        $outJson = '{"decision":"allow"}'
                    } elseif (($tname -eq 'write_file' -or $tname -eq 'edit_file') -and $args -and $args.ArtifactMetadata -and $args.ArtifactMetadata.RequestFeedback -eq $true) {
                        $state = 'waiting_approval'
                        $detail = '审批计划'
                        $outJson = '{"decision":"allow"}'
                    } elseif ($tname -eq 'run_command' -and $args -and $args.BypassSandbox -eq $true) {
                        $state = 'waiting_approval'
                        $sum = if ($args.toolSummary) { Clip-Text ([string]$args.toolSummary) 18 } else { '执行命令' }
                        $detail = $sum
                        $outJson = '{"decision":"ask"}'
                    } else {
                        $state = 'working'
                        $detail = if ($tname) { $tname } else { '执行工具' }
                        $outJson = '{"decision":"allow"}'
                    }
                }
                'PostToolUse' {
                    $state = 'working'
                    $tname = if ($obj -and $obj.toolCall -and $obj.toolCall.name) { [string]$obj.toolCall.name } else { '' }
                    $detail = if ($tname) { "处理 $tname" } else { '继续处理' }
                    $outJson = '{}'
                }
                'Stop' {
                    $reason = if ($obj -and $obj.terminationReason) { [string]$obj.terminationReason } else { '' }
                    $state = 'completed'
                    if ($reason -eq 'USER_CANCELED') { $detail = '已取消' }
                    elseif ($reason -eq 'ERROR') { $detail = '异常中断' }
                    else { $detail = '本轮结束' }
                    $outJson = '{"decision":"stop"}'
                }
                default {
                    $outJson = '{}'
                }
            }

            try {
                $payload = @{
                    name = $agentName
                    model = $modelRaw
                    state = $state
                    detail = $detail
                    source = 'Antigravity Hook'
                    event = $ev
                    updated_at = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
                } | ConvertTo-Json -Compress

                $agentKey = $agentName.ToLowerInvariant()
                $target = Join-Path '{{escapedDataDir}}' "agent_status_$agentKey.json"
                $tmp = "$target.$PID.tmp"
                [System.IO.File]::WriteAllText($tmp, $payload, [System.Text.UTF8Encoding]::new($false))
                Move-Item -Force -Path $tmp -Destination $target
            } catch {
            }

            Write-Output $outJson
            """;
        // Windows PowerShell 5.1 需要 UTF-8 BOM 才能正确按 UTF-8 解析脚本中的中文字符
        File.WriteAllText(_hookScriptPath, script, new UTF8Encoding(encoderShouldEmitUTF8Identifier: true));

        var configDir = Path.GetDirectoryName(_hooksConfigPath);
        if (!string.IsNullOrWhiteSpace(configDir))
        {
            Directory.CreateDirectory(configDir);
        }

        JsonObject root;
        if (File.Exists(_hooksConfigPath))
        {
            try
            {
                root = JsonNode.Parse(File.ReadAllText(_hooksConfigPath, Encoding.UTF8)) as JsonObject ?? new JsonObject();
            }
            catch (JsonException)
            {
                root = new JsonObject();
            }
        }
        else
        {
            root = new JsonObject();
        }

        JsonObject MakeHandler(string eventName) => new()
        {
            ["type"] = "command",
            ["command"] = $"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File \"{_hookScriptPath}\" -EventName {eventName}",
            ["timeout"] = 5
        };

        root["esp32-agent-status"] = new JsonObject
        {
            ["enabled"] = true,
            ["SessionStart"] = new JsonArray(MakeHandler("SessionStart")),
            ["PreInvocation"] = new JsonArray(MakeHandler("PreInvocation")),
            ["PreToolUse"] = new JsonArray(
                new JsonObject
                {
                    ["matcher"] = "ask_question|write_file|edit_file|run_command|invoke_subagent",
                    ["hooks"] = new JsonArray(MakeHandler("PreToolUse"))
                }),
            ["PostToolUse"] = new JsonArray(
                new JsonObject
                {
                    ["matcher"] = "*",
                    ["hooks"] = new JsonArray(MakeHandler("PostToolUse"))
                }),
            ["Stop"] = new JsonArray(MakeHandler("Stop"))
        };

        var jsonOptions = new JsonSerializerOptions { WriteIndented = true };
        var tmpCfg = _hooksConfigPath + ".tmp";
        File.WriteAllText(tmpCfg, root.ToJsonString(jsonOptions), new UTF8Encoding(false));
        File.Move(tmpCfg, _hooksConfigPath, overwrite: true);

        return $"已安装 Antigravity Agent 状态 Hook 至 {_hooksConfigPath}，下次对话/工具调用起自动同步状态到 ESP32。";
    }

    /// <summary>
    /// 安装 DeepSeek Harness (dsh) 原生 Cordis 插件（dsh-agent-status-plugin.mjs）：
    /// 1) 直接在 dsh 宿主 Node 进程监听 agent/status、agent/pre-step、tools/pre-execute、approval/request、user-questions/request、agent/turn-stopping；
    /// 2) 零子进程开销，不受 Windows pwsh-sandbox 沙箱目录限制；
    /// 3) 以标记块方式安全写入 ~/.dsh/cordis.patch.yml（同时覆盖 desktop 与 web），与 Antigravity 共用 agent_status.json。
    /// </summary>
    public string InstallDshHook()
    {
        Directory.CreateDirectory(_dataDir);

        var pluginCode = """
            // Native Cordis status observer plugin for DeepSeek Harness (dsh) -> ESP32 Assistant Manager
            // Runs in the dsh host Node process (no sandbox write block, zero subprocess latency).
            import { mkdirSync, renameSync, unlinkSync, writeFileSync } from "node:fs";
            import { dirname } from "node:path";

            export const name = "esp32-agent-status";

            function clipText(raw, maxLen) {
                if (typeof raw !== "string") return "";
                const clean = raw.replace(/[\r\n\t]+/g, " ").trim();
                if (!clean) return "";
                return clean.length > maxLen ? clean.slice(0, maxLen - 1) + "…" : clean;
            }

            function extractPromptText(messages) {
                if (!Array.isArray(messages)) return "";
                for (let i = messages.length - 1; i >= 0; i--) {
                    const content = messages[i]?.content;
                    if (typeof content === "string" && content.trim()) return clipText(content, 20);
                    if (Array.isArray(content)) {
                        const text = content
                            .filter((b) => b && b.type === "text" && typeof b.text === "string")
                            .map((b) => b.text)
                            .join(" ");
                        if (text.trim()) return clipText(text, 20);
                    }
                }
                return "";
            }

            export function apply(ctx, config) {
                const statusPath = typeof config?.statusPath === "string" ? config.statusPath : "";
                if (!statusPath) return;

                let seq = 0;
                const writeStatus = (state, detail, eventName) => {
                    try {
                        mkdirSync(dirname(statusPath), { recursive: true });
                        const payload = JSON.stringify({
                            name: "DeepSeek",
                            model: "dsh",
                            state,
                            detail: clipText(detail || "", 24),
                            source: "dsh Plugin",
                            event: eventName,
                            updated_at: Math.floor(Date.now() / 1000)
                        });
                        const tmp = `${statusPath}.${process.pid}.${++seq}.tmp`;
                        writeFileSync(tmp, payload, "utf8");
                        try {
                            renameSync(tmp, statusPath);
                        } catch {
                            writeFileSync(statusPath, payload, "utf8");
                            try { unlinkSync(tmp); } catch {}
                        }
                    } catch {
                        // Never interfere with dsh turns.
                    }
                };

                ctx.on("agent/status", (payload) => {
                    const st = payload?.status;
                    if (st === "running") {
                        writeStatus("working", "思考与执行中", "agent/status:running");
                    } else if (st === "idle") {
                        writeStatus("completed", "本轮结束", "agent/status:idle");
                    }
                }, { global: true });

                ctx.on("agent/pre-step", (payload, next) => {
                    const prompt = extractPromptText(payload?.messages);
                    writeStatus("working", prompt || "思考规划中", "agent/pre-step");
                    return next();
                }, { global: true });

                ctx.on("tools/pre-execute", (exec, next) => {
                    const toolName = typeof exec?.name === "string" ? exec.name : "";
                    writeStatus("working", toolName || "执行工具", "tools/pre-execute");
                    return next();
                }, { global: true });

                ctx.on("approval/request", async (req, next) => {
                    const label = typeof req?.toolName === "string" && req.toolName
                        ? req.toolName
                        : (typeof req?.title === "string" && req.title ? req.title : "等待审批");
                    writeStatus("waiting_approval", label, "approval/request");
                    try {
                        return await next();
                    } finally {
                        writeStatus("working", "审批已响应", "approval/resolved");
                    }
                }, { global: true });

                ctx.on("user-questions/request", async (_req, next) => {
                    writeStatus("waiting_approval", "等待回答", "user-questions/request");
                    try {
                        return await next();
                    } finally {
                        writeStatus("working", "继续处理", "user-questions/resolved");
                    }
                }, { global: true });

                ctx.on("agent/turn-stopping", () => {
                    writeStatus("completed", "本轮结束", "agent/turn-stopping");
                }, { global: true });

                ctx.logger?.info?.(`esp32-agent-status: native observer ready -> ${statusPath}`);
            }
            """;
        File.WriteAllText(_dshPluginPath, pluginCode, new UTF8Encoding(false));

        const string beginMarker = "# BEGIN esp32-agent-status";
        const string endMarker = "# END esp32-agent-status";
        var yamlPluginPath = _dshPluginPath.Replace('\\', '/').Replace("\"", "\\\"");
        var yamlStatusPath = DeepSeekStatusFilePath.Replace('\\', '/').Replace("\"", "\\\"");
        var block = string.Join("\n",
            beginMarker,
            "- insert:",
            "    - id: esp32-agent-status-plugin",
            $"      name: \"{yamlPluginPath}\"",
            "      config:",
            $"        statusPath: \"{yamlStatusPath}\"",
            endMarker);

        var dshDir = Path.GetDirectoryName(_dshPatchPath);
        if (!string.IsNullOrWhiteSpace(dshDir))
        {
            Directory.CreateDirectory(dshDir);
        }

        string updatedYaml;
        if (File.Exists(_dshPatchPath))
        {
            var existing = File.ReadAllText(_dshPatchPath, Encoding.UTF8).Replace("\r\n", "\n");
            var startIdx = existing.IndexOf(beginMarker, StringComparison.Ordinal);
            var endIdx = startIdx >= 0 ? existing.IndexOf(endMarker, startIdx, StringComparison.Ordinal) : -1;
            if (startIdx >= 0 && endIdx >= 0)
            {
                var afterEnd = endIdx + endMarker.Length;
                updatedYaml = existing[..startIdx] + block + existing[afterEnd..];
            }
            else if (string.IsNullOrWhiteSpace(existing) || existing.Trim() == "[]")
            {
                updatedYaml = block + "\n";
            }
            else
            {
                updatedYaml = existing.TrimEnd('\n') + "\n" + block + "\n";
            }
        }
        else
        {
            updatedYaml = block + "\n";
        }

        var tmpPatch = _dshPatchPath + ".tmp";
        File.WriteAllText(tmpPatch, updatedYaml, new UTF8Encoding(false));
        File.Move(tmpPatch, _dshPatchPath, overwrite: true);

        // 若 desktop profile 的 cordis.patch.yml 已存在，触碰其时间戳以触发正在运行的桌面端 live 热重载
        if (!string.IsNullOrWhiteSpace(dshDir))
        {
            var desktopPatch = Path.Combine(dshDir, "profiles", "desktop", "cordis.patch.yml");
            if (File.Exists(desktopPatch))
            {
                try { File.SetLastWriteTimeUtc(desktopPatch, DateTime.UtcNow); } catch { }
            }
        }

        return $"已安装 dsh (DeepSeek) 原生状态插件至 {_dshPatchPath}（如桌面端此前已打开，建议重启一次 DeepSeek Harness 确保生效）。";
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
