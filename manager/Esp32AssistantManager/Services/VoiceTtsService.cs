using System.Diagnostics;
using System.IO;
using System.Speech.Synthesis;
using System.Text;
using System.Text.Json;
using NAudio.Wave;
using OneCoreSpeechSynthesizer = Windows.Media.SpeechSynthesis.SpeechSynthesizer;

namespace Esp32AssistantManager.Services;

public sealed class VoiceTtsService : IDisposable
{
    public const string PresetXiaoxiao = "xiaoxiao";
    public const string PresetXiaoyi = "xiaoyi";
    public const string PresetYaoyao = "yaoyao";

    private const int TargetSampleRate = 16000;
    private readonly SemaphoreSlim _workerLock = new(1, 1);
    private readonly SemaphoreSlim _wakeCacheLock = new(1, 1);
    private Process? _worker;
    private bool _workerReady;
    private short[]? _cachedWakeManPcm;
    private DateTime _cachedWakeManWriteUtc = DateTime.MinValue;
    private bool _disposed;

    public static string WakeManCachePath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "Esp32AssistantManager",
        "wake_man.wav");

    public static string BundledWakeManPath => Path.Combine(AppContext.BaseDirectory, "tools", "wake_man.wav");

    public static string NormalizePreset(string? preset)
    {
        return preset?.Trim().ToLowerInvariant() switch
        {
            PresetXiaoyi => PresetXiaoyi,
            PresetYaoyao => PresetYaoyao,
            _ => PresetXiaoxiao
        };
    }

    public async Task<short[]> SynthesizeAsync(string text, string preset, CancellationToken cancellationToken)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        var trimmed = (text ?? string.Empty).Trim();
        if (string.IsNullOrEmpty(trimmed))
        {
            return [];
        }

        var normalized = NormalizePreset(preset);
        if (normalized is PresetXiaoxiao or PresetXiaoyi)
        {
            var (voice, rate, pitch) = normalized == PresetXiaoyi
                ? ("zh-CN-XiaoyiNeural", "-2%", "+0Hz")
                : ("zh-CN-XiaoxiaoNeural", "-3%", "+0Hz");
            try
            {
                return await SynthesizeWithEdgeTtsAsync(trimmed, voice, rate, pitch, cancellationToken).ConfigureAwait(false);
            }
            catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
            {
                throw;
            }
            catch
            {
                // 断网或 Edge-TTS 超时时自动回退到本地柔和女声
            }
        }

        return await SynthesizeLocallyAsync(trimmed, preferEnglish: false, cancellationToken).ConfigureAwait(false);
    }

    public async Task<short[]> GetWakeManPcmAsync(CancellationToken cancellationToken)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        var activeFile = File.Exists(WakeManCachePath)
            ? WakeManCachePath
            : File.Exists(BundledWakeManPath)
                ? BundledWakeManPath
                : null;
        var activeWriteUtc = activeFile is not null ? File.GetLastWriteTimeUtc(activeFile) : DateTime.MinValue;

        if (_cachedWakeManPcm is { Length: > 0 } cached && activeWriteUtc == _cachedWakeManWriteUtc)
        {
            return cached;
        }

        await _wakeCacheLock.WaitAsync(cancellationToken).ConfigureAwait(false);
        try
        {
            if (_cachedWakeManPcm is { Length: > 0 } alreadyLoaded && activeWriteUtc == _cachedWakeManWriteUtc)
            {
                return alreadyLoaded;
            }

            if (activeFile is not null)
            {
                try
                {
                    var fromDisk = DecodeAudioFileToPcm16k(activeFile);
                    if (fromDisk.Length > 0)
                    {
                        _cachedWakeManPcm = fromDisk;
                        _cachedWakeManWriteUtc = activeWriteUtc;
                        return fromDisk;
                    }
                }
                catch
                {
                }
            }

            short[] pcm;
            try
            {
                pcm = await SynthesizeWithEdgeTtsAsync("Man!", "en-US-GuyNeural", "-12%", "-6Hz", cancellationToken).ConfigureAwait(false);
            }
            catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
            {
                throw;
            }
            catch
            {
                pcm = await SynthesizeLocallyAsync("Man!", preferEnglish: true, cancellationToken).ConfigureAwait(false);
            }

            if (pcm.Length > 0)
            {
                _cachedWakeManPcm = pcm;
                SavePcm16kWavBestEffort(WakeManCachePath, pcm);
                _cachedWakeManWriteUtc = File.Exists(WakeManCachePath) ? File.GetLastWriteTimeUtc(WakeManCachePath) : DateTime.MinValue;
            }
            return pcm;
        }
        finally
        {
            _wakeCacheLock.Release();
        }
    }

    private async Task<short[]> SynthesizeWithEdgeTtsAsync(
        string text,
        string voice,
        string rate,
        string pitch,
        CancellationToken cancellationToken)
    {
        await _workerLock.WaitAsync(cancellationToken).ConfigureAwait(false);
        var tempMp3 = Path.Combine(Path.GetTempPath(), $"esp32_tts_{Guid.NewGuid():N}.mp3");
        try
        {
            await EnsureWorkerAsync(cancellationToken).ConfigureAwait(false);
            var payload = JsonSerializer.Serialize(new
            {
                text,
                voice,
                rate,
                pitch,
                @out = tempMp3
            });
            await _worker!.StandardInput.WriteLineAsync(payload).WaitAsync(cancellationToken).ConfigureAwait(false);
            await _worker.StandardInput.FlushAsync(cancellationToken).ConfigureAwait(false);

            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
            timeout.CancelAfter(TimeSpan.FromSeconds(15));
            var line = await _worker.StandardOutput.ReadLineAsync(timeout.Token).ConfigureAwait(false);
            if (string.IsNullOrWhiteSpace(line))
            {
                throw new InvalidOperationException("TTS worker 未返回结果。");
            }

            using var result = JsonDocument.Parse(line);
            if (!result.RootElement.GetProperty("ok").GetBoolean())
            {
                throw new InvalidOperationException(result.RootElement.GetProperty("error").GetString());
            }

            return DecodeAudioFileToPcm16k(tempMp3);
        }
        catch
        {
            StopWorker();
            throw;
        }
        finally
        {
            try { File.Delete(tempMp3); } catch (IOException) { }
            _workerLock.Release();
        }
    }

    private async Task EnsureWorkerAsync(CancellationToken cancellationToken)
    {
        if (_workerReady && _worker is { HasExited: false })
        {
            return;
        }

        StopWorker();
        var script = Path.Combine(AppContext.BaseDirectory, "tools", "tts_worker.py");
        if (!File.Exists(script))
        {
            throw new FileNotFoundException("找不到 TTS worker。", script);
        }

        var utf8NoBom = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false);
        var start = new ProcessStartInfo
        {
            FileName = WhisperCommandService.ResolvePythonExecutable(),
            Arguments = $"\"{script}\"",
            WorkingDirectory = AppContext.BaseDirectory,
            UseShellExecute = false,
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            RedirectStandardError = false,
            CreateNoWindow = true,
            StandardInputEncoding = utf8NoBom,
            StandardOutputEncoding = utf8NoBom
        };
        start.Environment["PYTHONUTF8"] = "1";

        _worker = Process.Start(start) ?? throw new InvalidOperationException("无法启动 TTS worker。");
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeout.CancelAfter(TimeSpan.FromSeconds(15));
        var ready = await _worker.StandardOutput.ReadLineAsync(timeout.Token).ConfigureAwait(false);
        if (string.IsNullOrWhiteSpace(ready))
        {
            throw new InvalidOperationException("TTS worker 启动失败。");
        }

        using var json = JsonDocument.Parse(ready);
        if (!json.RootElement.GetProperty("ok").GetBoolean())
        {
            throw new InvalidOperationException(json.RootElement.GetProperty("error").GetString());
        }
        _workerReady = true;
    }

    private static async Task<short[]> SynthesizeLocallyAsync(string text, bool preferEnglish, CancellationToken cancellationToken)
    {
        try
        {
            return await SynthesizeWithOneCoreAsync(text, preferEnglish, cancellationToken).ConfigureAwait(false);
        }
        catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
        {
            throw;
        }
        catch
        {
            return await Task.Run(() => SynthesizeWithSapi(text, preferEnglish), cancellationToken).ConfigureAwait(false);
        }
    }

    private static async Task<short[]> SynthesizeWithOneCoreAsync(string text, bool preferEnglish, CancellationToken cancellationToken)
    {
        using var synth = new OneCoreSpeechSynthesizer();
        var voices = OneCoreSpeechSynthesizer.AllVoices;
        if (preferEnglish)
        {
            var voice = voices.FirstOrDefault(v => v.Language.StartsWith("en", StringComparison.OrdinalIgnoreCase) &&
                                                   v.Gender == Windows.Media.SpeechSynthesis.VoiceGender.Male)
                     ?? voices.FirstOrDefault(v => v.Language.StartsWith("en", StringComparison.OrdinalIgnoreCase));
            if (voice is not null)
            {
                synth.Voice = voice;
            }
        }
        else
        {
            var voice = voices.FirstOrDefault(v => v.DisplayName.Contains("Yaoyao", StringComparison.OrdinalIgnoreCase))
                     ?? voices.FirstOrDefault(v => v.DisplayName.Contains("Xiaoxiao", StringComparison.OrdinalIgnoreCase))
                     ?? voices.FirstOrDefault(v => v.Language.StartsWith("zh", StringComparison.OrdinalIgnoreCase) &&
                                                   v.Gender == Windows.Media.SpeechSynthesis.VoiceGender.Female)
                     ?? voices.FirstOrDefault(v => v.Language.StartsWith("zh", StringComparison.OrdinalIgnoreCase));
            if (voice is not null)
            {
                synth.Voice = voice;
            }
            synth.Options.SpeakingRate = 0.96;
            synth.Options.AudioPitch = 1.02;
        }

        using var synthesisStream = await synth.SynthesizeTextToStreamAsync(text).AsTask(cancellationToken).ConfigureAwait(false);
        using var netStream = synthesisStream.AsStreamForRead();
        using var memory = new MemoryStream();
        await netStream.CopyToAsync(memory, cancellationToken).ConfigureAwait(false);
        memory.Position = 0;
        return DecodeWavStreamToPcm16k(memory);
    }

    private static short[] SynthesizeWithSapi(string text, bool preferEnglish)
    {
        using var stream = new MemoryStream();
        using (var speaker = new SpeechSynthesizer { Volume = 88, Rate = preferEnglish ? -1 : 0 })
        {
            var installed = speaker.GetInstalledVoices().Where(v => v.Enabled).Select(v => v.VoiceInfo).ToList();
            var chosen = preferEnglish
                ? installed.FirstOrDefault(v => v.Culture.Name.StartsWith("en", StringComparison.OrdinalIgnoreCase))
                : installed.FirstOrDefault(v => v.Culture.Name.StartsWith("zh", StringComparison.OrdinalIgnoreCase) && v.Gender == VoiceGender.Female)
                  ?? installed.FirstOrDefault(v => v.Culture.Name.StartsWith("zh", StringComparison.OrdinalIgnoreCase));
            if (chosen is not null)
            {
                speaker.SelectVoice(chosen.Name);
            }
            speaker.SetOutputToWaveStream(stream);
            speaker.Speak(text);
        }
        stream.Position = 0;
        return DecodeWavStreamToPcm16k(stream);
    }

    private static short[] DecodeAudioFileToPcm16k(string path)
    {
        using var reader = new MediaFoundationReader(path);
        return ResampleProviderToPcm16k(reader);
    }

    private static short[] DecodeWavStreamToPcm16k(Stream wavStream)
    {
        using var reader = new WaveFileReader(wavStream);
        return ResampleProviderToPcm16k(reader);
    }

    private static short[] ResampleProviderToPcm16k(IWaveProvider source)
    {
        var targetFormat = new WaveFormat(TargetSampleRate, 16, 1);
        using var resampler = new MediaFoundationResampler(source, targetFormat) { ResamplerQuality = 60 };
        using var pcmStream = new MemoryStream();
        var buffer = new byte[4096];
        int read;
        while ((read = resampler.Read(buffer, 0, buffer.Length)) > 0)
        {
            pcmStream.Write(buffer, 0, read);
        }

        var bytes = pcmStream.ToArray();
        var pcm = new short[bytes.Length / 2];
        Buffer.BlockCopy(bytes, 0, pcm, 0, pcm.Length * 2);
        return pcm;
    }

    private static void SavePcm16kWavBestEffort(string path, short[] pcm)
    {
        try
        {
            var dir = Path.GetDirectoryName(path);
            if (!string.IsNullOrEmpty(dir))
            {
                Directory.CreateDirectory(dir);
            }
            using var writer = new WaveFileWriter(path, new WaveFormat(TargetSampleRate, 16, 1));
            writer.WriteSamples(pcm, 0, pcm.Length);
        }
        catch (Exception exception) when (exception is IOException or UnauthorizedAccessException)
        {
        }
    }

    private void StopWorker()
    {
        _workerReady = false;
        if (_worker is not null)
        {
            try
            {
                if (!_worker.HasExited)
                {
                    _worker.Kill(true);
                }
            }
            catch (InvalidOperationException)
            {
            }
            _worker.Dispose();
            _worker = null;
        }
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }

        _disposed = true;
        StopWorker();
        _workerLock.Dispose();
        _wakeCacheLock.Dispose();
    }
}
