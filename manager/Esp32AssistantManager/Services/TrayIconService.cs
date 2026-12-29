using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Text;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace Esp32AssistantManager.Services;

public sealed class TrayIconService : IDisposable
{
    private readonly NotifyIcon _notifyIcon;
    private readonly ContextMenuStrip _contextMenu;
    private readonly ToolStripMenuItem _toggleAutoPushItem;
    private readonly Font _restoreItemFont;
    private readonly Icon _trayIcon;
    private readonly Func<bool> _isAutoPushRunning;
    private bool _minimizedHintShown;
    private bool _disposed;

    public TrayIconService(
        Action onRestore,
        Func<bool> isAutoPushRunning,
        Action onToggleAutoPush,
        Action onSendNow,
        Action onRefreshDevice,
        Action onExit)
    {
        _isAutoPushRunning = isAutoPushRunning;
        _trayIcon = CreateAppIcon();

        _contextMenu = new ContextMenuStrip();

        var restoreItem = new ToolStripMenuItem("显示主窗口", null, (_, _) => onRestore());
        _restoreItemFont = new Font(restoreItem.Font, FontStyle.Bold);
        restoreItem.Font = _restoreItemFont;

        _toggleAutoPushItem = new ToolStripMenuItem("连接设备（开启遥测）", null, (_, _) => onToggleAutoPush());
        var sendNowItem = new ToolStripMenuItem("立即推送一次", null, (_, _) => onSendNow());
        var refreshDeviceItem = new ToolStripMenuItem("刷新设备状态", null, (_, _) => onRefreshDevice());
        var exitItem = new ToolStripMenuItem("退出程序", null, (_, _) => onExit());

        _contextMenu.Items.Add(restoreItem);
        _contextMenu.Items.Add(new ToolStripSeparator());
        _contextMenu.Items.Add(_toggleAutoPushItem);
        _contextMenu.Items.Add(sendNowItem);
        _contextMenu.Items.Add(refreshDeviceItem);
        _contextMenu.Items.Add(new ToolStripSeparator());
        _contextMenu.Items.Add(exitItem);

        _contextMenu.Opening += (_, _) =>
        {
            _toggleAutoPushItem.Text = _isAutoPushRunning() ? "断开设备连接" : "连接设备（开启遥测）";
        };

        _notifyIcon = new NotifyIcon
        {
            Icon = _trayIcon,
            Text = "ESP32 Assistant Manager",
            ContextMenuStrip = _contextMenu,
            Visible = true
        };

        _notifyIcon.MouseClick += (_, args) =>
        {
            if (args.Button == MouseButtons.Left)
            {
                onRestore();
            }
        };
        _notifyIcon.MouseDoubleClick += (_, args) =>
        {
            if (args.Button == MouseButtons.Left)
            {
                onRestore();
            }
        };
    }

    public void ShowMinimizedBalloonOnce()
    {
        if (_disposed || _minimizedHintShown)
        {
            return;
        }

        _minimizedHintShown = true;
        _notifyIcon.ShowBalloonTip(
            3000,
            "ESP32 Assistant Manager",
            "窗口已最小化到系统托盘，后台服务继续运行。点击托盘图标可重新打开。",
            ToolTipIcon.Info);
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }

        _disposed = true;
        _notifyIcon.Visible = false;
        _notifyIcon.Dispose();
        _contextMenu.Dispose();
        _restoreItemFont.Dispose();
        _trayIcon.Dispose();
    }

    private static Icon CreateAppIcon()
    {
        using var bitmap = new Bitmap(32, 32);
        using (var graphics = Graphics.FromImage(bitmap))
        {
            graphics.SmoothingMode = SmoothingMode.AntiAlias;
            graphics.TextRenderingHint = TextRenderingHint.AntiAliasGridFit;
            graphics.Clear(Color.Transparent);

            using var path = CreateRoundedRectangle(new Rectangle(1, 1, 30, 30), 8);
            using var backgroundBrush = new LinearGradientBrush(
                new Rectangle(1, 1, 30, 30),
                Color.FromArgb(255, 99, 102, 241),
                Color.FromArgb(255, 67, 56, 202),
                45f);
            graphics.FillPath(backgroundBrush, path);

            using var font = new Font("Segoe UI", 12.5f, FontStyle.Bold, GraphicsUnit.Pixel);
            using var format = new StringFormat
            {
                Alignment = StringAlignment.Center,
                LineAlignment = StringAlignment.Center
            };
            graphics.DrawString("EA", font, Brushes.White, new RectangleF(0, 1, 32, 31), format);
        }

        var hIcon = bitmap.GetHicon();
        try
        {
            using var rawIcon = Icon.FromHandle(hIcon);
            return (Icon)rawIcon.Clone();
        }
        finally
        {
            DestroyIcon(hIcon);
        }
    }

    private static GraphicsPath CreateRoundedRectangle(Rectangle bounds, int radius)
    {
        var diameter = radius * 2;
        var path = new GraphicsPath();
        path.AddArc(bounds.X, bounds.Y, diameter, diameter, 180, 90);
        path.AddArc(bounds.Right - diameter, bounds.Y, diameter, diameter, 270, 90);
        path.AddArc(bounds.Right - diameter, bounds.Bottom - diameter, diameter, diameter, 0, 90);
        path.AddArc(bounds.X, bounds.Bottom - diameter, diameter, diameter, 90, 90);
        path.CloseFigure();
        return path;
    }

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DestroyIcon(IntPtr hIcon);
}
