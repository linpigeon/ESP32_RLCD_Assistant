using System.Buffers.Binary;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Text;
using Concentus;
using Concentus.Enums;
using NAudio.Wave;

namespace Esp32AssistantManager.Services;

public sealed class Esp32AudioService : IDisposable
{
    private const int SampleRate = 16000;
    private const int FrameSamples = 960;
    private const int PreRollFrames = 6;
    private const int MinActiveFrames = 2;
    private const double MinNoiseFloor = 0.0015;
    private const double MaxNoiseFloor = 0.025;
    private const double DefaultNoiseFloor = 0.004;
    private const double HighPassAlpha = 0.96953125;
    private const int HeaderSize = 12;
    private const int HmacSize = 32;
    private const byte MicrophoneFrame = 0;
    private const byte SessionStart = 1;
    private const byte PlaybackBegin = 2;
    private const byte PlaybackFrame = 3;
    private const byte PlaybackEnd = 4;
    private const byte SessionStop = 5;
    public const byte WakeEvent = 6;
    public const byte SpeechStart = 7;
    public const byte SpeechEnd = 8;
    public const byte BargeIn = 9;
    private const byte Opus16K = 1;

    private readonly IOpusDecoder _decoder = OpusCodecFactory.CreateDecoder(SampleRate, 1);
    private readonly List<short> _utterance = [];
    private readonly List<short> _preRoll = [];
    private readonly object _stateLock = new();
    private UdpClient? _udp;
    private CancellationTokenSource? _cancellation;
    private CancellationTokenSource? _playbackCancellation;
    private Task? _receiveTask;
    private TaskCompletionSource _firstFrame = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private TaskCompletionSource<bool>? _wakeAckTcs;
    private uint _pendingWakeAckSeq;
    private DateTimeOffset _lastVoiceAt;
    private double _noiseFloor = DefaultNoiseFloor;
    private int _activeFrames;
    private bool _hasVoice;
    private bool _speechEnabled = true;
    private bool _playing;
    private uint _playbackSequence;
    private uint _controlSequence;
    private byte[] _tokenKey = [];
    private bool _disposed;

    public event EventHandler<BoardUtteranceEventArgs>? UtteranceDetected;
    public event EventHandler<string>? MicrophoneConnected;
    public event EventHandler<string>? ReceiveFailed;
    public event EventHandler? BoardWakeDetected;
    public event EventHandler? BoardSpeechStarted;
    public event EventHandler? BoardSpeechEnded;
    public event EventHandler? BargeInDetected;

    public bool SpeechEnabled
    {
        get => _speechEnabled;
        set
        {
            _speechEnabled = value;
            if (!value)
            {
                ResetUtterance();
            }
        }
    }

    public async Task StartAsync(string deviceEndpoint, string adminToken, CancellationToken cancellationToken, int audioPort = 6000)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        if (_udp is not null)
        {
            return;
        }

        var trimmedToken = (adminToken ?? string.Empty).Trim();
        if (trimmedToken.Length != 64)
        {
            throw new InvalidOperationException("请先在设置中填写 64 位管理令牌，新固件 EAV1 语音控制包需要 HMAC-SHA256 鉴权。");
        }

        var address = ParseAddress(deviceEndpoint);
        var udp = new UdpClient(0) { Client = { ReceiveBufferSize = 64 * 1024 } };
        var cancellation = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        _tokenKey = Encoding.ASCII.GetBytes(trimmedToken);
        var epochSec = (uint)Math.Max(1, DateTimeOffset.UtcNow.ToUnixTimeSeconds());
        _controlSequence = _controlSequence >= epochSec ? _controlSequence : epochSec - 1;
        _udp = udp;
        _cancellation = cancellation;
        _firstFrame = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        _speechEnabled = true;
        try
        {
            udp.Connect(new IPEndPoint(address, audioPort));
            _receiveTask = ReceiveLoopAsync(udp, cancellation.Token);
            var startPacket = CreateSignedControlPacket(SessionStart, NextControlSequence(), _tokenKey);
            for (var delay = 0; delay <= 400; delay += 100)
            {
                await udp.SendAsync(startPacket, cancellation.Token).ConfigureAwait(false);
                if (delay < 400)
                {
                    await Task.Delay(100, cancellation.Token).ConfigureAwait(false);
                }
            }

            using var readyDelayCts = CancellationTokenSource.CreateLinkedTokenSource(cancellation.Token);
            var ready = await Task.WhenAny(
                _firstFrame.Task,
                Task.Delay(TimeSpan.FromSeconds(6), readyDelayCts.Token)).ConfigureAwait(false);
            if (ready == _firstFrame.Task)
            {
                await readyDelayCts.CancelAsync().ConfigureAwait(false);
            }
            else
            {
                throw new InvalidOperationException("未收到 ESP32 音频，请确认新固件、设备 UDP 地址和 6000 端口。音频需要 UDP，不能经 BLE 传输。");
            }
        }
        catch
        {
            await CleanupAsync(false).ConfigureAwait(false);
            throw;
        }
    }

    private async Task ReceiveLoopAsync(UdpClient udp, CancellationToken cancellationToken)
    {
        try
        {
            while (!cancellationToken.IsCancellationRequested)
            {
                var result = await udp.ReceiveAsync(cancellationToken).ConfigureAwait(false);
                var packet = result.Buffer;
                if (packet.Length < HeaderSize || packet[0] != (byte)'E' || packet[1] != (byte)'A' ||
                    packet[2] != (byte)'V' || packet[3] != (byte)'1')
                {
                    continue;
                }

                var payloadLength = BinaryPrimitives.ReadUInt16LittleEndian(packet.AsSpan(6, 2));
                if (packet.Length != HeaderSize + payloadLength)
                {
                    continue;
                }

                var packetType = packet[4];
                if (packetType == SessionStart && payloadLength == 0)
                {
                    if (_firstFrame.TrySetResult())
                    {
                        MicrophoneConnected?.Invoke(this, "ESP32 麦克风已连接");
                    }
                    continue;
                }

                if (packetType is WakeEvent or SpeechStart or SpeechEnd or BargeIn)
                {
                    if (!VerifySignedControlPacket(packet, _tokenKey))
                    {
                        continue;
                    }
                    if (_firstFrame.TrySetResult())
                    {
                        MicrophoneConnected?.Invoke(this, "ESP32 麦克风已连接");
                    }
                    var seq = BinaryPrimitives.ReadUInt32LittleEndian(packet.AsSpan(8, 4));
                    HandleBoardControlEvent(packetType, seq);
                    continue;
                }

                if (packetType != MicrophoneFrame || packet[5] != Opus16K || _playing)
                {
                    continue;
                }

                if (_firstFrame.TrySetResult())
                {
                    MicrophoneConnected?.Invoke(this, "ESP32 麦克风已连接");
                }

                var pcm = new short[FrameSamples];
                int decoded;
                try
                {
                    decoded = _decoder.Decode(packet.AsSpan(HeaderSize, payloadLength), pcm.AsSpan(), FrameSamples, false);
                }
                catch (OpusException)
                {
                    continue;
                }
                if (decoded != FrameSamples)
                {
                    continue;
                }

                ProcessFrame(pcm);
            }
        }
        catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
        {
        }
        catch (ObjectDisposedException) when (cancellationToken.IsCancellationRequested)
        {
        }
        catch (SocketException) when (cancellationToken.IsCancellationRequested)
        {
        }
        catch (Exception exception)
        {
            ReceiveFailed?.Invoke(this, $"音频接收已中断：{exception.Message}");
        }
    }

    private void HandleBoardControlEvent(byte packetType, uint seq)
    {
        switch (packetType)
        {
            case WakeEvent:
            {
                TaskCompletionSource<bool>? pendingAck = null;
                lock (_stateLock)
                {
                    if (_wakeAckTcs is not null && seq == _pendingWakeAckSeq)
                    {
                        pendingAck = _wakeAckTcs;
                        _wakeAckTcs = null;
                        _pendingWakeAckSeq = 0;
                    }
                }
                if (pendingAck is not null)
                {
                    pendingAck.TrySetResult(true);
                }
                else
                {
                    BoardWakeDetected?.Invoke(this, EventArgs.Empty);
                }
                break;
            }
            case SpeechStart:
                BoardSpeechStarted?.Invoke(this, EventArgs.Empty);
                break;
            case SpeechEnd:
                TryFlushUtterance(forceFromBoardVad: true);
                BoardSpeechEnded?.Invoke(this, EventArgs.Empty);
                break;
            case BargeIn:
                CancelActivePlayback();
                ResetUtterance();
                BargeInDetected?.Invoke(this, EventArgs.Empty);
                break;
        }
    }

    private void CancelActivePlayback()
    {
        CancellationTokenSource? cts;
        lock (_stateLock)
        {
            cts = _playbackCancellation;
        }
        if (cts is not null)
        {
            try
            {
                cts.Cancel();
            }
            catch (ObjectDisposedException)
            {
            }
        }
    }

    private void ProcessFrame(short[] pcm)
    {
        if (!_speechEnabled || _playing)
        {
            return;
        }

        var rms = ComputeRmsWithoutDc(pcm);
        var now = DateTimeOffset.UtcNow;
        var shouldFlush = false;
        lock (_stateLock)
        {
            var startThreshold = Math.Max(0.008, _noiseFloor * 2.6);
            var continueThreshold = Math.Max(0.005, _noiseFloor * 1.7);

            if (!_hasVoice)
            {
                _preRoll.AddRange(pcm);
                var maxPreRollSamples = FrameSamples * PreRollFrames;
                if (_preRoll.Count > maxPreRollSamples)
                {
                    _preRoll.RemoveRange(0, _preRoll.Count - maxPreRollSamples);
                }
                if (rms < startThreshold)
                {
                    _noiseFloor = Math.Clamp(_noiseFloor * 0.92 + rms * 0.08, MinNoiseFloor, MaxNoiseFloor);
                    return;
                }

                _hasVoice = true;
                _activeFrames = 1;
                _lastVoiceAt = now;
                _utterance.Clear();
                _utterance.AddRange(_preRoll);
                _preRoll.Clear();
                return;
            }

            _utterance.AddRange(pcm);
            if (rms >= continueThreshold)
            {
                _activeFrames++;
                _lastVoiceAt = now;
            }

            var silent = now - _lastVoiceAt;
            var minUtteranceSamples = SampleRate * 42 / 100;
            if ((silent > TimeSpan.FromMilliseconds(750) && _utterance.Count >= minUtteranceSamples) ||
                _utterance.Count >= SampleRate * 12)
            {
                shouldFlush = true;
            }
            else if (silent > TimeSpan.FromSeconds(1.8))
            {
                ResetUtteranceLocked();
            }
        }

        if (shouldFlush)
        {
            TryFlushUtterance(forceFromBoardVad: false);
        }
    }

    private void TryFlushUtterance(bool forceFromBoardVad)
    {
        if (forceFromBoardVad && (!_speechEnabled || _playing))
        {
            return;
        }

        short[] snapshot;
        int activeFrames;
        double noiseFloor;
        lock (_stateLock)
        {
            if (!_hasVoice || _utterance.Count == 0)
            {
                return;
            }
            var minUtteranceSamples = SampleRate * 42 / 100;
            if (forceFromBoardVad && _utterance.Count < minUtteranceSamples)
            {
                ResetUtteranceLocked();
                return;
            }
            activeFrames = _activeFrames;
            noiseFloor = _noiseFloor;
            snapshot = _utterance.ToArray();
            ResetUtteranceLocked();
        }

        if (activeFrames < MinActiveFrames)
        {
            return;
        }

        var (processed, stats) = PreprocessSamples(snapshot, noiseFloor);
        var wav = CreateWav(processed);
        if (wav.Length > 44)
        {
            UtteranceDetected?.Invoke(this, new BoardUtteranceEventArgs(wav, stats));
        }
    }

    private void ResetUtterance()
    {
        lock (_stateLock)
        {
            ResetUtteranceLocked();
        }
    }

    private void ResetUtteranceLocked()
    {
        _utterance.Clear();
        _preRoll.Clear();
        _activeFrames = 0;
        _hasVoice = false;
    }

    public static double ComputeRmsWithoutDc(ReadOnlySpan<short> pcm)
    {
        if (pcm.IsEmpty)
        {
            return 0;
        }

        double mean = 0;
        for (var i = 0; i < pcm.Length; i++)
        {
            mean += pcm[i];
        }
        mean /= pcm.Length;

        double sum = 0;
        for (var i = 0; i < pcm.Length; i++)
        {
            var centered = pcm[i] - mean;
            sum += centered * centered;
        }
        return Math.Sqrt(sum / pcm.Length) / 32768.0;
    }

    public static (short[] Processed, AudioUtteranceStats Stats) PreprocessSamples(
        IReadOnlyList<short> rawSamples,
        double noiseFloor = DefaultNoiseFloor)
    {
        var count = rawSamples.Count;
        if (count == 0)
        {
            return ([], new AudioUtteranceStats(0, 0, 0, 1.0, noiseFloor));
        }

        double mean = 0;
        for (var i = 0; i < count; i++)
        {
            mean += rawSamples[i];
        }
        mean /= count;

        var filtered = new double[count];
        double rawSumSq = 0;
        double rawPeak = 0;
        double prevIn = 0;
        double prevOut = 0;
        for (var i = 0; i < count; i++)
        {
            var x = (rawSamples[i] - mean) / 32768.0;
            rawSumSq += x * x;
            var absX = Math.Abs(x);
            if (absX > rawPeak)
            {
                rawPeak = absX;
            }

            var y = HighPassAlpha * (prevOut + x - prevIn);
            prevIn = x;
            prevOut = y;
            filtered[i] = y;
        }

        var rawRms = Math.Sqrt(rawSumSq / count);
        double filteredSumSq = 0;
        double filteredPeak = 0;
        for (var i = 0; i < count; i++)
        {
            var v = filtered[i];
            filteredSumSq += v * v;
            var absV = Math.Abs(v);
            if (absV > filteredPeak)
            {
                filteredPeak = absV;
            }
        }
        var filteredRms = Math.Sqrt(filteredSumSq / count);

        var gain = 1.0;
        if (filteredPeak > 1e-4 && filteredRms > 1e-5)
        {
            var targetPeakGain = 0.78 / filteredPeak;
            var targetRmsGain = 0.12 / filteredRms;
            gain = Math.Min(targetPeakGain, targetRmsGain);
            gain = filteredPeak > 0.95 ? Math.Min(gain, 0.90 / filteredPeak) : Math.Clamp(gain, 1.0, 12.0);
        }

        var output = new short[count];
        for (var i = 0; i < count; i++)
        {
            var scaled = Math.Clamp(filtered[i] * gain, -1.0, 1.0);
            output[i] = (short)Math.Round(scaled * 32767.0);
        }

        var stats = new AudioUtteranceStats(
            Math.Round(count / (double)SampleRate, 2),
            rawRms,
            rawPeak,
            gain,
            noiseFloor);
        return (output, stats);
    }

    public async Task<bool> TryPlayLocalWakeAsync(CancellationToken cancellationToken, int ackTimeoutMs = 250, int localHoldMs = 1180)
    {
        var udp = _udp;
        if (udp is null || _tokenKey.Length != 64)
        {
            return false;
        }

        var seq = NextControlSequence();
        var ackTcs = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        lock (_stateLock)
        {
            _wakeAckTcs = ackTcs;
            _pendingWakeAckSeq = seq;
        }

        var acked = false;
        try
        {
            var packet = CreateSignedControlPacket(WakeEvent, seq, _tokenKey);
            await udp.SendAsync(packet, cancellationToken).ConfigureAwait(false);
            using var ackDelayCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
            var completed = await Task.WhenAny(
                ackTcs.Task,
                Task.Delay(ackTimeoutMs, ackDelayCts.Token)).ConfigureAwait(false);
            if (completed == ackTcs.Task)
            {
                await ackDelayCts.CancelAsync().ConfigureAwait(false);
                acked = await ackTcs.Task.ConfigureAwait(false);
            }
        }
        finally
        {
            lock (_stateLock)
            {
                if (ReferenceEquals(_wakeAckTcs, ackTcs))
                {
                    _wakeAckTcs = null;
                    _pendingWakeAckSeq = 0;
                }
            }
        }

        if (!acked)
        {
            return false;
        }

        _playing = true;
        SpeechEnabled = false;
        using var playbackCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        lock (_stateLock)
        {
            _playbackCancellation = playbackCts;
        }
        try
        {
            if (localHoldMs > 0)
            {
                await Task.Delay(localHoldMs, playbackCts.Token).ConfigureAwait(false);
            }
        }
        catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested)
        {
        }
        finally
        {
            lock (_stateLock)
            {
                if (ReferenceEquals(_playbackCancellation, playbackCts))
                {
                    _playbackCancellation = null;
                }
            }
            ResetUtterance();
            _playing = false;
            SpeechEnabled = !_disposed && _udp is not null;
        }
        return true;
    }

    public async Task PlayAsync(short[] pcm, CancellationToken cancellationToken)
    {
        var udp = _udp ?? throw new InvalidOperationException("ESP32 音频通道尚未启动。");
        _playing = true;
        SpeechEnabled = false;
        _playbackSequence = 0;
        using var playbackCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        lock (_stateLock)
        {
            _playbackCancellation = playbackCts;
        }
        var token = playbackCts.Token;
        var encoder = OpusCodecFactory.CreateEncoder(SampleRate, 1, OpusApplication.OPUS_APPLICATION_VOIP);
        encoder.Bitrate = 32000;
        encoder.Complexity = 5;
        try
        {
            await SendControlAsync(PlaybackBegin, token).ConfigureAwait(false);
            var encoded = new byte[512];
            var frame = new short[FrameSamples];
            for (var offset = 0; offset < pcm.Length; offset += FrameSamples)
            {
                var started = Stopwatch.GetTimestamp();
                Array.Clear(frame);
                var count = Math.Min(FrameSamples, pcm.Length - offset);
                Array.Copy(pcm, offset, frame, 0, count);
                var length = encoder.Encode(frame.AsSpan(), FrameSamples, encoded.AsSpan(), encoded.Length);
                var payload = new byte[length];
                Array.Copy(encoded, payload, length);
                await udp.SendAsync(CreatePacket(PlaybackFrame, ++_playbackSequence, payload), token).ConfigureAwait(false);
                var delay = TimeSpan.FromMilliseconds(58) - Stopwatch.GetElapsedTime(started);
                if (delay > TimeSpan.Zero)
                {
                    await Task.Delay(delay, token).ConfigureAwait(false);
                }
            }

            await Task.Delay(100, token).ConfigureAwait(false);
            await SendControlAsync(PlaybackEnd, token).ConfigureAwait(false);
            await Task.Delay(260, token).ConfigureAwait(false);
        }
        catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested)
        {
            // 板端触发 BargeIn 打断播报，静默结束本轮下发
        }
        finally
        {
            lock (_stateLock)
            {
                if (ReferenceEquals(_playbackCancellation, playbackCts))
                {
                    _playbackCancellation = null;
                }
            }
            ResetUtterance();
            _playing = false;
            SpeechEnabled = !_disposed && _udp is not null;
        }
    }

    public Task StopAsync() => CleanupAsync(true);

    private uint NextControlSequence()
    {
        _controlSequence = _controlSequence == uint.MaxValue ? 1u : _controlSequence + 1u;
        return _controlSequence;
    }

    private async Task SendControlAsync(byte type, CancellationToken cancellationToken)
    {
        if (_udp is not null && _tokenKey.Length == 64)
        {
            var packet = CreateSignedControlPacket(type, NextControlSequence(), _tokenKey);
            await _udp.SendAsync(packet, cancellationToken).ConfigureAwait(false);
        }
    }

    public static byte[] CreateSignedControlPacket(byte type, uint sequence, byte[] tokenKey)
    {
        var packet = new byte[HeaderSize + HmacSize];
        packet[0] = (byte)'E';
        packet[1] = (byte)'A';
        packet[2] = (byte)'V';
        packet[3] = (byte)'1';
        packet[4] = type;
        packet[5] = 0;
        BinaryPrimitives.WriteUInt16LittleEndian(packet.AsSpan(6, 2), HmacSize);
        BinaryPrimitives.WriteUInt32LittleEndian(packet.AsSpan(8, 4), sequence);
        using var hmac = new HMACSHA256(tokenKey);
        var tag = hmac.ComputeHash(packet, 0, HeaderSize);
        tag.CopyTo(packet, HeaderSize);
        return packet;
    }

    public static bool VerifySignedControlPacket(ReadOnlySpan<byte> packet, byte[] tokenKey)
    {
        if (tokenKey is null || tokenKey.Length != 64 || packet.Length != HeaderSize + HmacSize)
        {
            return false;
        }
        if (packet[0] != (byte)'E' || packet[1] != (byte)'A' ||
            packet[2] != (byte)'V' || packet[3] != (byte)'1')
        {
            return false;
        }
        var payloadLength = BinaryPrimitives.ReadUInt16LittleEndian(packet.Slice(6, 2));
        if (payloadLength != HmacSize)
        {
            return false;
        }
        Span<byte> expected = stackalloc byte[HmacSize];
        HMACSHA256.HashData(tokenKey, packet[..HeaderSize], expected);
        return CryptographicOperations.FixedTimeEquals(expected, packet.Slice(HeaderSize, HmacSize));
    }

    private async Task CleanupAsync(bool notifyDevice)
    {
        var udp = _udp;
        var receiveTask = _receiveTask;
        var cancellation = _cancellation;
        if (notifyDevice && udp is not null && _tokenKey.Length == 64)
        {
            try
            {
                var stopPacket = CreateSignedControlPacket(SessionStop, NextControlSequence(), _tokenKey);
                await udp.SendAsync(stopPacket, CancellationToken.None).ConfigureAwait(false);
            }
            catch (Exception exception) when (exception is SocketException or ObjectDisposedException or InvalidOperationException)
            {
            }
        }

        _udp = null;
        _receiveTask = null;
        _cancellation = null;
        _speechEnabled = false;
        _playing = false;
        CancelActivePlayback();
        lock (_stateLock)
        {
            _wakeAckTcs?.TrySetResult(false);
            _wakeAckTcs = null;
            _pendingWakeAckSeq = 0;
        }
        if (cancellation is not null)
        {
            await cancellation.CancelAsync().ConfigureAwait(false);
        }
        udp?.Dispose();
        if (receiveTask is not null)
        {
            try
            {
                await receiveTask.ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
            }
        }
        cancellation?.Dispose();
        ResetUtterance();
    }

    private static byte[] CreatePacket(byte type, uint sequence, byte[] payload)
    {
        var packet = new byte[HeaderSize + payload.Length];
        packet[0] = (byte)'E';
        packet[1] = (byte)'A';
        packet[2] = (byte)'V';
        packet[3] = (byte)'1';
        packet[4] = type;
        packet[5] = type == MicrophoneFrame || type == PlaybackFrame ? Opus16K : (byte)0;
        BinaryPrimitives.WriteUInt16LittleEndian(packet.AsSpan(6, 2), (ushort)payload.Length);
        BinaryPrimitives.WriteUInt32LittleEndian(packet.AsSpan(8, 4), sequence);
        payload.CopyTo(packet, HeaderSize);
        return packet;
    }

    private static byte[] CreateWav(IEnumerable<short> samples)
    {
        using var stream = new MemoryStream();
        using (var writer = new WaveFileWriter(stream, new WaveFormat(SampleRate, 16, 1)))
        {
            foreach (var sample in samples)
            {
                writer.WriteSample(sample / 32768.0f);
            }
        }
        return stream.ToArray();
    }

    private static IPAddress ParseAddress(string endpoint)
    {
        if (!Uri.TryCreate(endpoint.Trim(), UriKind.Absolute, out var uri))
        {
            throw new ArgumentException("设备地址应为 udp://192.168.3.19:5005 这样的地址。");
        }
        if (IPAddress.TryParse(uri.Host, out var address))
        {
            return address;
        }

        var addresses = Dns.GetHostAddresses(uri.Host);
        return addresses.FirstOrDefault(ip => ip.AddressFamily == AddressFamily.InterNetwork)
            ?? throw new ArgumentException("无法解析 ESP32 的 IPv4 地址。");
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }

        _disposed = true;
        CleanupAsync(true).GetAwaiter().GetResult();
        _decoder.ResetState();
    }
}

public sealed record AudioUtteranceStats(
    double DurationSeconds,
    double RawRms,
    double RawPeak,
    double AppliedGain,
    double NoiseFloor);

public sealed class BoardUtteranceEventArgs : EventArgs
{
    public BoardUtteranceEventArgs(byte[] wav, AudioUtteranceStats? stats = null)
    {
        Wav = wav;
        Stats = stats;
    }

    public byte[] Wav { get; }
    public AudioUtteranceStats? Stats { get; }
}
