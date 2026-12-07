using Esp32AssistantManager.ViewModels;

namespace Esp32AssistantManager.Tests;

public sealed class DeviceLogTests
{
    [Fact]
    public void FilterLogText_EmptyFilterReturnsOriginalText()
    {
        const string logs = "line 1\r\nline 2";

        Assert.Equal(logs, DeviceManagementViewModel.FilterLogText(logs, string.Empty));
        Assert.Equal(logs, DeviceManagementViewModel.FilterLogText(logs, "  "));
    }

    [Fact]
    public void FilterLogText_FiltersWholeLinesCaseInsensitively()
    {
        const string logs = "I (1) app: ready\nE (2) wifi: failed\nI (3) app: done";

        var filtered = DeviceManagementViewModel.FilterLogText(logs, "WIFI");

        Assert.Equal("E (2) wifi: failed", filtered);
    }

    [Fact]
    public void FilterLogText_NoMatchReturnsEmptyText()
    {
        Assert.Equal(string.Empty, DeviceManagementViewModel.FilterLogText("first\nsecond", "missing"));
    }
}
