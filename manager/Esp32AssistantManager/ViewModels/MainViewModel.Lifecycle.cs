namespace Esp32AssistantManager.ViewModels;

public sealed partial class MainViewModel
{
    public async ValueTask DisposeAsync()
    {
        if (_disposed)
        {
            return;
        }

        _disposed = true;
        _sampleTimer.Stop();
        _mediaTimer.Stop();
        _geminiPollTimer?.Stop();
        _mediaMonitor.MediaChanged -= OnMediaMonitorChanged;
        _voiceAssistant.StateChanged -= OnVoiceStateChanged;
        _voiceAssistant.DiagnosticLogged -= OnVoiceDiagnosticLogged;
        _autoCancellation?.Cancel();
        _disposeCancellation.Cancel();
        if (_autoTask is not null)
        {
            try
            {
                await _autoTask.ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
            }
        }
        _autoCancellation?.Dispose();
        _autoCancellation = null;
        _autoTask = null;

        try
        {
            await _voiceStateSendTask.ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
        }
        await _voiceAssistant.DisposeAsync().ConfigureAwait(false);
        if (_quotaRefreshTask is not null)
        {
            try
            {
                await _quotaRefreshTask.ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
            }
        }

        await Device.DisposeAsync().ConfigureAwait(false);
        _mediaMonitor.Dispose();
        _hostClient.Dispose();
        _quotaService.Dispose();
        _agyQuotaService.Dispose();
        _agentStatusService.Dispose();
        _disposeCancellation.Dispose();
    }
}
