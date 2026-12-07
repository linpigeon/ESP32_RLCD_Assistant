using System.Runtime.InteropServices;
using Esp32AssistantManager.Models;
using Windows.Media.Control;

namespace Esp32AssistantManager.Services;

public sealed class SystemMediaMonitor
{
    public async Task<MediaStatus> GetSnapshotAsync(CancellationToken cancellationToken)
    {
        try
        {
            var manager = await GlobalSystemMediaTransportControlsSessionManager.RequestAsync().AsTask(cancellationToken);
            var session = manager.GetCurrentSession();
            var playing = manager.GetSessions().FirstOrDefault(item =>
            {
                try { return item.GetPlaybackInfo().PlaybackStatus == GlobalSystemMediaTransportControlsSessionPlaybackStatus.Playing; }
                catch (COMException) { return false; }
            });
            if (playing is not null) session = playing;
            if (session is null) return Empty();

            var playback = session.GetPlaybackInfo();
            var state = playback.PlaybackStatus switch
            {
                GlobalSystemMediaTransportControlsSessionPlaybackStatus.Playing => "playing",
                GlobalSystemMediaTransportControlsSessionPlaybackStatus.Paused => "paused",
                _ => "stopped"
            };
            var properties = await session.TryGetMediaPropertiesAsync().AsTask(cancellationToken);
            return new MediaStatus
            {
                Title = string.IsNullOrWhiteSpace(properties.Title) ? "未知曲目" : properties.Title,
                Artist = properties.Artist,
                Source = FriendlySourceName(session.SourceAppUserModelId),
                State = state
            };
        }
        catch (Exception exception) when (exception is COMException or InvalidOperationException or UnauthorizedAccessException)
        {
            return Empty();
        }
    }

    public static string FriendlySourceName(string appUserModelId)
    {
        var id = appUserModelId.ToLowerInvariant();
        if (id.Contains("cloudmusic") || id.Contains("netease")) return "网易云音乐";
        if (id.Contains("msedge")) return "Edge";
        if (id.Contains("chrome")) return "Chrome";
        if (id.Contains("firefox")) return "Firefox";
        if (id.Contains("spotify")) return "Spotify";
        if (id.Contains("qqmusic")) return "QQ音乐";
        if (id.Contains("microsoft.zune") || id.Contains("media.player")) return "媒体播放器";
        return string.IsNullOrWhiteSpace(appUserModelId) ? "其他应用" : appUserModelId;
    }

    private static MediaStatus Empty() => new()
    {
        Title = string.Empty,
        Artist = string.Empty,
        Source = string.Empty,
        State = "stopped"
    };
}
