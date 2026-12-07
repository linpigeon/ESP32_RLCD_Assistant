using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.Json;

namespace Esp32AssistantManager.Services;

public sealed class WhisperCommandService : IDisposable
{
    private readonly SemaphoreSlim _workerLock = new(1, 1);
    private Process? _worker;
    private bool _ready;
    private bool _disposed;

    public async Task<string> RecognizeAsync(byte[] wav, CancellationToken cancellationToken)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        await _workerLock.WaitAsync(cancellationToken).ConfigureAwait(false);
        var path = Path.Combine(Path.GetTempPath(), $"esp32_voice_{Guid.NewGuid():N}.wav");
        try
        {
            await EnsureWorkerAsync(cancellationToken).ConfigureAwait(false);
            await File.WriteAllBytesAsync(path, wav, cancellationToken).ConfigureAwait(false);
            var request = JsonSerializer.Serialize(new { path });
            await _worker!.StandardInput.WriteLineAsync(request).WaitAsync(cancellationToken).ConfigureAwait(false);
            await _worker.StandardInput.FlushAsync(cancellationToken).ConfigureAwait(false);
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
            timeout.CancelAfter(TimeSpan.FromSeconds(45));
            var line = await _worker.StandardOutput.ReadLineAsync(timeout.Token).ConfigureAwait(false);
            if (string.IsNullOrWhiteSpace(line))
            {
                throw new InvalidOperationException("Whisper 没有返回识别结果。");
            }

            using var result = JsonDocument.Parse(line);
            if (!result.RootElement.GetProperty("ok").GetBoolean())
            {
                throw new InvalidOperationException(result.RootElement.GetProperty("error").GetString());
            }
            return result.RootElement.GetProperty("text").GetString()?.Trim() ?? string.Empty;
        }
        catch
        {
            StopWorker();
            throw;
        }
        finally
        {
            try { File.Delete(path); } catch (IOException) { }
            _workerLock.Release();
        }
    }

    private async Task EnsureWorkerAsync(CancellationToken cancellationToken)
    {
        if (_ready && _worker is { HasExited: false })
        {
            return;
        }

        StopWorker();
        var python = ResolvePythonExecutable();
        var script = Path.Combine(AppContext.BaseDirectory, "tools", "whisper_worker.py");
        if (!File.Exists(script))
        {
            throw new FileNotFoundException("找不到 Whisper worker。", script);
        }

        var start = new ProcessStartInfo
        {
            FileName = python,
            Arguments = $"\"{script}\"",
            WorkingDirectory = AppContext.BaseDirectory,
            UseShellExecute = false,
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            RedirectStandardError = false,
            CreateNoWindow = true
        };
        var utf8NoBom = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false);
        start.Environment["PYTHONUTF8"] = "1";
        start.StandardInputEncoding = utf8NoBom;
        start.StandardOutputEncoding = utf8NoBom;
        _worker = Process.Start(start) ?? throw new InvalidOperationException("无法启动 Whisper worker。");
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeout.CancelAfter(TimeSpan.FromSeconds(120));
        var ready = await _worker.StandardOutput.ReadLineAsync(timeout.Token).ConfigureAwait(false);
        if (string.IsNullOrWhiteSpace(ready))
        {
            throw new InvalidOperationException("Whisper worker 启动失败。");
        }

        using var json = JsonDocument.Parse(ready);
        if (!json.RootElement.GetProperty("ok").GetBoolean())
        {
            throw new InvalidOperationException(json.RootElement.GetProperty("error").GetString());
        }
        _ready = true;
    }

    public static string ResolvePythonExecutable()
    {
        var configured = Environment.GetEnvironmentVariable("WHISPER_PYTHON");
        if (!string.IsNullOrWhiteSpace(configured))
        {
            return configured;
        }

        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (var i = 0; i < 6 && dir is not null; i++, dir = dir.Parent)
        {
            foreach (var venvName in new[] { ".venv-whisper", ".venv" })
            {
                var candidate = Path.Combine(dir.FullName, venvName, "Scripts", "python.exe");
                if (File.Exists(candidate))
                {
                    return candidate;
                }
            }
        }

        return "python";
    }

    private void StopWorker()
    {
        _ready = false;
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
    }
}
