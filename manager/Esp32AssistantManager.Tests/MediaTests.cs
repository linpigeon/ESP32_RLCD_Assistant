using System.Buffers.Binary;
using System.Text.Json;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class MediaTests
{
    private static readonly Guid SessionId = new("00112233-4455-6677-8899-aabbccddeeff");
    private const string Token = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    [Fact]
    public void Create_MediaViewUsesProtocolValueFiveAndMediaPayload()
    {
        var snapshot = new HostStatusSnapshot
        {
            Hostname = "TEST-PC",
            View = "media",
            Media = new MediaStatus { Title = "测试歌曲", Artist = "歌手", Source = "网易云音乐", State = "playing" }
        };

        var packet = HostPacket.Create(SessionId, 9, snapshot, Token);
        var length = BinaryPrimitives.ReadUInt16LittleEndian(packet.AsSpan(28, 2));
        using var json = JsonDocument.Parse(packet.AsMemory(64, length));

        Assert.Equal(5, packet[30]);
        Assert.Equal("测试歌曲", json.RootElement.GetProperty("media").GetProperty("title").GetString());
        Assert.Equal("playing", json.RootElement.GetProperty("media").GetProperty("state").GetString());
    }

    [Fact]
    public void Create_MediaSectionOmitsOtherTelemetry()
    {
        var snapshot = new HostStatusSnapshot
        {
            Hostname = "TEST-PC",
            View = "media",
            Media = new MediaStatus { Title = "Song", State = "paused" }
        };
        var packet = HostPacket.Create(SessionId, 1, snapshot, Token, HostPacketSections.Media, false);
        var length = BinaryPrimitives.ReadUInt16LittleEndian(packet.AsSpan(28, 2));
        using var json = JsonDocument.Parse(packet.AsMemory(64, length));

        Assert.True(json.RootElement.TryGetProperty("media", out _));
        Assert.False(json.RootElement.TryGetProperty("resources", out _));
        Assert.False(json.RootElement.TryGetProperty("providers", out _));
        Assert.False(json.RootElement.TryGetProperty("ai", out _));
    }

    [Fact]
    public void ValidateContent_RejectsInvalidMediaStateAndLongSource()
    {
        var invalidState = new HostStatusSnapshot { Media = new MediaStatus { State = "unknown" } };
        Assert.Throws<ArgumentException>(() => HostStatusValidator.ValidateContent(invalidState));

        var longSource = new HostStatusSnapshot { Media = new MediaStatus { State = "playing", Source = new string('x', 16) } };
        Assert.Throws<ArgumentException>(() => HostStatusValidator.ValidateContent(longSource));
    }

    [Fact]
    public async Task SystemMediaMonitor_ReadsWindowsSessionWithoutErrors()
    {
        using var monitor = new SystemMediaMonitor();
        var snapshot = await monitor.GetSnapshotAsync(CancellationToken.None);
        var cached = await monitor.GetSnapshotAsync(CancellationToken.None);

        Assert.Contains(snapshot.State, new[] { "playing", "paused", "stopped" });
        Assert.Equal(snapshot.State, cached.State);
    }

    [Theory]
    [InlineData("com.netease.cloudmusic", "网易云音乐")]
    [InlineData("Microsoft.MSEdge", "Edge")]
    [InlineData("Google.Chrome", "Chrome")]
    public void FriendlySourceName_IdentifiesCommonApps(string appId, string expected)
    {
        Assert.Equal(expected, SystemMediaMonitor.FriendlySourceName(appId));
    }
}
