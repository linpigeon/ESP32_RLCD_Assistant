using System.IO;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class AgyQuotaServiceTests
{
    [Fact]
    public void ParseAgyJson_ParsesRealAgyCli1521UsageOutput()
    {
        var json = """
        {
          "conversation_id": "",
          "status": "SUCCESS",
          "duration_seconds": 0,
          "num_turns": 0,
          "usage": { "total_tokens": 0 },
          "command": {
            "name": "usage",
            "data": {
              "groups": [
                {
                  "name": "Gemini Models",
                  "buckets": [
                    {
                      "id": "gemini-weekly",
                      "name": "Weekly Limit Remaining",
                      "window": "weekly",
                      "remaining_fraction": 0.6454839706420898,
                      "reset_time": "2026-12-08T06:00:07Z"
                    },
                    {
                      "id": "gemini-5h",
                      "name": "Five Hour Limit Remaining",
                      "window": "5h",
                      "remaining_fraction": 0.7214731574058533,
                      "reset_time": "2026-12-02T05:25:29Z"
                    }
                  ]
                },
                {
                  "name": "Claude and GPT models",
                  "buckets": [
                    { "id": "3p-weekly", "window": "weekly", "remaining_fraction": 0.5, "reset_time": "2026-12-07T06:51:44Z" },
                    { "id": "3p-5h", "window": "5h", "remaining_fraction": 1, "reset_time": "1970-01-01T00:00:00Z" }
                  ]
                }
              ]
            }
          }
        }
        """;
        var now = new DateTimeOffset(2026, 12, 2, 1, 13, 0, TimeSpan.Zero);

        var snap = AgyQuotaService.ParseAgyJson(json, now, "AGY /usage");

        Assert.NotNull(snap);
        Assert.Equal(64.55, snap!.PrimaryRemainingPercent!.Value, 2);
        Assert.Equal(72.15, snap.FiveHourRemainingPercent!.Value, 2);
        Assert.Equal(DateTimeOffset.Parse("2026-12-08T06:00:07Z"), snap.PrimaryResetAt);
        Assert.Equal(DateTimeOffset.Parse("2026-12-02T05:25:29Z"), snap.FiveHourResetAt);
    }

    [Fact]
    public void ParseAgyJson_ParsesOfficialStatusLinePayload()
    {
        var json = """
        {
          "cwd": "D:/Project",
          "plan_tier": "Google AI Pro",
          "model": {
            "id": "gemini-3.7-flash",
            "display_name": "Gemini 3.7 Flash"
          },
          "quota": {
            "remaining_fraction": 0.82,
            "reset_in_seconds": 14400
          }
        }
        """;
        var now = new DateTimeOffset(2026, 12, 1, 10, 0, 0, TimeSpan.Zero);

        var snap = AgyQuotaService.ParseAgyJson(json, now, "AGY statusLine");

        Assert.NotNull(snap);
        Assert.Equal(82.0, snap!.PrimaryRemainingPercent!.Value, 2);
        Assert.Equal(now.AddSeconds(14400), snap.PrimaryResetAt);
        Assert.Null(snap.FiveHourRemainingPercent);
        Assert.Equal("Gemini 3.7 Flash", snap.ModelName);
        Assert.Equal("Google AI Pro", snap.PlanTier);
    }

    [Fact]
    public void ParseAgyJson_ParsesDualPoolUsageBucketsAndIgnoresNonGemini()
    {
        var json = """
        {
          "buckets": [
            { "model": "claude-sonnet", "remaining_fraction": 0.10, "reset_time": "2026-12-01T15:00:00Z" },
            { "model": "gemini-weekly", "remaining_fraction": 0.85, "reset_time": "2026-12-07T00:00:00Z" },
            { "model": "gemini-5h", "used_ratio": 0.36, "reset_time": "2026-12-01T14:30:00Z" }
          ]
        }
        """;
        var now = new DateTimeOffset(2026, 12, 1, 10, 0, 0, TimeSpan.Zero);

        var snap = AgyQuotaService.ParseAgyJson(json, now, "AGY /usage");

        Assert.NotNull(snap);
        Assert.Equal(85.0, snap!.PrimaryRemainingPercent!.Value, 2);
        Assert.Equal(64.0, snap.FiveHourRemainingPercent!.Value, 2);
        Assert.Equal(DateTimeOffset.Parse("2026-12-07T00:00:00Z"), snap.PrimaryResetAt);
        Assert.Equal(DateTimeOffset.Parse("2026-12-01T14:30:00Z"), snap.FiveHourResetAt);
    }

    [Fact]
    public void ParseAgyJson_ParsesRealAgyCliV15UsageOutput()
    {
        var json = """
        {
          "conversation_id": "",
          "status": "SUCCESS",
          "duration_seconds": 0,
          "num_turns": 0,
          "usage": { "total_tokens": 0 },
          "command": {
            "name": "usage",
            "data": {
              "groups": [
                {
                  "name": "Gemini Models",
                  "buckets": [
                    {
                      "id": "gemini-weekly",
                      "name": "Weekly Limit Remaining",
                      "window": "weekly",
                      "remaining_fraction": 0.6454839706420898,
                      "reset_time": "2026-12-08T06:00:07Z"
                    },
                    {
                      "id": "gemini-5h",
                      "name": "Five Hour Limit Remaining",
                      "window": "5h",
                      "remaining_fraction": 0.7214731574058533,
                      "reset_time": "2026-12-02T05:25:29Z"
                    }
                  ]
                },
                {
                  "name": "Claude and GPT models",
                  "buckets": [
                    { "id": "3p-weekly", "window": "weekly", "remaining_fraction": 0.5, "reset_time": "2026-12-07T06:51:44Z" },
                    { "id": "3p-5h", "window": "5h", "remaining_fraction": 1, "reset_time": "1970-01-01T00:00:00Z" }
                  ]
                }
              ]
            }
          }
        }
        """;
        var now = new DateTimeOffset(2026, 12, 2, 1, 13, 0, TimeSpan.Zero);

        var snap = AgyQuotaService.ParseAgyJson(json, now, "AGY /usage");

        Assert.NotNull(snap);
        Assert.Equal(64.55, snap!.PrimaryRemainingPercent!.Value, 2);
        Assert.Equal(72.15, snap.FiveHourRemainingPercent!.Value, 2);
        Assert.Equal(DateTimeOffset.Parse("2026-12-08T06:00:07Z"), snap.PrimaryResetAt);
        Assert.Equal(DateTimeOffset.Parse("2026-12-02T05:25:29Z"), snap.FiveHourResetAt);
    }

    [Fact]
    public void InstallStatusLineBridge_PreservesExistingAgySettings()
    {
        var tempDir = Path.Combine(Path.GetTempPath(), "agy_test_" + Guid.NewGuid().ToString("N"));
        try
        {
            var dataDir = Path.Combine(tempDir, "manager");
            var agySettings = Path.Combine(tempDir, "agy", "settings.json");
            Directory.CreateDirectory(Path.GetDirectoryName(agySettings)!);
            File.WriteAllText(agySettings, """{"useG1Credits":true}""");

            using var service = new AgyQuotaService(dataDir, agySettings);
            var message = service.InstallStatusLineBridge();

            var content = File.ReadAllText(agySettings);
            Assert.Contains("statusLine", content);
            Assert.Contains("-WindowStyle Hidden", content);
            Assert.Contains("useG1Credits", content);
            Assert.True(File.Exists(service.BridgeScriptPath));
            Assert.NotEmpty(message);
        }
        finally
        {
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }

    [Fact]
    public void HostPacketAndValidator_AcceptGeminiQuotaProviders()
    {
        var snapshot = new HostStatusSnapshot
        {
            Hostname = "DESKTOP-TEST",
            View = "overview",
            Resources = new ResourceStatus { CpuPercent = 12, MemoryPercent = 45 },
            Providers = new ProviderStatus
            {
                Kimi = new ProviderQuota { Percent = 20, Unit = "%" },
                DeepSeek = new ProviderQuota { Remaining = 1.13, Unit = "CNY" },
                Gemini = new ProviderQuota { Percent = 82, Unit = "%", ResetAt = 1796200000 },
                GeminiFiveHour = new ProviderQuota { Percent = 64, Unit = "%", ResetAt = 1796120000 }
            },
            Ai = new AiStatus { State = "idle", Message = string.Empty },
            Media = new MediaStatus { State = "stopped" }
        };

        HostStatusValidator.ValidateContent(snapshot);
        var packet = HostPacket.Create(Guid.NewGuid(), 1, snapshot, new string('a', 64));

        Assert.True(packet.Length > HostPacket.HeaderLength);
        Assert.True(packet.Length <= HostPacket.MaximumPacketLength);
    }

    [Fact]
    public async Task HiddenProcessRunner_RunsConsoleCommandSilentlyAndCapturesOutput()
    {
        var result = await HiddenProcessRunner.RunAsync("cmd.exe", ["/d", "/c", "echo", "hidden_ok_123"], CancellationToken.None);

        Assert.Equal(0, result.ExitCode);
        Assert.Contains("hidden_ok_123", result.StandardOutput);
    }

    [Fact]
    public async Task HiddenProcessRunner_PassesEnvironmentOverridesToChildProcess()
    {
        var overrides = new Dictionary<string, string>
        {
            ["AGY_CLI_DISABLE_AUTO_UPDATE"] = "true",
            ["ESP32_TEST_ENV_KEY"] = "val_456"
        };

        var result = await HiddenProcessRunner.RunAsync(
            "cmd.exe",
            ["/d", "/c", "echo %AGY_CLI_DISABLE_AUTO_UPDATE%:%ESP32_TEST_ENV_KEY%"],
            CancellationToken.None,
            environmentOverrides: overrides);

        Assert.Equal(0, result.ExitCode);
        Assert.Contains("true", result.StandardOutput);
        Assert.Contains("val_456", result.StandardOutput);
    }

    [Fact]
    public void HiddenProcessRunner_BuildEnvironmentBlock_IsDoubleNullTerminatedAndIncludesOverrides()
    {
        var block = HiddenProcessRunner.BuildEnvironmentBlock(new Dictionary<string, string>
        {
            ["AGY_CLI_DISABLE_AUTO_UPDATE"] = "true"
        });

        Assert.True(block.Length >= 2);
        Assert.Equal('\0', block[^1]);
        Assert.Equal('\0', block[^2]);
        var entries = new string(block, 0, block.Length - 2).Split('\0');
        Assert.Contains("AGY_CLI_DISABLE_AUTO_UPDATE=true", entries);
    }

    [Fact]
    public void HiddenProcessRunner_QuotesCommandLineAndWrapsCmdScripts()
    {
        var exeCmd = HiddenProcessRunner.BuildCommandLine(@"C:\Program Files\agy\agy.exe", ["-p", "/usage", "--output-format", "json"]);
        Assert.Equal("\"C:\\Program Files\\agy\\agy.exe\" -p /usage --output-format json", exeCmd);

        var batCmd = HiddenProcessRunner.BuildCommandLine(@"C:\tools\agy.cmd", ["-p", "/usage"]);
        Assert.StartsWith("cmd.exe /d /s /c ", batCmd);
    }
}
