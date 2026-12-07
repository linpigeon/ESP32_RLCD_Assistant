namespace Esp32AssistantManager.Models;

public sealed class BleDeviceInfo
{
    public required string Address { get; init; }
    public required string Name { get; init; }
    public short SignalStrength { get; init; }
    public string DisplayName => $"{Name}  ·  {Address}  ·  {SignalStrength} dBm";
}
