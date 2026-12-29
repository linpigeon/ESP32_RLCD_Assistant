using System.Collections.Concurrent;
using System.Globalization;
using Windows.Foundation;
using Windows.Devices.Bluetooth;
using Windows.Devices.Bluetooth.Advertisement;
using Windows.Devices.Bluetooth.GenericAttributeProfile;
using Windows.Storage.Streams;
using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.Services;

public sealed class BleHostTransport : IDisposable
{
    private static readonly Guid ServiceUuid = new("6e400001-b5a3-f393-e0a9-e50e24dcca9e");
    private static readonly Guid RxUuid = new("6e400002-b5a3-f393-e0a9-e50e24dcca9e");
    private static readonly Guid TxUuid = new("6e400003-b5a3-f393-e0a9-e50e24dcca9e");
    private static readonly TimeSpan AckTimeout = TimeSpan.FromMilliseconds(1500);

    private BluetoothLEDevice? _device;
    private GattDeviceService? _service;
    private GattCharacteristic? _rx;
    private GattCharacteristic? _tx;
    private GattSession? _session;
    private ulong _connectedAddress;
    private uint _pendingSequence;
    private TaskCompletionSource<byte>? _pendingAck;

    public async Task<IReadOnlyList<BleDeviceInfo>> ScanAsync(CancellationToken cancellationToken)
    {
        var devices = new ConcurrentDictionary<ulong, BleDeviceInfo>();
        var watcher = new BluetoothLEAdvertisementWatcher { ScanningMode = BluetoothLEScanningMode.Active };
        TypedEventHandler<BluetoothLEAdvertisementWatcher, BluetoothLEAdvertisementReceivedEventArgs> received = (_, args) =>
        {
            var name = args.Advertisement.LocalName;
            if (!string.Equals(name, "RLCD-Assistant", StringComparison.OrdinalIgnoreCase))
            {
                return;
            }

            devices[args.BluetoothAddress] = new BleDeviceInfo
            {
                Address = FormatAddress(args.BluetoothAddress),
                Name = name,
                SignalStrength = args.RawSignalStrengthInDBm
            };
        };

        watcher.Received += received;
        try
        {
            watcher.Start();
            await Task.Delay(TimeSpan.FromSeconds(4), cancellationToken).ConfigureAwait(false);
        }
        finally
        {
            watcher.Stop();
            watcher.Received -= received;
        }

        return devices.Values.OrderByDescending(device => device.SignalStrength).ThenBy(device => device.Address).ToArray();
    }

    public async Task<int> GetMaximumPacketLengthAsync(string endpoint, CancellationToken cancellationToken)
    {
        await EnsureConnectedAsync(endpoint, cancellationToken).ConfigureAwait(false);
        return checked((int)_session!.MaxPduSize - 3);
    }

    public async Task SendAsync(string endpoint, byte[] packet, uint sequence, CancellationToken cancellationToken)
    {
        await EnsureConnectedAsync(endpoint, cancellationToken).ConfigureAwait(false);
        var maximumPacketLength = checked((int)_session!.MaxPduSize - 3);
        if (maximumPacketLength <= 0 || packet.Length > maximumPacketLength)
        {
            throw new ArgumentException($"BLE 数据包为 {packet.Length} 字节，当前 MTU 仅允许 {Math.Max(0, maximumPacketLength)} 字节，请减少负载字段。");
        }

        _pendingSequence = sequence;
        _pendingAck = new TaskCompletionSource<byte>(TaskCreationOptions.RunContinuationsAsynchronously);
        try
        {
            using var writer = new DataWriter();
            writer.WriteBytes(packet);
            var writeStatus = await _rx!.WriteValueAsync(writer.DetachBuffer(), GattWriteOption.WriteWithResponse)
                .AsTask(cancellationToken).ConfigureAwait(false);
            if (writeStatus != GattCommunicationStatus.Success)
            {
                throw new HostClientException($"BLE RX 写入失败：{writeStatus}。");
            }

            var status = await WaitForAckAsync(cancellationToken).ConfigureAwait(false);
            if (status != 0)
            {
                throw new HostClientException(HostPacket.GetAckError(status));
            }
        }
        catch
        {
            Disconnect();
            throw;
        }
        finally
        {
            _pendingAck = null;
        }
    }

    private async Task EnsureConnectedAsync(string endpoint, CancellationToken cancellationToken)
    {
        var address = ParseAddress(endpoint);
        if (_device is not null &&
            _connectedAddress == address &&
            _device.ConnectionStatus == BluetoothConnectionStatus.Connected &&
            _rx is not null &&
            _tx is not null &&
            _session is not null)
        {
            return;
        }

        Disconnect();
        try
        {
            _device = await BluetoothLEDevice.FromBluetoothAddressAsync(address).AsTask(cancellationToken).ConfigureAwait(false);
            if (_device is null)
            {
                throw new HostClientException("找不到 BLE 设备，请扫描设备或检查蓝牙地址。");
            }
            _device.ConnectionStatusChanged += OnConnectionStatusChanged;

            _session = await GattSession.FromDeviceIdAsync(_device.BluetoothDeviceId).AsTask(cancellationToken).ConfigureAwait(false);
            if (_session is null)
            {
                throw new HostClientException("无法建立 BLE GATT 会话。");
            }
            _session.MaintainConnection = true;

            var services = await _device.GetGattServicesAsync(BluetoothCacheMode.Uncached).AsTask(cancellationToken).ConfigureAwait(false);
            EnsureSuccess(services.Status, "读取 BLE 服务失败");
            GattDeviceService? matchedService = null;
            foreach (var service in services.Services)
            {
                if (matchedService is null && service.Uuid == ServiceUuid)
                {
                    matchedService = service;
                }
                else
                {
                    service.Dispose();
                }
            }
            _service = matchedService
                ?? throw new HostClientException("设备未提供 Nordic UART 风格服务，请确认固件版本。");

            var characteristics = await _service.GetCharacteristicsAsync(BluetoothCacheMode.Uncached).AsTask(cancellationToken).ConfigureAwait(false);
            EnsureSuccess(characteristics.Status, "读取 BLE 特征失败");
            _rx = characteristics.Characteristics.FirstOrDefault(characteristic => characteristic.Uuid == RxUuid)
                ?? throw new HostClientException("设备缺少 BLE RX 特征。");
            _tx = characteristics.Characteristics.FirstOrDefault(characteristic => characteristic.Uuid == TxUuid)
                ?? throw new HostClientException("设备缺少 BLE TX 特征。");

            _tx.ValueChanged += OnTxValueChanged;
            var notifyStatus = await _tx.WriteClientCharacteristicConfigurationDescriptorAsync(
                GattClientCharacteristicConfigurationDescriptorValue.Notify).AsTask(cancellationToken).ConfigureAwait(false);
            EnsureSuccess(notifyStatus, "订阅 BLE TX 通知失败");
            _connectedAddress = address;
        }
        catch
        {
            Disconnect();
            throw;
        }
    }

    private async Task<byte> WaitForAckAsync(CancellationToken cancellationToken)
    {
        var acknowledgment = _pendingAck!.Task;
        using var delayCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        var timeout = Task.Delay(AckTimeout, delayCts.Token);
        var completed = await Task.WhenAny(acknowledgment, timeout).ConfigureAwait(false);
        if (completed == acknowledgment)
        {
            await delayCts.CancelAsync().ConfigureAwait(false);
            return await acknowledgment.ConfigureAwait(false);
        }

        cancellationToken.ThrowIfCancellationRequested();
        throw new HostClientException("等待 BLE TX ACK 超时。");
    }

    private void OnTxValueChanged(GattCharacteristic sender, GattValueChangedEventArgs args)
    {
        using var reader = DataReader.FromBuffer(args.CharacteristicValue);
        var bytes = new byte[reader.UnconsumedBufferLength];
        reader.ReadBytes(bytes);
        if (HostPacket.TryParseAck(bytes, _pendingSequence, out var status))
        {
            _pendingAck?.TrySetResult(status);
        }
    }

    private static void EnsureSuccess(GattCommunicationStatus status, string message)
    {
        if (status != GattCommunicationStatus.Success)
        {
            throw new HostClientException($"{message}：{status}。");
        }
    }

    public static bool IsValidAddress(string endpoint)
    {
        try
        {
            ParseAddress(endpoint);
            return true;
        }
        catch (ArgumentException)
        {
            return false;
        }
    }

    private static ulong ParseAddress(string endpoint)
    {
        var value = endpoint.Trim();
        if (value.StartsWith("ble://", StringComparison.OrdinalIgnoreCase))
        {
            value = value[6..];
        }

        value = value.Replace(":", string.Empty).Replace("-", string.Empty);
        if (value.Length != 12 || !ulong.TryParse(value, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out var address))
        {
            throw new ArgumentException("BLE 地址应为 12 位十六进制，例如 28:84:85:AC:8A:0A。");
        }

        return address;
    }

    private static string FormatAddress(ulong address)
    {
        var hex = address.ToString("X12", CultureInfo.InvariantCulture);
        return string.Join(':', Enumerable.Range(0, 6).Select(index => hex.Substring(index * 2, 2)));
    }

    private void OnConnectionStatusChanged(BluetoothLEDevice sender, object args)
    {
        if (sender.ConnectionStatus == BluetoothConnectionStatus.Disconnected)
        {
            _pendingAck?.TrySetCanceled();
        }
    }

    private void Disconnect()
    {
        if (_device is not null)
        {
            _device.ConnectionStatusChanged -= OnConnectionStatusChanged;
        }
        if (_tx is not null)
        {
            _tx.ValueChanged -= OnTxValueChanged;
        }

        _pendingAck?.TrySetCanceled();
        _pendingAck = null;
        _rx = null;
        _tx = null;
        _service?.Dispose();
        _service = null;
        _session?.Dispose();
        _session = null;
        _device?.Dispose();
        _device = null;
        _connectedAddress = 0;
    }

    public void Dispose() => Disconnect();
}
