using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.Json;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;
using Xunit;

namespace Esp32AssistantManager.Tests;

public sealed class AgentStatusTests
{
    [Fact]
    public void ParseAgentJson_ParsesWorkingApprovalCompletedStates()
    {
        var fallback = new DateTimeOffset(2026, 12, 3, 9, 0, 0, TimeSpan.Zero);

        var s1 = AgentStatusService.ParseAgentJson(
            """{"name":"DeepSeek","state":"working","detail":"修改界面布局","source":"Antigravity Hook","updated_at":1796289600}""",
            fallback);
        Assert.NotNull(s1);
        Assert.Equal("DeepSeek", s1!.Name);
        Assert.Equal(AgentStatusService.StateWorking, s1.State);
        Assert.Equal("修改界面布局", s1.Detail);
        Assert.Equal("工作中", AgentStatusService.LocalizeState(s1.State));

        var s2 = AgentStatusService.ParseAgentJson(
            """{"model":"gemini-2.5-pro","state":"waiting_approval","detail":"命令执行"}""",
            fallback);
        Assert.NotNull(s2);
        Assert.Equal("Gemini", s2!.Name);
        Assert.Equal(AgentStatusService.StateWaitingApproval, s2.State);
        Assert.Equal("待审批", AgentStatusService.LocalizeState(s2.State));

        var s3 = AgentStatusService.ParseAgentJson(
            """{"state":"completed","detail":"本轮任务已完成"}""",
            fallback);
        Assert.NotNull(s3);
        Assert.Equal("Gemini", s3!.Name);
        Assert.Equal(AgentStatusService.StateCompleted, s3.State);
        Assert.Equal("已完成", AgentStatusService.LocalizeState(s3.State));
    }

    [Fact]
    public void InstallAntigravityHook_MergesIntoExistingHooksWithoutClobbering()
    {
        var tmpRoot = Path.Combine(Path.GetTempPath(), "esp32-agent-hook-test-" + Guid.NewGuid().ToString("N"));
        try
        {
            var dataDir = Path.Combine(tmpRoot, "data");
            var hooksPath = Path.Combine(tmpRoot, "config", "hooks.json");
            Directory.CreateDirectory(Path.GetDirectoryName(hooksPath)!);
            File.WriteAllText(hooksPath, """{"existing-hook":{"enabled":true}}""", Encoding.UTF8);

            using var svc = new AgentStatusService(dataDir, hooksPath);
            var msg = svc.InstallAntigravityHook();

            Assert.Contains("hooks.json", msg);
            Assert.True(File.Exists(svc.HookScriptPath));
            using var doc = JsonDocument.Parse(File.ReadAllText(hooksPath, Encoding.UTF8));
            Assert.True(doc.RootElement.TryGetProperty("existing-hook", out _));
            Assert.True(doc.RootElement.TryGetProperty("esp32-agent-status", out var entry));
            Assert.True(entry.GetProperty("enabled").GetBoolean());
            Assert.True(entry.TryGetProperty("PreInvocation", out _));
            Assert.True(entry.TryGetProperty("PreToolUse", out _));
            Assert.True(entry.TryGetProperty("PostToolUse", out _));
            Assert.True(entry.TryGetProperty("Stop", out _));
        }
        finally
        {
            if (Directory.Exists(tmpRoot))
            {
                Directory.Delete(tmpRoot, recursive: true);
            }
        }
    }

    [Fact]
    public void HostPacket_IncludesPreferredQuotaAndAgentStatus()
    {
        var snap = new HostStatusSnapshot
        {
            SentAt = 1796289600,
            Hostname = "DEV-PC",
            View = "overview",
            Providers = new ProviderStatus
            {
                Preferred = "kimi",
                Kimi = new ProviderQuota { Percent = 72.5, Unit = "%", AgentState = AgentStatusService.StateWorking },
                DeepSeek = new ProviderQuota { Remaining = 1.23, Unit = "CNY", AgentState = AgentStatusService.StateWaitingApproval },
                Gemini = new ProviderQuota { Percent = 80.0, Unit = "%", AgentState = AgentStatusService.StateCompleted }
            },
            Agent = new AgentStatus
            {
                Name = "DeepSeek",
                State = AgentStatusService.StateWaitingApproval,
                Detail = "等待确认刷机"
            }
        };

        HostStatusValidator.ValidateContent(snap);
        var packet = HostPacket.Create(Guid.NewGuid(), 1, snap, new string('a', 64));
        var jsonText = Encoding.UTF8.GetString(packet, HostPacket.HeaderLength, packet.Length - HostPacket.HeaderLength);
        using var doc = JsonDocument.Parse(jsonText);

        var providersEl = doc.RootElement.GetProperty("providers");
        Assert.Equal("kimi", providersEl.GetProperty("preferred").GetString());
        Assert.Equal("working", providersEl.GetProperty("kimi").GetProperty("agent_state").GetString());
        Assert.Equal("waiting_approval", providersEl.GetProperty("deepseek").GetProperty("agent_state").GetString());
        Assert.Equal("completed", providersEl.GetProperty("gemini").GetProperty("agent_state").GetString());
        Assert.Equal("DeepSeek", doc.RootElement.GetProperty("agent").GetProperty("name").GetString());
        Assert.Equal("waiting_approval", doc.RootElement.GetProperty("agent").GetProperty("state").GetString());
        Assert.Equal("等待确认刷机", doc.RootElement.GetProperty("agent").GetProperty("detail").GetString());
    }

    [Fact]
    public void InstallDshHook_WritesNativeCordisPluginMergesPatchAndPassesNodeE2E()
    {
        var tmpRoot = Path.Combine(Path.GetTempPath(), "esp32-dsh-plugin-test-" + Guid.NewGuid().ToString("N"));
        try
        {
            var dataDir = Path.Combine(tmpRoot, "data");
            var hooksPath = Path.Combine(tmpRoot, "gemini", "hooks.json");
            var dshPatchPath = Path.Combine(tmpRoot, "dsh", "cordis.patch.yml");
            Directory.CreateDirectory(Path.GetDirectoryName(dshPatchPath)!);
            File.WriteAllText(dshPatchPath, "- id: custom-user-entry\n  disabled: true\n", Encoding.UTF8);

            using var svc = new AgentStatusService(dataDir, hooksPath, dshPatchPath);
            var msg1 = svc.InstallDshHook();
            var msg2 = svc.InstallDshHook();

            Assert.Contains("cordis.patch.yml", msg1);
            Assert.Contains("cordis.patch.yml", msg2);
            Assert.True(File.Exists(svc.DshPluginPath));

            // 验证 cordis.patch.yml 保留用户条目、挂载本地原生插件且幂等，并指向独立 agent_status_deepseek.json
            var patchText = File.ReadAllText(dshPatchPath, Encoding.UTF8);
            Assert.Contains("custom-user-entry", patchText);
            Assert.Contains("dsh-agent-status-plugin.mjs", patchText);
            Assert.Contains("agent_status_deepseek.json", patchText);
            Assert.Equal(1, patchText.Split("# BEGIN esp32-agent-status").Length - 1);

            // 端到端实跑 Node.js ESM 导入并模拟 dsh 原生事件（含 approval/request 瀑布流与中文 prompt）
            var pluginUrl = new Uri(svc.DshPluginPath).AbsoluteUri;
            var statusJsonEsc = svc.DeepSeekStatusFilePath.Replace("\\", "\\\\");
            var nodeScript = $$"""
                import { apply, name } from "{{pluginUrl}}";
                if (name !== "esp32-agent-status") throw new Error("bad name");
                const handlers = new Map();
                const ctx = {
                    on(ev, fn) { handlers.set(ev, fn); },
                    logger: { info() {} }
                };
                apply(ctx, { statusPath: "{{statusJsonEsc}}" });

                // 1) agent/pre-step (中文提示词)
                let nextCalled = 0;
                await handlers.get("agent/pre-step")({ messages: [{ content: [{ type: "text", text: "帮我重构固件日志模块" }] }] }, () => { nextCalled++; return "ok"; });
                if (nextCalled !== 1) throw new Error("pre-step next not called");
                console.log("STEP1=" + (await import("node:fs")).readFileSync("{{statusJsonEsc}}", "utf8"));

                // 2) approval/request (瀑布流：审批中 -> 审批后恢复)
                let seenDuringApproval = "";
                const res = await handlers.get("approval/request")({ toolName: "pwsh" }, async () => {
                    seenDuringApproval = (await import("node:fs")).readFileSync("{{statusJsonEsc}}", "utf8");
                    return "allow";
                });
                if (res !== "allow") throw new Error("approval outcome lost");
                console.log("STEP2=" + seenDuringApproval);

                // 3) agent/status idle
                handlers.get("agent/status")({ status: "idle" });
                console.log("STEP3=" + (await import("node:fs")).readFileSync("{{statusJsonEsc}}", "utf8"));
                """;
            var runnerPath = Path.Combine(tmpRoot, "run_test.mjs");
            File.WriteAllText(runnerPath, nodeScript, new UTF8Encoding(false));

            var psi = new ProcessStartInfo
            {
                FileName = "node",
                Arguments = $"\"{runnerPath}\"",
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                StandardOutputEncoding = Encoding.UTF8,
                StandardErrorEncoding = Encoding.UTF8,
                UseShellExecute = false,
                CreateNoWindow = true
            };
            using var proc = Process.Start(psi)!;
            var stdout = proc.StandardOutput.ReadToEnd();
            var stderr = proc.StandardError.ReadToEnd();
            Assert.True(proc.WaitForExit(10_000), "Node test timed out");
            Assert.Equal(0, proc.ExitCode);
            Assert.Equal(string.Empty, stderr.Trim());

            Assert.Contains("\"name\":\"DeepSeek\"", stdout);
            Assert.Contains("帮我重构固件日志模块", stdout);
            Assert.Contains("\"state\":\"waiting_approval\"", stdout);
            Assert.Contains("\"detail\":\"pwsh\"", stdout);

            var finalSnap = svc.TryLoadSnapshotFromFile(svc.DeepSeekStatusFilePath);
            Assert.NotNull(finalSnap);
            Assert.Equal("DeepSeek", finalSnap!.Name);
            Assert.Equal(AgentStatusService.StateCompleted, finalSnap.State);

            // 写入独立的 Gemini 状态文件，验证并行加载两者互不覆盖
            File.WriteAllText(
                svc.GeminiStatusFilePath,
                """{"name":"Gemini","state":"working","detail":"并行编码","updated_at":1796289650}""",
                Encoding.UTF8);
            var allSnaps = svc.TryLoadAllCachedSnapshots();
            Assert.Contains(allSnaps, s => s.Name == "DeepSeek" && s.State == AgentStatusService.StateCompleted);
            Assert.Contains(allSnaps, s => s.Name == "Gemini" && s.State == AgentStatusService.StateWorking);
        }
        finally
        {
            if (Directory.Exists(tmpRoot))
            {
                Directory.Delete(tmpRoot, recursive: true);
            }
        }
    }
}
