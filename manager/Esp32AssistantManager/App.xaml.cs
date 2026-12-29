using System.Threading;
using System.Windows;
using System.Windows.Interop;
using System.Windows.Media;
using Esp32AssistantManager.ViewModels;

namespace Esp32AssistantManager;

public partial class App : Application
{
    private const string SingleInstanceMutexName = "Local\\Esp32AssistantManager_SingleInstance_Mutex";
    private const string ActivateWindowEventName = "Local\\Esp32AssistantManager_ActivateWindow_Event";

    private Mutex? _singleInstanceMutex;
    private EventWaitHandle? _activateEvent;
    private RegisteredWaitHandle? _activateWaitRegistration;
    private MainViewModel? _viewModel;
    private MainWindow? _mainWindow;

    protected override void OnStartup(StartupEventArgs e)
    {
        _singleInstanceMutex = new Mutex(true, SingleInstanceMutexName, out var createdNew);
        if (!createdNew)
        {
            try
            {
                using var existingEvent = EventWaitHandle.OpenExisting(ActivateWindowEventName);
                existingEvent.Set();
            }
            catch (WaitHandleCannotBeOpenedException)
            {
            }

            _singleInstanceMutex.Dispose();
            _singleInstanceMutex = null;
            Shutdown(0);
            return;
        }

        base.OnStartup(e);
        // 规避部分核显（如 Intel D3D9）驱动在 WPF DropShadowEffect 下持续泄漏离屏纹理内存的问题，
        // 同时将启动私有内存与线程数大幅降低，界面呈现与功能保持一致。
        RenderOptions.ProcessRenderMode = RenderMode.SoftwareOnly;
        _viewModel = new MainViewModel();
        _mainWindow = new MainWindow(_viewModel);
        MainWindow = _mainWindow;

        _activateEvent = new EventWaitHandle(false, EventResetMode.AutoReset, ActivateWindowEventName);
        _activateWaitRegistration = ThreadPool.RegisterWaitForSingleObject(
            _activateEvent,
            (_, _) => _mainWindow?.RestoreFromTray(),
            null,
            Timeout.Infinite,
            false);

        _mainWindow.Show();
    }

    protected override void OnSessionEnding(SessionEndingCancelEventArgs e)
    {
        _mainWindow?.PrepareForSessionEnding();
        _viewModel?.SaveSettings(false);
        base.OnSessionEnding(e);
    }

    protected override void OnExit(ExitEventArgs e)
    {
        _activateWaitRegistration?.Unregister(null);
        _activateWaitRegistration = null;
        _activateEvent?.Dispose();
        _activateEvent = null;

        _mainWindow?.PrepareForSessionEnding();
        _viewModel?.DisposeAsync().AsTask().GetAwaiter().GetResult();

        if (_singleInstanceMutex is not null)
        {
            try
            {
                _singleInstanceMutex.ReleaseMutex();
            }
            catch (ApplicationException)
            {
            }

            _singleInstanceMutex.Dispose();
            _singleInstanceMutex = null;
        }

        base.OnExit(e);
    }
}
