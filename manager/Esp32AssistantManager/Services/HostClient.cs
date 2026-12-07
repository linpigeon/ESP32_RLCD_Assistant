using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.Services;

public sealed class HostClient : IDisposable
{
    private readonly Guid _sessionGuid = Guid.NewGuid();
    private readonly SemaphoreSlim _sendLock = new(1, 1);
    private readonly UdpHostTransport _udpTransport = new();
    private readonly BleHostTransport _bleTransport = new();
    private uint _sequence;

    public string SessionId => _sessionGuid.ToString("N");
    public uint LastSequence => _sequence;

    public async Task<HostStatusResponse> PublishAsync(
        string connectionMode,
        string endpoint,
        string token,
        HostStatusSnapshot snapshot,
        CancellationToken cancellationToken = default)
    {
        HostStatusValidator.ValidateConnection(connectionMode, endpoint, token);
        HostStatusValidator.ValidateContent(snapshot);

        await _sendLock.WaitAsync(cancellationToken).ConfigureAwait(false);
        try
        {
            snapshot.SessionId = SessionId;
            snapshot.SentAt = DateTimeOffset.UtcNow.ToUnixTimeSeconds();
            if (connectionMode == "ble")
            {
                await PublishBleAsync(endpoint, token.Trim(), snapshot, cancellationToken).ConfigureAwait(false);
            }
            else
            {
                snapshot.Sequence = NextSequence();
                var packet = HostPacket.Create(_sessionGuid, snapshot.Sequence, snapshot, token.Trim());
                await _udpTransport.SendAsync(endpoint, packet, snapshot.Sequence, cancellationToken).ConfigureAwait(false);
            }

            return new HostStatusResponse
            {
                Ok = true,
                Sequence = snapshot.Sequence,
                StaleAfterMilliseconds = 30000
            };
        }
        catch (HostClientException exception) when (snapshot.View == "media" && exception.Message.Contains("ACK 1", StringComparison.Ordinal))
        {
            throw new HostClientException("设备拒绝媒体视图（ACK 1）。当前设备仍在运行旧固件，请刷入支持 media=5 的新固件。", exception);
        }
        finally
        {
            _sendLock.Release();
        }
    }

    private async Task PublishBleAsync(string endpoint, string token, HostStatusSnapshot snapshot, CancellationToken cancellationToken)
    {
        var maximumPacketLength = await _bleTransport.GetMaximumPacketLengthAsync(endpoint, cancellationToken).ConfigureAwait(false);
        if (_sequence == uint.MaxValue)
        {
            throw new InvalidOperationException("推送序号已达到上限，请重启上位机以创建新会话。");
        }

        var nextSequence = _sequence + 1;
        var completePacket = HostPacket.Create(_sessionGuid, nextSequence, snapshot, token);
        if (completePacket.Length <= maximumPacketLength)
        {
            snapshot.Sequence = nextSequence;
            _sequence = nextSequence;
            await _bleTransport.SendAsync(endpoint, completePacket, nextSequence, cancellationToken).ConfigureAwait(false);
            return;
        }

        var parts = new[]
        {
            (Sections: HostPacketSections.Hostname | HostPacketSections.Resources, Name: "资源"),
            (Sections: HostPacketSections.Providers, Name: "额度"),
            (Sections: HostPacketSections.Ai, Name: "AI"),
            (Sections: HostPacketSections.Media, Name: "媒体")
        };
        for (var index = 0; index < parts.Length; index++)
        {
            snapshot.Sequence = NextSequence();
            var packet = HostPacket.Create(_sessionGuid, snapshot.Sequence, snapshot, token, parts[index].Sections, includeView: index == 0);
            if (packet.Length > maximumPacketLength)
            {
                throw new ArgumentException($"BLE {parts[index].Name}分包为 {packet.Length} 字节，超过当前 MTU 允许的 {maximumPacketLength} 字节，请减少该部分字段。");
            }

            await _bleTransport.SendAsync(endpoint, packet, snapshot.Sequence, cancellationToken).ConfigureAwait(false);
        }
    }

    private uint NextSequence()
    {
        if (_sequence == uint.MaxValue)
        {
            throw new InvalidOperationException("推送序号已达到上限，请重启上位机以创建新会话。");
        }

        return ++_sequence;
    }

    public async Task<IReadOnlyList<BleDeviceInfo>> ScanBleDevicesAsync(CancellationToken cancellationToken = default)
    {
        await _sendLock.WaitAsync(cancellationToken).ConfigureAwait(false);
        try
        {
            return await _bleTransport.ScanAsync(cancellationToken).ConfigureAwait(false);
        }
        finally
        {
            _sendLock.Release();
        }
    }

    public void Dispose()
    {
        _udpTransport.Dispose();
        _bleTransport.Dispose();
        _sendLock.Dispose();
    }
}

public sealed class HostClientException : Exception
{
    public HostClientException(string message, Exception? innerException = null)
        : base(message, innerException)
    {
    }
}
