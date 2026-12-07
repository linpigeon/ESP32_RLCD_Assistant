namespace Esp32AssistantManager.Models;

public sealed class IcsEventPreview
{
    public required DateTime Start { get; init; }
    public required DateTime End { get; init; }
    public required string Summary { get; init; }
    public required string Location { get; init; }
    public required bool AllDay { get; init; }
    public string DateText => Start.ToString("yyyy-MM-dd dddd");
    public string TimeText => AllDay ? "全天" : End > Start ? $"{Start:HH:mm} - {End:HH:mm}" : $"{Start:HH:mm}";
}

public sealed class IcsParseResult
{
    public required IReadOnlyList<IcsEventPreview> Events { get; init; }
    public required IReadOnlyList<string> Warnings { get; init; }
}
