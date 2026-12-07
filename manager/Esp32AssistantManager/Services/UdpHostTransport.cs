using System.Net.Sockets;

namespace Esp32AssistantManager.Services;

public sealed class UdpHostTransport : IDisposable
{
    private static readonly TimeSpan AckTimeout = TimeSpan.FromMilliseconds(250);
    private UdpClient? _client;
    private string? _endpoint;

    public async Task SendAsync(string endpoint, byte[] packet, uint sequence, CancellationToken cancellationToken)
    {
        if (!Uri.TryCreate(endpoint.Trim(), UriKind.Absolute, out var uri))
        {
            throw new ArgumentException("UDP 地址无效。");
        }

        try
        {
            var key = $"{uri.Host}:{uri.Port}";
            if (_client is null || !string.Equals(_endpoint, key, StringComparison.OrdinalIgnoreCase))
            {
                _client?.Dispose();
                _client = new UdpClient();
                _client.Connect(uri.Host, uri.Port);
                _endpoint = key;
            }

            for (var attempt = 0; attempt < 2; attempt++)
            {
                await _client.SendAsync(packet, packet.Length).WaitAsync(cancellationToken).ConfigureAwait(false);
                var status = await ReceiveAckAsync(_client, sequence, cancellationToken).ConfigureAwait(false);
                if (!status.HasValue)
                {
                    continue;
                }

                if (status.Value == 0 || (attempt == 1 && status.Value == 3))
                {
                    return;
                }

                throw new HostClientException(HostPacket.GetAckError(status.Value));
            }

            throw new HostClientException("等待 UDP ACK 超时，已使用相同序号重传一次。");
        }
        catch (SocketException exception)
        {
            _client?.Dispose();
            _client = null;
            _endpoint = null;
            throw new HostClientException($"UDP 网络错误：{exception.Message}", exception);
        }
    }

    private static async Task<byte?> ReceiveAckAsync(UdpClient client, uint sequence, CancellationToken cancellationToken)
    {
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeout.CancelAfter(AckTimeout);
        try
        {
            while (true)
            {
                var result = await client.ReceiveAsync(timeout.Token).ConfigureAwait(false);
                if (HostPacket.TryParseAck(result.Buffer, sequence, out var status))
                {
                    return status;
                }
            }
        }
        catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested)
        {
            return null;
        }
    }

    public void Dispose()
    {
        _client?.Dispose();
        _client = null;
        _endpoint = null;
    }
}
