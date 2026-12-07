using System.Windows;
using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.ViewModels;

public sealed partial class MainViewModel
{
    public DeviceProfileSettings? SelectedDeviceProfile
    {
        get => _selectedDeviceProfile;
        set
        {
            if (value is null || ReferenceEquals(value, _selectedDeviceProfile))
            {
                return;
            }

            SaveCurrentProfile();
            if (SetProperty(ref _selectedDeviceProfile, value))
            {
                ApplySelectedProfile(value);
            }
        }
    }

    private void AddProfile()
    {
        SaveCurrentProfile();
        var profile = new DeviceProfileSettings
        {
            Name = $"设备配置 {DeviceProfiles.Count + 1}",
            HttpUrl = Device.HttpUrl,
            DeviceUrl = DeviceUrl,
            ConnectionMode = ConnectionMode,
            BleDeviceAddress = BleDeviceAddress,
            Hostname = Hostname,
            AdminToken = AdminToken,
            DeviceKimiEndpoint = Device.DeviceKimiEndpoint,
            DeviceDeepSeekEndpoint = Device.DeviceDeepSeekEndpoint,
            DeviceDeepSeekInitial = Device.DeviceDeepSeekInitial
        };
        DeviceProfiles.Add(profile);
        SelectedDeviceProfile = profile;
        SaveSettings(false);
    }

    private void DeleteProfile()
    {
        if (SelectedDeviceProfile is null)
        {
            return;
        }
        if (DeviceProfiles.Count == 1)
        {
            StatusDetail = "至少需要保留一个设备配置档案。";
            return;
        }
        if (MessageBox.Show($"确定删除本机配置档案“{SelectedDeviceProfile.Name}”吗？不会修改设备上的任何配置。", "删除配置档案", MessageBoxButton.YesNo, MessageBoxImage.Warning) != MessageBoxResult.Yes)
        {
            return;
        }

        var index = DeviceProfiles.IndexOf(SelectedDeviceProfile);
        DeviceProfiles.Remove(SelectedDeviceProfile);
        SelectedDeviceProfile = DeviceProfiles[Math.Clamp(index, 0, DeviceProfiles.Count - 1)];
        SaveSettings(false);
    }

    private void ApplySelectedProfile(DeviceProfileSettings profile)
    {
        Device.ApplyProfile(profile);
        DeviceUrl = NormalizeUdpEndpoint(profile.DeviceUrl);
        BleDeviceAddress = profile.BleDeviceAddress;
        ConnectionMode = profile.ConnectionMode == "ble" ? "ble" : "udp";
        Hostname = profile.Hostname;
        PushIntervalMs = Math.Clamp(profile.PushIntervalMs, 50, 25000);
        ResourceSampleIntervalMs = Math.Clamp(profile.ResourceSampleIntervalMs, 50, 25000);
        SelectedView = ValidViews.Contains(profile.SelectedView) ? profile.SelectedView : "overview";
        AdminToken = profile.AdminToken;
        StatusDetail = $"已切换到配置档案“{profile.Name}”。";
        SecretsChanged?.Invoke(this, EventArgs.Empty);
    }

    private void SaveCurrentProfile()
    {
        if (_selectedDeviceProfile is null)
        {
            return;
        }

        Device.WriteProfile();
        _selectedDeviceProfile.DeviceUrl = DeviceUrl;
        _selectedDeviceProfile.ConnectionMode = ConnectionMode;
        _selectedDeviceProfile.BleDeviceAddress = BleDeviceAddress;
        _selectedDeviceProfile.Hostname = Hostname;
        _selectedDeviceProfile.PushIntervalMs = PushIntervalMs;
        _selectedDeviceProfile.ResourceSampleIntervalMs = ResourceSampleIntervalMs;
        _selectedDeviceProfile.SelectedView = SelectedView;
        _selectedDeviceProfile.AdminToken = AdminToken;
    }
}
