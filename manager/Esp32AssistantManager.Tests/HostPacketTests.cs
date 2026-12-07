using System.Buffers.Binary;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using Esp32AssistantManager.Models;
using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class HostPacketTests
{
    private static readonly Guid SessionId = new("00112233-4455-6677-8899-aabbccddeeff");
    private const string Token = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    [Fact]
    public void Create_WritesProtocolHeaderPayloadAndHmac()
    {
        var snapshot = CreateSnapshot();
        var packet = HostPacket.Create(SessionId, 0x01020304, snapshot, Token);

        Assert.Equal("EAH1"u8.ToArray(), packet[..4]);
        Assert.Equal(1, packet[4]);
        Assert.Equal(64, BinaryPrimitives.ReadUInt16LittleEndian(packet.AsSpan(6, 2)));
        Assert.Equal(SessionId.ToByteArray(bigEndian: true), packet[8..24]);
        Assert.Equal(0x01020304u, BinaryPrimitives.ReadUInt32LittleEndian(packet.AsSpan(24, 4)));
        Assert.Equal(1, packet[30]);

        var payloadLength = BinaryPrimitives.ReadUInt16LittleEndian(packet.AsSpan(28, 2));
        Assert.Equal(packet.Length, 64 + payloadLength);
        using var payload = JsonDocument.Parse(packet.AsMemory(64, payloadLength));
        Assert.Equal(snapshot.SentAt, payload.RootElement.GetProperty("sent_at").GetInt64());
        Assert.False(payload.RootElement.TryGetProperty("session_id", out _));
        Assert.False(payload.RootElement.TryGetProperty("seq", out _));
        Assert.False(payload.RootElement.TryGetProperty("view", out _));

        using var hmac = new HMACSHA256(Encoding.ASCII.GetBytes(Token));
        var message = packet[..32].Concat(packet[64..]).ToArray();
        Assert.Equal(hmac.ComputeHash(message), packet[32..64]);
    }

    [Fact]
    public void Create_BleSectionOmitsOtherSectionsAndView()
    {
        var packet = HostPacket.Create(
            SessionId,
            7,
            CreateSnapshot(),
            Token,
            HostPacketSections.Resources,
            includeView: false);
        var payloadLength = BinaryPrimitives.ReadUInt16LittleEndian(packet.AsSpan(28, 2));
        using var payload = JsonDocument.Parse(packet.AsMemory(64, payloadLength));

        Assert.Equal(0, packet[30]);
        Assert.False(payload.RootElement.TryGetProperty("hostname", out _));
        Assert.True(payload.RootElement.TryGetProperty("resources", out _));
        Assert.False(payload.RootElement.TryGetProperty("providers", out _));
        Assert.False(payload.RootElement.TryGetProperty("ai", out _));
    }

    [Fact]
    public void Create_UnknownFiveHourQuotaIsNullInsteadOfZeroPercent()
    {
        var packet = HostPacket.Create(SessionId, 1, CreateSnapshot(), Token);
        var payloadLength = BinaryPrimitives.ReadUInt16LittleEndian(packet.AsSpan(28, 2));
        using var payload = JsonDocument.Parse(packet.AsMemory(64, payloadLength));
        var fiveHour = payload.RootElement.GetProperty("providers").GetProperty("kimi_5h");

        Assert.Equal(JsonValueKind.Null, fiveHour.ValueKind);
    }

    [Theory]
    [InlineData(0, true)]
    [InlineData(3, true)]
    [InlineData(5, true)]
    public void TryParseAck_ReturnsStatusForMatchingSequence(byte expectedStatus, bool expected)
    {
        var ack = new byte[12];
        "EAK1"u8.CopyTo(ack);
        BinaryPrimitives.WriteUInt32LittleEndian(ack.AsSpan(4, 4), 42);
        ack[8] = expectedStatus;

        Assert.Equal(expected, HostPacket.TryParseAck(ack, 42, out var status));
        Assert.Equal(expectedStatus, status);
        Assert.False(HostPacket.TryParseAck(ack, 41, out _));
    }

    private static HostStatusSnapshot CreateSnapshot() => new()
    {
        SentAt = 1761900000,
        Hostname = "TEST-PC",
        View = "overview",
        Resources = new ResourceStatus { CpuPercent = 23.4, MemoryPercent = 61.2 },
        Providers = new ProviderStatus
        {
            Kimi = new ProviderQuota { Percent = 75, Unit = "%" },
            KimiFiveHour = null,
            DeepSeek = new ProviderQuota { Remaining = 7.25, Unit = "CNY" }
        },
        Ai = new AiStatus { State = "idle", Message = "就绪" }
    };
}
