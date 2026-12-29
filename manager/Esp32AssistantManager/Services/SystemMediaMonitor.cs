using System.Runtime.InteropServices;
using Esp32AssistantManager.Models;
using Windows.Media.Control;

namespace Esp32AssistantManager.Services;

/// <summary>
/// 事件驱动的 Windows SMTC 媒体状态监控器：
/// 缓存 SessionManager 并订阅 SessionsChanged / CurrentSessionChanged / MediaPropertiesChanged / PlaybackInfoChanged，
/// 仅在会话或曲目实际变化（或手动强制刷新）时才调用 TryGetMediaPropertiesAsync，
/// 彻底规避每秒高频调用 RequestAsync / TryGetMediaPropertiesAsync 导致的 WinRT 非托管内存泄漏。
/// </summary>
public sealed class SystemMediaMonitor : IDisposable
{
    private readonly SemaphoreSlim _syncLock = new(1, 1);
    private readonly List<GlobalSystemMediaTransportControlsSession> _subscribedSessions = [];
    private GlobalSystemMediaTransportControlsSessionManager? _manager;
    private MediaStatus _cachedSnapshot = Empty();
    private string _cachedSessionAppId = string.Empty;
    private volatile bool _hasSnapshot;
    private volatile bool _sessionsDirty = true;
    private volatile bool _propertiesDirty = true;
    private volatile bool _playbackDirty = true;
    private CancellationTokenSource? _notifyDebounceCts;
    private bool _disposed;

    public event EventHandler<MediaStatus>? MediaChanged;

    public Task<MediaStatus> GetSnapshotAsync(CancellationToken cancellationToken)
        => GetSnapshotAsync(cancellationToken, forceRefresh: false);

    public async Task<MediaStatus> GetSnapshotAsync(CancellationToken cancellationToken, bool forceRefresh)
    {
        if (_disposed)
        {
            return Empty();
        }

        if (!forceRefresh && _hasSnapshot && !_sessionsDirty && !_propertiesDirty && !_playbackDirty)
        {
            return CloneSnapshot(_cachedSnapshot);
        }

        await _syncLock.WaitAsync(cancellationToken).ConfigureAwait(false);
        try
        {
            if (_disposed)
            {
                return Empty();
            }

            if (!forceRefresh && _hasSnapshot && !_sessionsDirty && !_propertiesDirty && !_playbackDirty)
            {
                return CloneSnapshot(_cachedSnapshot);
            }

            return await RefreshSnapshotLockedAsync(forceRefresh, cancellationToken).ConfigureAwait(false);
        }
        catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
        {
            throw;
        }
        catch (Exception exception) when (exception is COMException or InvalidOperationException or UnauthorizedAccessException)
        {
            ResetManagerLocked();
            _cachedSnapshot = Empty();
            _cachedSessionAppId = string.Empty;
            _hasSnapshot = false;
            return Empty();
        }
        finally
        {
            _syncLock.Release();
        }
    }

    private async Task<MediaStatus> RefreshSnapshotLockedAsync(bool forceRefresh, CancellationToken cancellationToken)
    {
        if (_manager is null)
        {
            _manager = await GlobalSystemMediaTransportControlsSessionManager.RequestAsync()
                .AsTask(cancellationToken).ConfigureAwait(false);
            _manager.CurrentSessionChanged += OnManagerSessionChanged;
            _manager.SessionsChanged += OnManagerSessionsChanged;
            _sessionsDirty = true;
            _propertiesDirty = true;
        }

        if (_sessionsDirty || forceRefresh)
        {
            ResubscribeSessionsLocked(_manager);
            _sessionsDirty = false;
        }

        var session = PickActiveSession(_manager);
        if (session is null)
        {
            _cachedSnapshot = Empty();
            _cachedSessionAppId = string.Empty;
            _hasSnapshot = true;
            _propertiesDirty = false;
            _playbackDirty = false;
            return Empty();
        }

        var appId = SafeGetAppId(session);
        var state = ReadPlaybackState(session);
        var sessionChanged = !string.Equals(appId, _cachedSessionAppId, StringComparison.OrdinalIgnoreCase);

        if (forceRefresh || !_hasSnapshot || _propertiesDirty || sessionChanged || string.IsNullOrWhiteSpace(_cachedSnapshot.Title))
        {
            var properties = await session.TryGetMediaPropertiesAsync().AsTask(cancellationToken).ConfigureAwait(false);
            _cachedSnapshot = new MediaStatus
            {
                Title = string.IsNullOrWhiteSpace(properties.Title) ? "未知曲目" : properties.Title,
                Artist = properties.Artist ?? string.Empty,
                Source = FriendlySourceName(appId),
                State = state
            };
            _cachedSessionAppId = appId;
        }
        else
        {
            _cachedSnapshot = new MediaStatus
            {
                Title = _cachedSnapshot.Title,
                Artist = _cachedSnapshot.Artist,
                Source = FriendlySourceName(appId),
                State = state
            };
        }

        _hasSnapshot = true;
        _propertiesDirty = false;
        _playbackDirty = false;
        return CloneSnapshot(_cachedSnapshot);
    }

    private static GlobalSystemMediaTransportControlsSession? PickActiveSession(GlobalSystemMediaTransportControlsSessionManager manager)
    {
        var session = manager.GetCurrentSession();
        var sessions = manager.GetSessions();
        if (sessions is not null)
        {
            foreach (var item in sessions)
            {
                try
                {
                    if (item.GetPlaybackInfo().PlaybackStatus == GlobalSystemMediaTransportControlsSessionPlaybackStatus.Playing)
                    {
                        return item;
                    }
                }
                catch (COMException)
                {
                }
            }
        }
        return session;
    }

    private static string SafeGetAppId(GlobalSystemMediaTransportControlsSession session)
    {
        try
        {
            return session.SourceAppUserModelId ?? string.Empty;
        }
        catch (COMException)
        {
            return string.Empty;
        }
    }

    private static string ReadPlaybackState(GlobalSystemMediaTransportControlsSession session)
    {
        try
        {
            var playback = session.GetPlaybackInfo();
            return playback.PlaybackStatus switch
            {
                GlobalSystemMediaTransportControlsSessionPlaybackStatus.Playing => "playing",
                GlobalSystemMediaTransportControlsSessionPlaybackStatus.Paused => "paused",
                _ => "stopped"
            };
        }
        catch (COMException)
        {
            return "stopped";
        }
    }

    private void ResubscribeSessionsLocked(GlobalSystemMediaTransportControlsSessionManager manager)
    {
        ClearSessionSubscriptionsLocked();
        var sessions = manager.GetSessions();
        if (sessions is null)
        {
            return;
        }

        foreach (var session in sessions)
        {
            try
            {
                session.MediaPropertiesChanged += OnSessionMediaPropertiesChanged;
                session.PlaybackInfoChanged += OnSessionPlaybackInfoChanged;
                _subscribedSessions.Add(session);
            }
            catch (COMException)
            {
            }
        }
    }

    private void ClearSessionSubscriptionsLocked()
    {
        foreach (var session in _subscribedSessions)
        {
            try
            {
                session.MediaPropertiesChanged -= OnSessionMediaPropertiesChanged;
                session.PlaybackInfoChanged -= OnSessionPlaybackInfoChanged;
            }
            catch (COMException)
            {
            }
        }
        _subscribedSessions.Clear();
    }

    private void ResetManagerLocked()
    {
        ClearSessionSubscriptionsLocked();
        if (_manager is not null)
        {
            try
            {
                _manager.CurrentSessionChanged -= OnManagerSessionChanged;
                _manager.SessionsChanged -= OnManagerSessionsChanged;
            }
            catch (COMException)
            {
            }
            _manager = null;
        }
        _sessionsDirty = true;
        _propertiesDirty = true;
        _playbackDirty = true;
    }

    private void OnManagerSessionsChanged(GlobalSystemMediaTransportControlsSessionManager sender, SessionsChangedEventArgs args)
    {
        _sessionsDirty = true;
        _propertiesDirty = true;
        _playbackDirty = true;
        ScheduleDebouncedNotify();
    }

    private void OnManagerSessionChanged(GlobalSystemMediaTransportControlsSessionManager sender, CurrentSessionChangedEventArgs args)
    {
        _propertiesDirty = true;
        _playbackDirty = true;
        ScheduleDebouncedNotify();
    }

    private void OnSessionMediaPropertiesChanged(GlobalSystemMediaTransportControlsSession sender, MediaPropertiesChangedEventArgs args)
    {
        _propertiesDirty = true;
        ScheduleDebouncedNotify();
    }

    private void OnSessionPlaybackInfoChanged(GlobalSystemMediaTransportControlsSession sender, PlaybackInfoChangedEventArgs args)
    {
        _playbackDirty = true;
        ScheduleDebouncedNotify();
    }

    private void ScheduleDebouncedNotify()
    {
        if (_disposed || MediaChanged is null)
        {
            return;
        }

        var cts = new CancellationTokenSource();
        var previous = Interlocked.Exchange(ref _notifyDebounceCts, cts);
        if (previous is not null)
        {
            try { previous.Cancel(); } catch (ObjectDisposedException) { }
            previous.Dispose();
        }

        _ = Task.Run(async () =>
        {
            try
            {
                await Task.Delay(120, cts.Token).ConfigureAwait(false);
                if (_disposed || cts.IsCancellationRequested)
                {
                    return;
                }

                var snapshot = await GetSnapshotAsync(cts.Token, forceRefresh: false).ConfigureAwait(false);
                if (!_disposed && !cts.IsCancellationRequested)
                {
                    MediaChanged?.Invoke(this, snapshot);
                }
            }
            catch (OperationCanceledException)
            {
            }
            catch
            {
            }
            finally
            {
                if (Interlocked.CompareExchange(ref _notifyDebounceCts, null, cts) == cts)
                {
                    cts.Dispose();
                }
            }
        }, CancellationToken.None);
    }

    public static string FriendlySourceName(string appUserModelId)
    {
        var id = (appUserModelId ?? string.Empty).ToLowerInvariant();
        if (id.Contains("cloudmusic") || id.Contains("netease")) return "网易云音乐";
        if (id.Contains("msedge")) return "Edge";
        if (id.Contains("chrome")) return "Chrome";
        if (id.Contains("firefox")) return "Firefox";
        if (id.Contains("spotify")) return "Spotify";
        if (id.Contains("qqmusic")) return "QQ音乐";
        if (id.Contains("microsoft.zune") || id.Contains("media.player")) return "媒体播放器";
        return string.IsNullOrWhiteSpace(appUserModelId) ? "其他应用" : appUserModelId;
    }

    private static MediaStatus CloneSnapshot(MediaStatus source) => new()
    {
        Title = source.Title,
        Artist = source.Artist,
        Source = source.Source,
        State = source.State
    };

    private static MediaStatus Empty() => new()
    {
        Title = string.Empty,
        Artist = string.Empty,
        Source = string.Empty,
        State = "stopped"
    };

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }

        _disposed = true;
        MediaChanged = null;

        var pending = Interlocked.Exchange(ref _notifyDebounceCts, null);
        if (pending is not null)
        {
            try { pending.Cancel(); } catch (ObjectDisposedException) { }
            pending.Dispose();
        }

        if (_syncLock.Wait(500))
        {
            try
            {
                ResetManagerLocked();
            }
            finally
            {
                _syncLock.Release();
            }
        }
        else
        {
            ResetManagerLocked();
        }

        _syncLock.Dispose();
    }
}
