using System.ComponentModel;
using System.Windows;
using System.Windows.Input;
using Esp32AssistantManager.Services;
using Esp32AssistantManager.ViewModels;

namespace Esp32AssistantManager;

public partial class MainWindow : Window
{
    private readonly MainViewModel _viewModel;
    private TrayIconService? _trayIconService;
    private bool _forceExit;
    private bool _isClosingAsync;
    private bool _closeConfirmed;

    public MainWindow(MainViewModel viewModel)
    {
        InitializeComponent();
        _viewModel = viewModel;
        DataContext = viewModel;
        _viewModel.SecretsChanged += (_, _) => RefreshSecretBoxes();
        _viewModel.Device.UtodoPasswordCleared += (_, _) =>
        {
            if (Dispatcher.CheckAccess())
            {
                UtodoPasswordBox.Password = string.Empty;
            }
            else
            {
                _ = Dispatcher.BeginInvoke(() => UtodoPasswordBox.Password = string.Empty);
            }
        };
        RefreshSecretBoxes();
    }

    protected override void OnSourceInitialized(EventArgs e)
    {
        base.OnSourceInitialized(e);
        EnsureTrayIcon();
    }

    public void RestoreFromTray()
    {
        if (Dispatcher.HasShutdownStarted || Dispatcher.HasShutdownFinished)
        {
            return;
        }

        _ = Dispatcher.BeginInvoke(() =>
        {
            if (_closeConfirmed || _isClosingAsync)
            {
                return;
            }

            if (!IsVisible)
            {
                Show();
            }

            if (WindowState == WindowState.Minimized)
            {
                WindowState = WindowState.Normal;
            }

            Activate();
            Topmost = true;
            Topmost = false;
            Focus();
        });
    }

    public void ExitApplication()
    {
        if (Dispatcher.HasShutdownStarted || Dispatcher.HasShutdownFinished)
        {
            return;
        }

        _ = Dispatcher.BeginInvoke(() =>
        {
            _forceExit = true;
            Close();
        });
    }

    public void PrepareForSessionEnding()
    {
        _forceExit = true;
        DisposeTrayIcon();
    }

    private void EnsureTrayIcon()
    {
        if (_trayIconService is not null)
        {
            return;
        }

        _trayIconService = new TrayIconService(
            onRestore: RestoreFromTray,
            isAutoPushRunning: () => _viewModel.IsAutoRunning,
            onToggleAutoPush: () => ExecuteOnUiThread(_viewModel.StartStopCommand),
            onSendNow: () => ExecuteOnUiThread(_viewModel.SendNowCommand),
            onRefreshDevice: () => ExecuteOnUiThread(_viewModel.Device.RefreshCommand),
            onExit: ExitApplication);
    }

    private void ExecuteOnUiThread(ICommand command)
    {
        if (Dispatcher.HasShutdownStarted || Dispatcher.HasShutdownFinished)
        {
            return;
        }

        _ = Dispatcher.BeginInvoke(() =>
        {
            if (command.CanExecute(null))
            {
                command.Execute(null);
            }
        });
    }

    private void DisposeTrayIcon()
    {
        _trayIconService?.Dispose();
        _trayIconService = null;
    }

    private void RefreshSecretBoxes()
    {
        AdminTokenBox.Password = _viewModel.AdminToken;
        KimiApiKeyBox.Password = _viewModel.KimiApiKey;
        DeepSeekApiKeyBox.Password = _viewModel.DeepSeekApiKey;
        WeatherKeyBox.Password = _viewModel.Device.WeatherKey;
        MqttPasswordBox.Password = _viewModel.Device.MqttPassword;
        DeviceKimiKeyBox.Password = _viewModel.Device.DeviceKimiKey;
        DeviceDeepSeekKeyBox.Password = _viewModel.Device.DeviceDeepSeekKey;
        UtodoPasswordBox.Password = _viewModel.Device.UtodoPassword;
    }

    private void AdminTokenBox_OnPasswordChanged(object sender, RoutedEventArgs e) => _viewModel.AdminToken = AdminTokenBox.Password;
    private void KimiApiKeyBox_OnPasswordChanged(object sender, RoutedEventArgs e) => _viewModel.KimiApiKey = KimiApiKeyBox.Password;
    private void DeepSeekApiKeyBox_OnPasswordChanged(object sender, RoutedEventArgs e) => _viewModel.DeepSeekApiKey = DeepSeekApiKeyBox.Password;
    private void WeatherKeyBox_OnPasswordChanged(object sender, RoutedEventArgs e) => _viewModel.Device.WeatherKey = WeatherKeyBox.Password;
    private void MqttPasswordBox_OnPasswordChanged(object sender, RoutedEventArgs e) => _viewModel.Device.MqttPassword = MqttPasswordBox.Password;
    private void DeviceKimiKeyBox_OnPasswordChanged(object sender, RoutedEventArgs e) => _viewModel.Device.DeviceKimiKey = DeviceKimiKeyBox.Password;
    private void DeviceDeepSeekKeyBox_OnPasswordChanged(object sender, RoutedEventArgs e) => _viewModel.Device.DeviceDeepSeekKey = DeviceDeepSeekKeyBox.Password;
    private void UtodoPasswordBox_OnPasswordChanged(object sender, RoutedEventArgs e) => _viewModel.Device.UtodoPassword = UtodoPasswordBox.Password;

    private void DeviceLogBox_OnTextChanged(object sender, System.Windows.Controls.TextChangedEventArgs e)
    {
        if (_viewModel?.Device.AutoScrollLogs == true)
        {
            DeviceLogBox.ScrollToEnd();
        }
    }

    protected override async void OnClosing(CancelEventArgs e)
    {
        if (_closeConfirmed)
        {
            DisposeTrayIcon();
            base.OnClosing(e);
            return;
        }

        if (!_forceExit && _viewModel.CloseToTray)
        {
            e.Cancel = true;
            EnsureTrayIcon();
            _viewModel.SaveSettings(false);
            Hide();
            _trayIconService?.ShowMinimizedBalloonOnce();
            return;
        }

        e.Cancel = true;
        if (_isClosingAsync)
        {
            return;
        }

        _isClosingAsync = true;
        DisposeTrayIcon();
        _viewModel.SaveSettings(false);
        try
        {
            await _viewModel.DisposeAsync();
        }
        catch (Exception exception)
        {
            MessageBox.Show($"退出清理时发生错误：{exception.Message}", "退出", MessageBoxButton.OK, MessageBoxImage.Warning);
        }

        _closeConfirmed = true;
        _ = Dispatcher.BeginInvoke(new Action(Close));
    }

    protected override void OnClosed(EventArgs e)
    {
        DisposeTrayIcon();
        base.OnClosed(e);
    }
}
