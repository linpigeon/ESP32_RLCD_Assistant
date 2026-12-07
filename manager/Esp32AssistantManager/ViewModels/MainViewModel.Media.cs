using System.Windows.Threading;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class MainViewModel
{
    private readonly SystemMediaMonitor _mediaMonitor = new();
    private readonly DispatcherTimer _mediaTimer = new() { Interval = TimeSpan.FromSeconds(1) };
    private bool _mediaUpdating;
    private string _mediaTitleText = "未在播放";
    private string _mediaArtistText = "--";
    private string _mediaSourceText = "--";
    private string _mediaStateText = "已停止";
    private MediaStatus _currentMedia = new();

    public AsyncRelayCommand RefreshMediaCommand { get; private set; } = null!;
    public string MediaTitleText { get => _mediaTitleText; private set => SetProperty(ref _mediaTitleText, value); }
    public string MediaArtistText { get => _mediaArtistText; private set => SetProperty(ref _mediaArtistText, value); }
    public string MediaSourceText { get => _mediaSourceText; private set => SetProperty(ref _mediaSourceText, value); }
    public string MediaStateText { get => _mediaStateText; private set => SetProperty(ref _mediaStateText, value); }

    private void InitializeMediaFeatures()
    {
        RefreshMediaCommand = new AsyncRelayCommand(UpdateMediaAsync);
        _mediaTimer.Tick += async (_, _) => await UpdateMediaAsync();
        _mediaTimer.Start();
        _ = UpdateMediaAsync();
    }

    private async Task UpdateMediaAsync()
    {
        if (_mediaUpdating || _disposed) return;
        _mediaUpdating = true;
        try
        {
            var media = await _mediaMonitor.GetSnapshotAsync(_disposeCancellation.Token);
            _currentMedia = new MediaStatus
            {
                Title = LimitUtf8(media.Title, 63),
                Artist = LimitUtf8(media.Artist, 47),
                Source = LimitUtf8(SystemMediaMonitor.FriendlySourceName(media.Source), 15),
                State = media.State
            };
            var active = _currentMedia.State != "stopped" && !string.IsNullOrWhiteSpace(_currentMedia.Title);
            MediaTitleText = active ? _currentMedia.Title : "未在播放";
            MediaArtistText = active && !string.IsNullOrWhiteSpace(_currentMedia.Artist) ? _currentMedia.Artist : "--";
            MediaSourceText = active ? _currentMedia.Source : "--";
            MediaStateText = _currentMedia.State switch
            {
                "playing" => "正在播放",
                "paused" => "已暂停",
                _ => "已停止"
            };
        }
        catch (OperationCanceledException) when (_disposeCancellation.IsCancellationRequested)
        {
        }
        finally
        {
            _mediaUpdating = false;
        }
    }
}
