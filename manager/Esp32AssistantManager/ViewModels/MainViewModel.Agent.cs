using System.Windows;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class MainViewModel
{
    private readonly AgentStatusService _agentStatusService = new();
    private string _preferredQuotaProvider = "gemini";
    private string _agentName = "Gemini";
    private string _agentState = AgentStatusService.StateIdle;
    private string _agentDetail = string.Empty;
    private string _geminiAgentState = AgentStatusService.StateIdle;
    private string _deepSeekAgentState = AgentStatusService.StateIdle;
    private string _deepSeekAgentDetail = string.Empty;
    private string _kimiAgentState = AgentStatusService.StateIdle;
    private string _agentStatusMeta = "未安装 Hook（点击下方按钮一键接入 Antigravity / dsh）";

    public string[] AgentNames { get; } = ["Gemini", "DeepSeek", "Kimi", "Claude"];

    public string AgentName
    {
        get => _agentName;
        set
        {
            var normalized = AgentStatusService.NormalizeAgentName(value);
            SetProperty(ref _agentName, normalized);
        }
    }

    public string PreferredQuotaProvider
    {
        get => _preferredQuotaProvider;
        set
        {
            var normalized = string.Equals(value?.Trim(), "kimi", StringComparison.OrdinalIgnoreCase) ? "kimi" : "gemini";
            if (SetProperty(ref _preferredQuotaProvider, normalized))
            {
                OnPropertyChanged(nameof(SelectedPreferredQuotaIndex));
                ShowGeminiInPreview = normalized == "gemini";
                SaveSettings(false);
                AddLog($"板端主显示额度已手动切换为：{(normalized == "gemini" ? "Gemini" : "Kimi")}。");
            }
        }
    }

    public int SelectedPreferredQuotaIndex
    {
        get => PreferredQuotaProvider == "kimi" ? 1 : 0;
        set => PreferredQuotaProvider = value == 1 ? "kimi" : "gemini";
    }

    public string AgentState
    {
        get => _agentState;
        set
        {
            var normalized = AgentStatusService.NormalizeState(value);
            if (SetProperty(ref _agentState, normalized))
            {
                OnPropertyChanged(nameof(AgentStateDisplayText));
                OnPropertyChanged(nameof(SelectedAgentStateIndex));
            }
        }
    }

    public string AgentDetail
    {
        get => _agentDetail;
        set => SetProperty(ref _agentDetail, value ?? string.Empty);
    }

    public string AgentStateDisplayText => AgentStatusService.LocalizeState(_agentState);

    public string GeminiAgentState
    {
        get => _geminiAgentState;
        set
        {
            var normalized = AgentStatusService.NormalizeState(value);
            if (SetProperty(ref _geminiAgentState, normalized))
            {
                OnPropertyChanged(nameof(SelectedGeminiAgentStateIndex));
                OnPropertyChanged(nameof(GeminiAgentStateDisplayText));
            }
        }
    }

    public string DeepSeekAgentState
    {
        get => _deepSeekAgentState;
        set
        {
            var normalized = AgentStatusService.NormalizeState(value);
            if (SetProperty(ref _deepSeekAgentState, normalized))
            {
                OnPropertyChanged(nameof(SelectedDeepSeekAgentStateIndex));
                OnPropertyChanged(nameof(DeepSeekAgentStateDisplayText));
            }
        }
    }

    public string KimiAgentState
    {
        get => _kimiAgentState;
        set
        {
            var normalized = AgentStatusService.NormalizeState(value);
            if (SetProperty(ref _kimiAgentState, normalized))
            {
                OnPropertyChanged(nameof(SelectedKimiAgentStateIndex));
                OnPropertyChanged(nameof(KimiAgentStateDisplayText));
            }
        }
    }

    public string GeminiAgentStateDisplayText => AgentStatusService.LocalizeState(_geminiAgentState);
    public string DeepSeekAgentStateDisplayText => AgentStatusService.LocalizeState(_deepSeekAgentState);
    public string KimiAgentStateDisplayText => AgentStatusService.LocalizeState(_kimiAgentState);

    private static int StateToIndex(string state) => state switch
    {
        AgentStatusService.StateWorking => 1,
        AgentStatusService.StateWaitingApproval => 2,
        AgentStatusService.StateCompleted => 3,
        _ => 0
    };

    private static string IndexToState(int index) => index switch
    {
        1 => AgentStatusService.StateWorking,
        2 => AgentStatusService.StateWaitingApproval,
        3 => AgentStatusService.StateCompleted,
        _ => AgentStatusService.StateIdle
    };

    public int SelectedGeminiAgentStateIndex
    {
        get => StateToIndex(_geminiAgentState);
        set => GeminiAgentState = IndexToState(value);
    }

    public int SelectedDeepSeekAgentStateIndex
    {
        get => StateToIndex(_deepSeekAgentState);
        set => DeepSeekAgentState = IndexToState(value);
    }

    public int SelectedKimiAgentStateIndex
    {
        get => StateToIndex(_kimiAgentState);
        set => KimiAgentState = IndexToState(value);
    }

    public string AgentStatusMeta
    {
        get => _agentStatusMeta;
        private set => SetProperty(ref _agentStatusMeta, value);
    }

    public int SelectedAgentStateIndex
    {
        get => _agentState switch
        {
            AgentStatusService.StateWorking => 1,
            AgentStatusService.StateWaitingApproval => 2,
            AgentStatusService.StateCompleted => 3,
            _ => 0
        };
        set => AgentState = value switch
        {
            1 => AgentStatusService.StateWorking,
            2 => AgentStatusService.StateWaitingApproval,
            3 => AgentStatusService.StateCompleted,
            _ => AgentStatusService.StateIdle
        };
    }

    private void InitializeAgentStatusWatcher()
    {
        try
        {
            _agentStatusService.StartWatching(snapshot =>
            {
                var dispatcher = Application.Current?.Dispatcher;
                if (dispatcher is not null)
                {
                    _ = dispatcher.BeginInvoke(() => ApplyAgentStatusSnapshot(snapshot));
                }
                else
                {
                    ApplyAgentStatusSnapshot(snapshot);
                }
            });
            var agyInstalled = System.IO.File.Exists(_agentStatusService.HooksConfigPath);
            var dshInstalled = System.IO.File.Exists(_agentStatusService.DshPatchPath) &&
                               System.IO.File.ReadAllText(_agentStatusService.DshPatchPath).Contains("esp32-agent-status");
            AgentStatusMeta = (agyInstalled, dshInstalled) switch
            {
                (true, true) => "已监听 Antigravity (Gemini) + dsh (DeepSeek) 状态文件",
                (true, false) => "已监听 Antigravity Hook（可再点击接入 dsh）",
                (false, true) => "已监听 dsh (DeepSeek) Hook（可再点击接入 Antigravity）",
                _ => "未安装 Hook（点击下方按钮一键接入 Antigravity / dsh）"
            };
        }
        catch (Exception exception)
        {
            AgentStatusMeta = $"监听失败：{exception.Message}";
        }
    }

    private void ApplyAgentStatusSnapshot(AgentStatusSnapshot snapshot)
    {
        AgentName = snapshot.Name;
        AgentState = snapshot.State;
        AgentDetail = LimitUtf8(snapshot.Detail, 60);
        switch (snapshot.Name)
        {
            case "DeepSeek":
                DeepSeekAgentState = snapshot.State;
                _deepSeekAgentDetail = LimitUtf8(snapshot.Detail, 28);
                break;
            case "Kimi":
                KimiAgentState = snapshot.State;
                break;
            default:
                GeminiAgentState = snapshot.State;
                break;
        }
        AgentStatusMeta = $"Gemini:{GeminiAgentStateDisplayText} · DeepSeek:{DeepSeekAgentStateDisplayText} · Kimi:{KimiAgentStateDisplayText}（最近：{snapshot.Source} {snapshot.UpdatedAt.ToLocalTime():HH:mm:ss}）";
        AddLog($"Agent 并行状态更新：[{AgentName}] {AgentStateDisplayText}{(string.IsNullOrWhiteSpace(AgentDetail) ? string.Empty : $"（{AgentDetail}）")}。");
    }

    private void InstallAgentStatusHook()
    {
        try
        {
            var message = _agentStatusService.InstallAntigravityHook();
            AgentStatusMeta = "已安装 Antigravity Hook，等待对话事件触发";
            StatusDetail = message;
            AddLog(message);
        }
        catch (Exception exception)
        {
            AgentStatusMeta = "Hook 安装失败";
            StatusDetail = $"安装 Agent 状态 Hook 失败：{exception.Message}";
            AddLog(StatusDetail);
        }
    }

    private void InstallDshStatusHook()
    {
        try
        {
            var message = _agentStatusService.InstallDshHook();
            AgentStatusMeta = "已安装 dsh (DeepSeek) Hook，等待对话事件触发";
            StatusDetail = message;
            AddLog(message);
        }
        catch (Exception exception)
        {
            AgentStatusMeta = "dsh Hook 安装失败";
            StatusDetail = $"安装 dsh 状态 Hook 失败：{exception.Message}";
            AddLog(StatusDetail);
        }
    }
}
