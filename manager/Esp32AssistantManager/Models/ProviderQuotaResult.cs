namespace Esp32AssistantManager.Models;

public sealed record ProviderQuotaResult(double Remaining, string Unit)
{
    public double? MonthlyUsedRatio { get; init; }
    public double? FiveHourUsedRatio { get; init; }
    public DateTimeOffset? MonthlyResetTime { get; init; }
    public DateTimeOffset? FiveHourResetTime { get; init; }
    public double? Total { get; init; }
    public double? Percent { get; init; }
}
