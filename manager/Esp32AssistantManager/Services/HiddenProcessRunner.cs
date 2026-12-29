using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace Esp32AssistantManager.Services;

public sealed record HiddenProcessResult(int ExitCode, string StandardOutput, string StandardError);

/// <summary>
/// 在独立的 Win32 隐藏桌面（CreateDesktopW）下配合 CREATE_NO_WINDOW + STARTF_USESHOWWINDOW(SW_HIDE)
/// 启动命令行进程并捕获 UTF-8 标准输出/错误。
/// 即使目标 CLI 内部再次拉起 cmd / powershell / conhost / CREATE_NEW_CONSOLE 子进程，
/// 所有窗口也仅存在于隐藏桌面，绝不会在用户当前桌面短暂闪现。
/// </summary>
public static class HiddenProcessRunner
{
    private const uint GenericAll = 0x10000000;
    private const uint StartfUseShowWindow = 0x00000001;
    private const uint StartfUseStdHandles = 0x00000100;
    private const ushort SwHide = 0;
    private const uint CreateSuspended = 0x00000004;
    private const uint DetachedProcess = 0x00000008;
    private const uint CreateUnicodeEnvironment = 0x00000400;
    private const uint CreateNoWindow = 0x08000000;
    private const uint HandleFlagInherit = 0x00000001;
    private const int JobObjectExtendedLimitInformation = 9;
    private const uint JobObjectLimitKillOnJobClose = 0x00002000;

    private static readonly object SharedDesktopLock = new();
    private static string? _sharedDesktopName;
    private static IntPtr _sharedDesktopHandle;
    private static bool _sharedDesktopInitialized;

    private static string? GetOrCreateSharedHiddenDesktop()
    {
        if (_sharedDesktopInitialized)
        {
            return _sharedDesktopHandle != IntPtr.Zero ? _sharedDesktopName : null;
        }

        lock (SharedDesktopLock)
        {
            if (_sharedDesktopInitialized)
            {
                return _sharedDesktopHandle != IntPtr.Zero ? _sharedDesktopName : null;
            }

            var name = $"Esp32Hidden_{Environment.ProcessId}_{Guid.NewGuid():N}";
            var handle = CreateDesktopW(name, IntPtr.Zero, IntPtr.Zero, 0, GenericAll, IntPtr.Zero);
            _sharedDesktopHandle = handle;
            _sharedDesktopName = handle != IntPtr.Zero ? name : null;
            _sharedDesktopInitialized = true;

            if (handle != IntPtr.Zero)
            {
                AppDomain.CurrentDomain.ProcessExit += (_, _) =>
                {
                    var h = Interlocked.Exchange(ref _sharedDesktopHandle, IntPtr.Zero);
                    if (h != IntPtr.Zero)
                    {
                        CloseDesktop(h);
                    }
                };
            }

            return _sharedDesktopName;
        }
    }

    public static async Task<HiddenProcessResult> RunAsync(
        string fileName,
        IReadOnlyList<string> arguments,
        CancellationToken cancellationToken,
        string? workingDirectory = null,
        bool detachedProcess = true,
        IReadOnlyDictionary<string, string>? environmentOverrides = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(fileName);

        var ext = Path.GetExtension(fileName);
        var isBatchScript = string.Equals(ext, ".cmd", StringComparison.OrdinalIgnoreCase) ||
                            string.Equals(ext, ".bat", StringComparison.OrdinalIgnoreCase);
        var creationFlags = (detachedProcess && !isBatchScript ? DetachedProcess : CreateNoWindow) | CreateSuspended;
        var hasEnvOverrides = environmentOverrides is { Count: > 0 };
        if (hasEnvOverrides)
        {
            creationFlags |= CreateUnicodeEnvironment;
        }

        var desktopName = GetOrCreateSharedHiddenDesktop();

        var securityAttributes = new SecurityAttributes
        {
            Length = Marshal.SizeOf<SecurityAttributes>(),
            InheritHandle = true
        };

        SafeFileHandle? stdinRead = null;
        SafeFileHandle? stdinWrite = null;
        SafeFileHandle? stdoutRead = null;
        SafeFileHandle? stdoutWrite = null;
        SafeFileHandle? stderrRead = null;
        SafeFileHandle? stderrWrite = null;
        var jobHandle = IntPtr.Zero;
        var processHandle = IntPtr.Zero;
        var threadHandle = IntPtr.Zero;
        GCHandle? envBlockHandle = null;

        try
        {
            var envBlockPtr = IntPtr.Zero;
            if (hasEnvOverrides)
            {
                var envChars = BuildEnvironmentBlock(environmentOverrides!);
                var pinned = GCHandle.Alloc(envChars, GCHandleType.Pinned);
                envBlockHandle = pinned;
                envBlockPtr = pinned.AddrOfPinnedObject();
            }

            if (!CreatePipe(out stdinRead, out stdinWrite, ref securityAttributes, 0) ||
                !CreatePipe(out stdoutRead, out stdoutWrite, ref securityAttributes, 0) ||
                !CreatePipe(out stderrRead, out stderrWrite, ref securityAttributes, 0))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }

            SetHandleInformation(stdinWrite, HandleFlagInherit, 0);
            SetHandleInformation(stdoutRead, HandleFlagInherit, 0);
            SetHandleInformation(stderrRead, HandleFlagInherit, 0);

            var startupInfo = new StartupInfo
            {
                Cb = Marshal.SizeOf<StartupInfo>(),
                Desktop = desktopName,
                Flags = StartfUseShowWindow | StartfUseStdHandles,
                ShowWindow = SwHide,
                StdInput = stdinRead.DangerousGetHandle(),
                StdOutput = stdoutWrite.DangerousGetHandle(),
                StdError = stderrWrite.DangerousGetHandle()
            };

            var commandLine = new StringBuilder(BuildCommandLine(fileName, arguments));
            var resolvedWorkDir = !string.IsNullOrWhiteSpace(workingDirectory) && Directory.Exists(workingDirectory)
                ? workingDirectory
                : null;
            if (!CreateProcessW(
                    null,
                    commandLine,
                    IntPtr.Zero,
                    IntPtr.Zero,
                    true,
                    creationFlags,
                    envBlockPtr,
                    resolvedWorkDir,
                    ref startupInfo,
                    out var processInfo))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }

            if (envBlockHandle.HasValue)
            {
                envBlockHandle.Value.Free();
                envBlockHandle = null;
            }

            processHandle = processInfo.Process;
            threadHandle = processInfo.Thread;

            // 子进程已继承其对应管道端，立即关闭父进程不需要的句柄（含 stdin 写端使子进程收到 EOF）
            stdinRead.Dispose();
            stdinRead = null;
            stdinWrite.Dispose();
            stdinWrite = null;
            stdoutWrite.Dispose();
            stdoutWrite = null;
            stderrWrite.Dispose();
            stderrWrite = null;

            jobHandle = TryCreateKillOnCloseJob(processHandle);
            if (ResumeThread(threadHandle) == uint.MaxValue)
            {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }

            CloseHandle(threadHandle);
            threadHandle = IntPtr.Zero;

            var stdoutTask = ReadAllAsync(stdoutRead, cancellationToken);
            var stderrTask = ReadAllAsync(stderrRead, cancellationToken);
            stdoutRead = null;
            stderrRead = null;

            try
            {
                await WaitForProcessExitAsync(processHandle, cancellationToken).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                TerminateTree(jobHandle, processHandle);
                try
                {
                    await Task.WhenAll(stdoutTask, stderrTask).WaitAsync(TimeSpan.FromMilliseconds(500)).ConfigureAwait(false);
                }
                catch
                {
                }
                throw;
            }

            if (!GetExitCodeProcess(processHandle, out var exitCode))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }

            var stdout = await stdoutTask.ConfigureAwait(false);
            var stderr = await stderrTask.ConfigureAwait(false);
            return new HiddenProcessResult(unchecked((int)exitCode), stdout, stderr);
        }
        finally
        {
            if (envBlockHandle.HasValue)
            {
                envBlockHandle.Value.Free();
            }

            stdinRead?.Dispose();
            stdinWrite?.Dispose();
            stdoutRead?.Dispose();
            stdoutWrite?.Dispose();
            stderrRead?.Dispose();
            stderrWrite?.Dispose();

            if (threadHandle != IntPtr.Zero)
            {
                CloseHandle(threadHandle);
            }
            if (processHandle != IntPtr.Zero)
            {
                CloseHandle(processHandle);
            }
            if (jobHandle != IntPtr.Zero)
            {
                CloseHandle(jobHandle);
            }
        }
    }

    public static char[] BuildEnvironmentBlock(IReadOnlyDictionary<string, string> overrides)
    {
        var merged = new SortedDictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (System.Collections.DictionaryEntry entry in Environment.GetEnvironmentVariables())
        {
            if (entry.Key is string key && !string.IsNullOrEmpty(key) && key.IndexOf('\0') < 0)
            {
                var value = entry.Value as string ?? string.Empty;
                if (value.IndexOf('\0') < 0)
                {
                    merged[key] = value;
                }
            }
        }

        foreach (var pair in overrides)
        {
            if (string.IsNullOrEmpty(pair.Key) || pair.Key.IndexOf('\0') >= 0 || pair.Key.IndexOf('=') >= 0)
            {
                continue;
            }

            var value = pair.Value ?? string.Empty;
            if (value.IndexOf('\0') >= 0)
            {
                continue;
            }

            merged[pair.Key] = value;
        }

        var sb = new StringBuilder();
        foreach (var pair in merged)
        {
            sb.Append(pair.Key);
            sb.Append('=');
            sb.Append(pair.Value);
            sb.Append('\0');
        }

        if (sb.Length == 0)
        {
            sb.Append('\0');
        }

        sb.Append('\0');
        var chars = new char[sb.Length];
        sb.CopyTo(0, chars, 0, sb.Length);
        return chars;
    }

    public static string BuildCommandLine(string fileName, IReadOnlyList<string> arguments)
    {
        var ext = Path.GetExtension(fileName);
        if (string.Equals(ext, ".cmd", StringComparison.OrdinalIgnoreCase) ||
            string.Equals(ext, ".bat", StringComparison.OrdinalIgnoreCase))
        {
            var inner = JoinCommandLine(fileName, arguments);
            return $"cmd.exe /d /s /c \"{inner}\"";
        }

        return JoinCommandLine(fileName, arguments);
    }

    private static string JoinCommandLine(string fileName, IReadOnlyList<string> arguments)
    {
        var builder = new StringBuilder();
        builder.Append(QuoteArgument(fileName));
        foreach (var arg in arguments)
        {
            builder.Append(' ');
            builder.Append(QuoteArgument(arg));
        }
        return builder.ToString();
    }

    public static string QuoteArgument(string argument)
    {
        if (string.IsNullOrEmpty(argument))
        {
            return "\"\"";
        }

        var needsQuotes = argument.IndexOfAny([' ', '\t', '"', '\n', '\v']) >= 0;
        if (!needsQuotes)
        {
            return argument;
        }

        var sb = new StringBuilder();
        sb.Append('"');
        var backslashes = 0;
        foreach (var ch in argument)
        {
            if (ch == '\\')
            {
                backslashes++;
            }
            else if (ch == '"')
            {
                sb.Append('\\', backslashes * 2 + 1);
                sb.Append('"');
                backslashes = 0;
            }
            else
            {
                if (backslashes > 0)
                {
                    sb.Append('\\', backslashes);
                    backslashes = 0;
                }
                sb.Append(ch);
            }
        }
        if (backslashes > 0)
        {
            sb.Append('\\', backslashes * 2);
        }
        sb.Append('"');
        return sb.ToString();
    }

    private static Task<string> ReadAllAsync(SafeFileHandle readHandle, CancellationToken cancellationToken)
    {
        return Task.Run(async () =>
        {
            using var stream = new FileStream(readHandle, FileAccess.Read, 4096, isAsync: false);
            using var reader = new StreamReader(stream, Encoding.UTF8, detectEncodingFromByteOrderMarks: true);
            return await reader.ReadToEndAsync(cancellationToken).ConfigureAwait(false);
        }, CancellationToken.None);
    }

    private static Task WaitForProcessExitAsync(IntPtr processHandle, CancellationToken cancellationToken)
    {
        var tcs = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        var waitHandle = new ProcessWaitHandle(processHandle);
        var sync = new object();
        RegisteredWaitHandle? registered = null;
        CancellationTokenRegistration cancelReg = default;
        var finished = false;
        var cleanedUp = false;

        void CleanupIfReady()
        {
            RegisteredWaitHandle? regToUnregister = null;
            CancellationTokenRegistration cancelToDispose = default;
            ProcessWaitHandle? handleToDispose = null;
            lock (sync)
            {
                if (!finished || cleanedUp || registered is null)
                {
                    return;
                }

                cleanedUp = true;
                regToUnregister = registered;
                cancelToDispose = cancelReg;
                handleToDispose = waitHandle;
            }

            cancelToDispose.Dispose();
            regToUnregister.Unregister(null);
            handleToDispose.Dispose();
        }

        var reg = ThreadPool.RegisterWaitForSingleObject(
            waitHandle,
            (_, _) =>
            {
                lock (sync)
                {
                    finished = true;
                }
                CleanupIfReady();
                tcs.TrySetResult(true);
            },
            null,
            Timeout.Infinite,
            executeOnlyOnce: true);

        CancellationTokenRegistration cReg = default;
        if (cancellationToken.CanBeCanceled)
        {
            cReg = cancellationToken.Register(() =>
            {
                lock (sync)
                {
                    finished = true;
                }
                CleanupIfReady();
                tcs.TrySetCanceled(cancellationToken);
            });
        }

        lock (sync)
        {
            registered = reg;
            cancelReg = cReg;
        }
        CleanupIfReady();

        return tcs.Task;
    }

    private static IntPtr TryCreateKillOnCloseJob(IntPtr processHandle)
    {
        var job = CreateJobObjectW(IntPtr.Zero, null);
        if (job == IntPtr.Zero)
        {
            return IntPtr.Zero;
        }

        var info = new JobObjectExtendedLimitInformationData
        {
            BasicLimitInformation = new JobObjectBasicLimitInformation
            {
                LimitFlags = JobObjectLimitKillOnJobClose
            }
        };

        var size = Marshal.SizeOf<JobObjectExtendedLimitInformationData>();
        var buffer = Marshal.AllocHGlobal(size);
        try
        {
            Marshal.StructureToPtr(info, buffer, false);
            if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, buffer, (uint)size) ||
                !AssignProcessToJobObject(job, processHandle))
            {
                CloseHandle(job);
                return IntPtr.Zero;
            }
            return job;
        }
        finally
        {
            Marshal.FreeHGlobal(buffer);
        }
    }

    private static void TerminateTree(IntPtr jobHandle, IntPtr processHandle)
    {
        if (jobHandle != IntPtr.Zero)
        {
            TerminateJobObject(jobHandle, 1);
        }
        if (processHandle != IntPtr.Zero)
        {
            TerminateProcess(processHandle, 1);
        }
    }

    private sealed class ProcessWaitHandle : WaitHandle
    {
        public ProcessWaitHandle(IntPtr nativeHandle)
        {
            SafeWaitHandle = new SafeWaitHandle(nativeHandle, ownsHandle: false);
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct SecurityAttributes
    {
        public int Length;
        public IntPtr SecurityDescriptor;
        [MarshalAs(UnmanagedType.Bool)]
        public bool InheritHandle;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct StartupInfo
    {
        public int Cb;
        public string? Reserved;
        public string? Desktop;
        public string? Title;
        public int X;
        public int Y;
        public int XSize;
        public int YSize;
        public int XCountChars;
        public int YCountChars;
        public int FillAttribute;
        public uint Flags;
        public ushort ShowWindow;
        public ushort Reserved2;
        public IntPtr Reserved2Ptr;
        public IntPtr StdInput;
        public IntPtr StdOutput;
        public IntPtr StdError;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ProcessInformation
    {
        public IntPtr Process;
        public IntPtr Thread;
        public uint ProcessId;
        public uint ThreadId;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct JobObjectBasicLimitInformation
    {
        public long PerProcessUserTimeLimit;
        public long PerJobUserTimeLimit;
        public uint LimitFlags;
        public UIntPtr MinimumWorkingSetSize;
        public UIntPtr MaximumWorkingSetSize;
        public uint ActiveProcessLimit;
        public UIntPtr Affinity;
        public uint PriorityClass;
        public uint SchedulingClass;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct IoCounters
    {
        public ulong ReadOperationCount;
        public ulong WriteOperationCount;
        public ulong OtherOperationCount;
        public ulong ReadTransferCount;
        public ulong WriteTransferCount;
        public ulong OtherTransferCount;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct JobObjectExtendedLimitInformationData
    {
        public JobObjectBasicLimitInformation BasicLimitInformation;
        public IoCounters IoInfo;
        public UIntPtr ProcessMemoryLimit;
        public UIntPtr JobMemoryLimit;
        public UIntPtr PeakProcessMemoryUsed;
        public UIntPtr PeakJobMemoryUsed;
    }

    [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern IntPtr CreateDesktopW(
        string lpszDesktop,
        IntPtr lpszDevice,
        IntPtr pDevmode,
        uint dwFlags,
        uint dwDesiredAccess,
        IntPtr lpsa);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool CloseDesktop(IntPtr hDesktop);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool CreatePipe(
        out SafeFileHandle hReadPipe,
        out SafeFileHandle hWritePipe,
        ref SecurityAttributes lpPipeAttributes,
        int nSize);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetHandleInformation(SafeFileHandle hObject, uint dwMask, uint dwFlags);

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool CreateProcessW(
        string? lpApplicationName,
        StringBuilder lpCommandLine,
        IntPtr lpProcessAttributes,
        IntPtr lpThreadAttributes,
        [MarshalAs(UnmanagedType.Bool)] bool bInheritHandles,
        uint dwCreationFlags,
        IntPtr lpEnvironment,
        string? lpCurrentDirectory,
        ref StartupInfo lpStartupInfo,
        out ProcessInformation lpProcessInformation);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint ResumeThread(IntPtr hThread);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetExitCodeProcess(IntPtr hProcess, out uint lpExitCode);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool TerminateProcess(IntPtr hProcess, uint uExitCode);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool CloseHandle(IntPtr hObject);

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern IntPtr CreateJobObjectW(IntPtr lpJobAttributes, string? lpName);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetInformationJobObject(
        IntPtr hJob,
        int jobObjectInfoClass,
        IntPtr lpJobObjectInfo,
        uint cbJobObjectInfoLength);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool AssignProcessToJobObject(IntPtr hJob, IntPtr hProcess);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool TerminateJobObject(IntPtr hJob, uint uExitCode);
}
