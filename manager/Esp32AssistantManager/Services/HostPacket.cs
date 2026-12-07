using System.Buffers.Binary;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.Services;

[Flags]
public enum HostPacketSections
{
    Hostname = 1,
    Resources = 2,
    Providers = 4,
    Ai = 8,
    Media = 16,
    All = Hostname | Resources | Providers | Ai | Media
}

public static class HostPacket
{
    public const int HeaderLength = 64;
    public const int MaximumPacketLength = 1024;
    private static readonly JsonSerializerOptions JsonOptions = new(JsonSerializerDefaults.Web);

    public static byte[] Create(
        Guid sessionId,
        uint sequence,
        HostStatusSnapshot snapshot,
        string token,
        HostPacketSections sections = HostPacketSections.All,
        bool includeView = true)
    {
        var payload = JsonSerializer.SerializeToUtf8Bytes(new HostTelemetryPayload
        {
            SentAt = snapshot.SentAt,
            Hostname = sections.HasFlag(HostPacketSections.Hostname) ? snapshot.Hostname : null,
            Resources = sections.HasFlag(HostPacketSections.Resources) ? snapshot.Resources : null,
            Providers = sections.HasFlag(HostPacketSections.Providers) ? snapshot.Providers : null,
            Ai = sections.HasFlag(HostPacketSections.Ai) ? snapshot.Ai : null,
            Agent = sections.HasFlag(HostPacketSections.Ai) ? snapshot.Agent : null,
            Media = sections.HasFlag(HostPacketSections.Media) ? snapshot.Media : null
        }, JsonOptions);

        var packetLength = HeaderLength + payload.Length;
        if (packetLength > MaximumPacketLength)
        {
            throw new ArgumentException($"EAH1 数据包为 {packetLength} 字节，超过 1024 字节限制。");
        }

        var packet = new byte[packetLength];
        "EAH1"u8.CopyTo(packet);
        packet[4] = 1;
        packet[5] = 0;
        BinaryPrimitives.WriteUInt16LittleEndian(packet.AsSpan(6, 2), HeaderLength);
        sessionId.ToByteArray(bigEndian: true).CopyTo(packet, 8);
        BinaryPrimitives.WriteUInt32LittleEndian(packet.AsSpan(24, 4), sequence);
        BinaryPrimitives.WriteUInt16LittleEndian(packet.AsSpan(28, 2), (ushort)payload.Length);
        packet[30] = (byte)(includeView
            ? snapshot.View switch
            {
                "overview" => 1,
                "resources" => 2,
                "quotas" => 3,
                "ai" => 4,
                "media" => 5,
                _ => 0
            }
            : 0);
        payload.CopyTo(packet, HeaderLength);

        var key = Encoding.ASCII.GetBytes(token);
        try
        {
            var message = new byte[32 + payload.Length];
            Buffer.BlockCopy(packet, 0, message, 0, 32);
            Buffer.BlockCopy(payload, 0, message, 32, payload.Length);
            using var hmac = new HMACSHA256(key);
            hmac.ComputeHash(message).CopyTo(packet, 32);
        }
        finally
        {
            CryptographicOperations.ZeroMemory(key);
        }

        return packet;
    }

    public static bool TryParseAck(byte[] bytes, uint expectedSequence, out byte status)
    {
        status = 0;
        if (bytes.Length != 12 || !bytes.AsSpan(0, 4).SequenceEqual("EAK1"u8))
        {
            return false;
        }

        if (BinaryPrimitives.ReadUInt32LittleEndian(bytes.AsSpan(4, 4)) != expectedSequence)
        {
            return false;
        }

        status = bytes[8];
        return true;
    }

    public static string GetAckError(byte status) => status switch
    {
        1 => "设备拒绝了数据包格式或 JSON 字段（ACK 1）。",
        2 => "HMAC 鉴权失败（ACK 2），请核对 64 位管理令牌。",
        3 => "推送序号重复或乱序（ACK 3），请重启上位机创建新会话。",
        4 => "设备状态锁忙（ACK 4），可稍后使用下一个序号重试。",
        5 => "设备内部错误（ACK 5）。",
        _ => $"设备返回未知 ACK 状态 {status}。"
    };
}
