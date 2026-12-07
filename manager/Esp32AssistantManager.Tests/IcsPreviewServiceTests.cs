using Esp32AssistantManager.Services;

namespace Esp32AssistantManager.Tests;

public sealed class IcsPreviewServiceTests
{
    [Fact]
    public void Parse_ReadsFoldedEscapedTimedEvent()
    {
        var result = IcsPreviewService.Parse("BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nDTSTART:20261116T080000\r\nDTEND:20261116T094000\r\nSUMMARY:高等数学\\,\r\n 习题课\r\nLOCATION:教学楼\\;B107\r\nEND:VEVENT\r\nEND:VCALENDAR");

        var item = Assert.Single(result.Events);
        Assert.Equal(new DateTime(2026, 11, 16, 8, 0, 0), item.Start);
        Assert.Equal(new DateTime(2026, 11, 16, 9, 40, 0), item.End);
        Assert.Equal("高等数学,习题课", item.Summary);
        Assert.Equal("教学楼;B107", item.Location);
        Assert.Equal("08:00 - 09:40", item.TimeText);
    }

    [Fact]
    public void Parse_ReadsAllDayEvent()
    {
        var result = IcsPreviewService.Parse("BEGIN:VEVENT\nDTSTART:20261116\nSUMMARY:全天活动\nEND:VEVENT");

        var item = Assert.Single(result.Events);
        Assert.True(item.AllDay);
        Assert.Equal("全天", item.TimeText);
        Assert.Equal(item.Start.AddDays(1), item.End);
    }

    [Fact]
    public void Parse_ExpandsDailyRuleWithCount()
    {
        var result = IcsPreviewService.Parse("BEGIN:VEVENT\nDTSTART:20261116T080000\nRRULE:FREQ=DAILY;COUNT=3\nSUMMARY:晨会\nEND:VEVENT", new DateTime(2026, 11, 16));

        Assert.Equal(3, result.Events.Count);
        Assert.Equal(new DateTime(2026, 11, 18, 8, 0, 0), result.Events[2].Start);
    }

    [Fact]
    public void Parse_ExpandsWeeklyByDayRule()
    {
        var result = IcsPreviewService.Parse("BEGIN:VEVENT\nDTSTART:20261116T080000\nRRULE:FREQ=WEEKLY;COUNT=4;BYDAY=MO,WE\nSUMMARY:课程\nEND:VEVENT", new DateTime(2026, 11, 16));

        Assert.Equal(4, result.Events.Count);
        Assert.Equal([16, 18, 23, 25], result.Events.Select(item => item.Start.Day).ToArray());
    }

    [Fact]
    public void Parse_ExpandsMonthlyRuleAndSkipsInvalidMonthDay()
    {
        var result = IcsPreviewService.Parse("BEGIN:VEVENT\nDTSTART:20260131T090000\nRRULE:FREQ=MONTHLY;COUNT=3\nSUMMARY:月末总结\nEND:VEVENT", new DateTime(2026, 1, 1));

        Assert.Equal(3, result.Events.Count);
        Assert.Equal([31, 31, 31], result.Events.Select(item => item.Start.Day).ToArray());
        Assert.Equal([1, 3, 5], result.Events.Select(item => item.Start.Month).ToArray());
    }

    [Fact]
    public void Parse_UnsupportedRuleReturnsWarningInsteadOfWrongSchedule()
    {
        var result = IcsPreviewService.Parse("BEGIN:VEVENT\nDTSTART:20261116T080000\nRRULE:FREQ=YEARLY\nSUMMARY:年度活动\nEND:VEVENT");

        Assert.Empty(result.Events);
        Assert.Single(result.Warnings);
    }

    [Fact]
    public void Parse_IgnoresNestedValarmSummaryAndDuration()
    {
        var ics = """
            BEGIN:VCALENDAR
            BEGIN:VEVENT
            DTSTART:20261207T080000
            DTEND:20261207T094000
            SUMMARY:高等数学
            LOCATION:一教 201
            BEGIN:VALARM
            ACTION:DISPLAY
            SUMMARY:Alarm notification
            DURATION:PT15M
            TRIGGER:-PT15M
            END:VALARM
            END:VEVENT
            END:VCALENDAR
            """;

        var result = IcsPreviewService.Parse(ics);

        var item = Assert.Single(result.Events);
        Assert.Equal("高等数学", item.Summary);
        Assert.Equal("08:00 - 09:40", item.TimeText);
        Assert.Equal("一教 201", item.Location);
    }

    [Fact]
    public void Parse_StripsUtf8BomAndConvertsUtcToLocal()
    {
        var ics = "\uFEFFBEGIN:VEVENT\r\nDTSTART:20261207T010000Z\r\nDTEND:20261207T023000Z\r\nSUMMARY:组会\r\nEND:VEVENT";

        var result = IcsPreviewService.Parse(ics);

        var item = Assert.Single(result.Events);
        var expectedStart = new DateTime(2026, 12, 7, 1, 0, 0, DateTimeKind.Utc).ToLocalTime();
        var expectedEnd = new DateTime(2026, 12, 7, 2, 30, 0, DateTimeKind.Utc).ToLocalTime();
        Assert.Equal(expectedStart, item.Start);
        Assert.Equal(expectedEnd, item.End);
        Assert.Equal("组会", item.Summary);
    }

    [Fact]
    public void Parse_AllowsZeroDurationPointEvent()
    {
        var ics = "BEGIN:VEVENT\nDTSTART:20261207T140000\nDTEND:20261207T140000\nSUMMARY:作业截止\nEND:VEVENT";

        var result = IcsPreviewService.Parse(ics);

        var item = Assert.Single(result.Events);
        Assert.Empty(result.Warnings);
        Assert.Equal("14:00", item.TimeText);
    }

    [Fact]
    public void DecodeIcsBytes_FallsBackToGb18030WhenNotValidUtf8()
    {
        // "测试" in GBK/GB18030 is B2 E2 CA D4 (invalid UTF-8)
        byte[] gbkBytes = [0x42, 0x45, 0x47, 0x49, 0x4E, 0x3A, 0x56, 0x45, 0x56, 0x45, 0x4E, 0x54, 0x0A,
            0x44, 0x54, 0x53, 0x54, 0x41, 0x52, 0x54, 0x3A, 0x32, 0x30, 0x32, 0x36, 0x31, 0x32, 0x30, 0x37, 0x54, 0x30, 0x39, 0x30, 0x30, 0x30, 0x30, 0x0A,
            0x53, 0x55, 0x4D, 0x4D, 0x41, 0x52, 0x59, 0x3A, 0xB2, 0xE2, 0xCA, 0xD4, 0x0A,
            0x45, 0x4E, 0x44, 0x3A, 0x56, 0x45, 0x56, 0x45, 0x4E, 0x54];

        var text = IcsPreviewService.DecodeIcsBytes(gbkBytes);
        var result = IcsPreviewService.Parse(text);

        var item = Assert.Single(result.Events);
        Assert.Equal("测试", item.Summary);
        Assert.Empty(result.Warnings);
    }

    [Fact]
    public void Parse_FlagsSuspiciousEncodingControlCharacters()
    {
        var result = IcsPreviewService.Parse("BEGIN:VEVENT\nDTSTART:20261102T080000\nSUMMARY:SD 鍗\u0081测试\nEND:VEVENT");

        Assert.Single(result.Events);
        Assert.Contains(result.Warnings, warning => warning.Contains("异常编码"));
    }
}
