using System.Diagnostics;
using System.Net.NetworkInformation;
using System.Runtime.InteropServices;

namespace Esp32AssistantManager.Services;

public sealed record PerformanceSample(
    double CpuPercent,
    double MemoryPercent,
    double UsedMemoryGb,
    double TotalMemoryGb,
    double UploadBytesPerSec = 0,
    double DownloadBytesPerSec = 0);

public sealed partial class SystemPerformanceMonitor
{
    private ulong _previousIdle;
    private ulong _previousKernel;
    private ulong _previousUser;
    private bool _hasPreviousSample;

    private long _previousNetSent;
    private long _previousNetReceived;
    private long _previousNetTimestamp;
    private bool _hasPreviousNetSample;
    private double _lastUploadBytesPerSec;
    private double _lastDownloadBytesPerSec;

    public PerformanceSample Sample()
    {
        if (!GetSystemTimes(out var idle, out var kernel, out var user))
        {
            throw new InvalidOperationException("无法读取 Windows CPU 状态。", Marshal.GetExceptionForHR(Marshal.GetLastWin32Error()));
        }

        var idleTime = ToUInt64(idle);
        var kernelTime = ToUInt64(kernel);
        var userTime = ToUInt64(user);
        var cpuPercent = 0d;

        if (_hasPreviousSample)
        {
            var idleDelta = idleTime - _previousIdle;
            var kernelDelta = kernelTime - _previousKernel;
            var userDelta = userTime - _previousUser;
            var totalDelta = kernelDelta + userDelta;
            if (totalDelta > 0)
            {
                cpuPercent = Math.Clamp((totalDelta - idleDelta) * 100d / totalDelta, 0, 100);
            }
        }

        _previousIdle = idleTime;
        _previousKernel = kernelTime;
        _previousUser = userTime;
        _hasPreviousSample = true;

        var memory = new MemoryStatusEx { Length = (uint)Marshal.SizeOf<MemoryStatusEx>() };
        if (!GlobalMemoryStatusEx(ref memory))
        {
            throw new InvalidOperationException("无法读取 Windows 内存状态。", Marshal.GetExceptionForHR(Marshal.GetLastWin32Error()));
        }

        var usedBytes = memory.TotalPhysical - memory.AvailablePhysical;
        var memoryPercent = memory.TotalPhysical == 0 ? 0 : usedBytes * 100d / memory.TotalPhysical;
        var (uploadBytesPerSec, downloadBytesPerSec) = SampleNetworkSpeed();

        return new PerformanceSample(
            cpuPercent,
            Math.Clamp(memoryPercent, 0, 100),
            usedBytes / 1073741824d,
            memory.TotalPhysical / 1073741824d,
            uploadBytesPerSec,
            downloadBytesPerSec);
    }

    private (double UploadBytesPerSec, double DownloadBytesPerSec) SampleNetworkSpeed()
    {
        var now = Stopwatch.GetTimestamp();
        if (_hasPreviousNetSample && Stopwatch.GetElapsedTime(_previousNetTimestamp).TotalSeconds < 0.45)
        {
            return (_lastUploadBytesPerSec, _lastDownloadBytesPerSec);
        }

        if (!TryReadTotalNetworkBytes(out var totalSent, out var totalReceived))
        {
            return (_lastUploadBytesPerSec, _lastDownloadBytesPerSec);
        }

        if (_hasPreviousNetSample)
        {
            var elapsed = Stopwatch.GetElapsedTime(_previousNetTimestamp).TotalSeconds;
            if (elapsed > 0.05)
            {
                var sentDelta = totalSent - _previousNetSent;
                var recvDelta = totalReceived - _previousNetReceived;
                _lastUploadBytesPerSec = sentDelta >= 0 ? sentDelta / elapsed : 0;
                _lastDownloadBytesPerSec = recvDelta >= 0 ? recvDelta / elapsed : 0;
            }
        }

        _previousNetSent = totalSent;
        _previousNetReceived = totalReceived;
        _previousNetTimestamp = now;
        _hasPreviousNetSample = true;
        return (_lastUploadBytesPerSec, _lastDownloadBytesPerSec);
    }

    private static bool TryReadTotalNetworkBytes(out long totalSent, out long totalReceived)
    {
        totalSent = 0;
        totalReceived = 0;
        try
        {
            var interfaces = NetworkInterface.GetAllNetworkInterfaces();
            foreach (var nic in interfaces)
            {
                if (nic.OperationalStatus != OperationalStatus.Up ||
                    nic.NetworkInterfaceType is NetworkInterfaceType.Loopback or NetworkInterfaceType.Tunnel)
                {
                    continue;
                }

                try
                {
                    var stats = nic.GetIPStatistics();
                    totalSent += stats.BytesSent;
                    totalReceived += stats.BytesReceived;
                }
                catch (NetworkInformationException)
                {
                }
                catch (PlatformNotSupportedException)
                {
                }
            }
            return true;
        }
        catch (NetworkInformationException)
        {
            return false;
        }
    }

    public static string FormatNetworkSpeed(double bytesPerSec)
    {
        if (!double.IsFinite(bytesPerSec) || bytesPerSec <= 0)
        {
            return "0.0 KB/s";
        }

        var kbPerSec = bytesPerSec / 1024d;
        if (kbPerSec < 100)
        {
            return $"{kbPerSec:F1} KB/s";
        }
        if (kbPerSec < 1024)
        {
            return $"{kbPerSec:F0} KB/s";
        }

        var mbPerSec = kbPerSec / 1024d;
        if (mbPerSec < 10)
        {
            return $"{mbPerSec:F2} MB/s";
        }
        if (mbPerSec < 100)
        {
            return $"{mbPerSec:F1} MB/s";
        }
        return $"{mbPerSec:F0} MB/s";
    }

    private static ulong ToUInt64(FileTime value) => ((ulong)value.High << 32) | value.Low;

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetSystemTimes(out FileTime idleTime, out FileTime kernelTime, out FileTime userTime);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GlobalMemoryStatusEx(ref MemoryStatusEx buffer);

    [StructLayout(LayoutKind.Sequential)]
    private struct FileTime
    {
        public uint Low;
        public uint High;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Auto)]
    private struct MemoryStatusEx
    {
        public uint Length;
        public uint MemoryLoad;
        public ulong TotalPhysical;
        public ulong AvailablePhysical;
        public ulong TotalPageFile;
        public ulong AvailablePageFile;
        public ulong TotalVirtual;
        public ulong AvailableVirtual;
        public ulong AvailableExtendedVirtual;
    }
}
