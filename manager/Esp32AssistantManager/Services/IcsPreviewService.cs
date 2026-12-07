using System.Globalization;
using System.Runtime.InteropServices;
using System.Text;
using Esp32AssistantManager.Models;

namespace Esp32AssistantManager.Services;

public static class IcsPreviewService
{
    private const int MaximumEvents = 500;
    private static readonly Encoding StrictUtf8 = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false, throwOnInvalidBytes: true);

    public static string DecodeIcsBytes(byte[] bytes)
    {
        if (bytes.Length == 0)
        {
            return string.Empty;
        }
        if (bytes.Length >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF)
        {
            return Encoding.UTF8.GetString(bytes, 3, bytes.Length - 3);
        }
        if (bytes.Length >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE)
        {
            return Encoding.Unicode.GetString(bytes, 2, bytes.Length - 2);
        }
        if (bytes.Length >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF)
        {
            return Encoding.BigEndianUnicode.GetString(bytes, 2, bytes.Length - 2);
        }

        try
        {
            return StrictUtf8.GetString(bytes);
        }
        catch (DecoderFallbackException)
        {
            var gb18030 = DecodeWithWindowsCodePage(bytes, 54936);
            return gb18030 ?? Encoding.UTF8.GetString(bytes);
        }
    }

    public static bool ContainsSuspiciousEncodingArtifacts(string content)
    {
        foreach (var ch in content)
        {
            if (ch == '\uFFFD' ||
                (ch < 0x20 && ch != '\r' && ch != '\n' && ch != '\t') ||
                (ch >= 0x7F && ch <= 0x9F))
            {
                return true;
            }
        }
        return false;
    }

    private static string? DecodeWithWindowsCodePage(byte[] bytes, uint codePage)
    {
        try
        {
            var charCount = MultiByteToWideChar(codePage, 0, bytes, bytes.Length, null, 0);
            if (charCount <= 0)
            {
                return null;
            }
            var buffer = new char[charCount];
            var written = MultiByteToWideChar(codePage, 0, bytes, bytes.Length, buffer, buffer.Length);
            return written > 0 ? new string(buffer, 0, written) : null;
        }
        catch
        {
            return null;
        }
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern int MultiByteToWideChar(
        uint codePage,
        uint dwFlags,
        byte[] lpMultiByteStr,
        int cbMultiByte,
        [Out] char[]? lpWideCharStr,
        int cchWideChar);

    public static IcsParseResult Parse(string content, DateTime? recurrenceStart = null, int recurrenceDays = 180)
    {
        var rangeStart = (recurrenceStart ?? DateTime.Today).Date;
        var rangeEnd = rangeStart.AddDays(Math.Clamp(recurrenceDays, 1, 366));
        var events = new List<IcsEventPreview>();
        var warnings = new List<string>();
        CalendarEvent? current = null;
        var inAlarm = false;
        var sawEvent = false;
        foreach (var line in UnfoldLines(content))
        {
            if (line.Equals("BEGIN:VEVENT", StringComparison.OrdinalIgnoreCase))
            {
                current = new CalendarEvent();
                inAlarm = false;
                sawEvent = true;
                continue;
            }
            if (line.Equals("END:VEVENT", StringComparison.OrdinalIgnoreCase))
            {
                if (current is not null)
                {
                    ExpandEvent(current, rangeStart, rangeEnd, events, warnings);
                }
                current = null;
                inAlarm = false;
                continue;
            }
            if (current is null) continue;
            if (line.Equals("BEGIN:VALARM", StringComparison.OrdinalIgnoreCase))
            {
                inAlarm = true;
                continue;
            }
            if (line.Equals("END:VALARM", StringComparison.OrdinalIgnoreCase))
            {
                inAlarm = false;
                continue;
            }
            if (inAlarm) continue;

            var separator = line.IndexOf(':');
            if (separator <= 0) continue;
            var header = line[..separator];
            var headerParts = header.Split(';');
            var name = headerParts[0].Trim().ToUpperInvariant();
            var value = line[(separator + 1)..].Trim();
            switch (name)
            {
                case "DTSTART":
                    current.StartText = value;
                    current.StartParams = header;
                    break;
                case "DTEND":
                    current.EndText = value;
                    current.EndParams = header;
                    break;
                case "DURATION": current.DurationText = value; break;
                case "SUMMARY": current.Summary = Unescape(value); break;
                case "LOCATION": current.Location = Unescape(value); break;
                case "RRULE": current.RuleText = value; break;
            }
        }
        if (!sawEvent && !string.IsNullOrWhiteSpace(content))
        {
            warnings.Add("未在文件中找到任何 VEVENT 日程条目。");
        }
        if (ContainsSuspiciousEncodingArtifacts(content))
        {
            warnings.Add("文件内容含异常编码/控制字符，原 ICS 文件本身可能已乱码，建议重新上传干净的 UTF-8 ICS 文件。");
        }
        return new IcsParseResult
        {
            Events = events.OrderBy(item => item.Start).ThenBy(item => item.Summary).ToArray(),
            Warnings = warnings.Distinct().ToArray()
        };
    }

    private static IEnumerable<string> UnfoldLines(string content)
    {
        var normalized = content.TrimStart('\uFEFF').ReplaceLineEndings("\n");
        var current = new StringBuilder();
        foreach (var raw in normalized.Split('\n'))
        {
            var line = raw.TrimEnd('\r');
            if ((line.StartsWith(' ') || line.StartsWith('\t')) && current.Length > 0)
            {
                current.Append(line[1..]);
                continue;
            }
            if (current.Length > 0) yield return current.ToString();
            current.Clear().Append(line);
        }
        if (current.Length > 0) yield return current.ToString();
    }

    private static void ExpandEvent(CalendarEvent item, DateTime rangeStart, DateTime rangeEnd, List<IcsEventPreview> events, List<string> warnings)
    {
        if (!TryParseDate(item.StartText, item.StartParams, out var start, out var allDay))
        {
            warnings.Add($"“{item.Summary}”缺少有效的 DTSTART，已跳过。");
            return;
        }
        var duration = TimeSpan.FromHours(1);
        if (allDay) duration = TimeSpan.FromDays(1);
        if (!string.IsNullOrWhiteSpace(item.EndText) && TryParseDate(item.EndText, item.EndParams, out var end, out _))
        {
            duration = end - start;
        }
        else if (!string.IsNullOrWhiteSpace(item.DurationText) && TryParseDuration(item.DurationText, out var parsedDuration))
        {
            duration = parsedDuration;
        }
        if (duration < TimeSpan.Zero)
        {
            warnings.Add($"“{item.Summary}”的结束时间无效，已跳过。");
            return;
        }

        if (string.IsNullOrWhiteSpace(item.RuleText))
        {
            AddEvent(events, start, start + duration, item, allDay);
            return;
        }
        var rule = ParseRule(item.RuleText);
        if (!rule.TryGetValue("FREQ", out var frequency) || frequency is not ("DAILY" or "WEEKLY" or "MONTHLY"))
        {
            warnings.Add($"“{item.Summary}”使用不支持的重复规则，已跳过。");
            return;
        }
        var interval = rule.TryGetValue("INTERVAL", out var intervalText) && int.TryParse(intervalText, out var parsedInterval) ? Math.Max(1, parsedInterval) : 1;
        var count = rule.TryGetValue("COUNT", out var countText) && int.TryParse(countText, out var parsedCount) ? Math.Max(0, parsedCount) : int.MaxValue;
        var until = rule.TryGetValue("UNTIL", out var untilText) && TryParseDate(untilText, null, out var parsedUntil, out _) ? parsedUntil : DateTime.MaxValue;
        var weekDays = rule.TryGetValue("BYDAY", out var byDay) ? ParseWeekDays(byDay) : [start.DayOfWeek];
        var monthDay = rule.TryGetValue("BYMONTHDAY", out var byMonthDay) && int.TryParse(byMonthDay, out var parsedMonthDay) ? parsedMonthDay : start.Day;
        var generated = 0;
        foreach (var occurrence in EnumerateOccurrences(start, frequency, interval, weekDays, monthDay, rangeEnd))
        {
            if (occurrence > until || generated >= count) break;
            generated++;
            if (occurrence >= rangeStart && occurrence <= rangeEnd)
            {
                AddEvent(events, occurrence, occurrence + duration, item, allDay);
            }
            if (events.Count >= MaximumEvents) break;
        }
    }

    private static IEnumerable<DateTime> EnumerateOccurrences(DateTime start, string frequency, int interval, HashSet<DayOfWeek> weekDays, int monthDay, DateTime rangeEnd)
    {
        var iterationEnd = rangeEnd.Date.AddDays(1);
        if (frequency == "DAILY")
        {
            for (var date = start; date <= iterationEnd; date = date.AddDays(interval)) yield return date;
            yield break;
        }
        if (frequency == "WEEKLY")
        {
            var startWeek = start.Date.AddDays(-((int)start.DayOfWeek + 6) % 7);
            for (var date = start.Date; date <= iterationEnd; date = date.AddDays(1))
            {
                var week = date.AddDays(-((int)date.DayOfWeek + 6) % 7);
                var weekIndex = (week - startWeek).Days / 7;
                if (weekIndex >= 0 && weekIndex % interval == 0 && weekDays.Contains(date.DayOfWeek))
                {
                    yield return date.Date + start.TimeOfDay;
                }
            }
            yield break;
        }
        for (var date = new DateTime(start.Year, start.Month, 1); date <= iterationEnd; date = date.AddMonths(interval))
        {
            if (monthDay >= 1 && monthDay <= DateTime.DaysInMonth(date.Year, date.Month))
            {
                var occurrence = new DateTime(date.Year, date.Month, monthDay) + start.TimeOfDay;
                if (occurrence >= start) yield return occurrence;
            }
        }
    }

    private static void AddEvent(List<IcsEventPreview> events, DateTime start, DateTime end, CalendarEvent item, bool allDay)
    {
        if (events.Count >= MaximumEvents) return;
        events.Add(new IcsEventPreview
        {
            Start = start,
            End = end,
            Summary = string.IsNullOrWhiteSpace(item.Summary) ? "未命名日程" : item.Summary,
            Location = item.Location,
            AllDay = allDay
        });
    }

    private static bool TryParseDate(string? value, string? headerParams, out DateTime result, out bool allDay)
    {
        allDay = false;
        result = default;
        if (string.IsNullOrWhiteSpace(value)) return false;
        var text = value.Trim();
        if (text.Length == 8 && DateTime.TryParseExact(text, "yyyyMMdd", CultureInfo.InvariantCulture, DateTimeStyles.None, out result))
        {
            allDay = true;
            return true;
        }

        var isUtc = text.EndsWith('Z') || text.EndsWith('z');
        if (isUtc)
        {
            text = text[..^1];
        }
        else if (!string.IsNullOrWhiteSpace(headerParams) &&
                 (headerParams.Contains("TZID=UTC", StringComparison.OrdinalIgnoreCase) ||
                  headerParams.Contains("TZID=Etc/UTC", StringComparison.OrdinalIgnoreCase) ||
                  headerParams.Contains("TZID=GMT", StringComparison.OrdinalIgnoreCase)))
        {
            isUtc = true;
        }

        if (!DateTime.TryParseExact(
                text,
                ["yyyyMMdd'T'HHmmss", "yyyyMMdd'T'HHmm"],
                CultureInfo.InvariantCulture,
                isUtc ? DateTimeStyles.AssumeUniversal | DateTimeStyles.AdjustToUniversal : DateTimeStyles.None,
                out var parsed))
        {
            return false;
        }

        result = isUtc ? parsed.ToLocalTime() : parsed;
        return true;
    }

    private static bool TryParseDuration(string value, out TimeSpan duration)
    {
        duration = TimeSpan.Zero;
        var match = System.Text.RegularExpressions.Regex.Match(value.Trim(), @"^P(?:(\d+)W|(?:(\d+)D)?(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)?)$", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
        if (!match.Success) return false;
        var weeks = match.Groups[1].Success ? int.Parse(match.Groups[1].Value) : 0;
        var days = match.Groups[2].Success ? int.Parse(match.Groups[2].Value) : 0;
        var hours = match.Groups[3].Success ? int.Parse(match.Groups[3].Value) : 0;
        var minutes = match.Groups[4].Success ? int.Parse(match.Groups[4].Value) : 0;
        var seconds = match.Groups[5].Success ? int.Parse(match.Groups[5].Value) : 0;
        duration = new TimeSpan(weeks * 7 + days, hours, minutes, seconds);
        return true;
    }

    private static Dictionary<string, string> ParseRule(string value) => value.Split(';', StringSplitOptions.RemoveEmptyEntries)
        .Select(part => part.Split('=', 2))
        .Where(parts => parts.Length == 2)
        .ToDictionary(parts => parts[0].Trim().ToUpperInvariant(), parts => parts[1].Trim().ToUpperInvariant(), StringComparer.OrdinalIgnoreCase);

    private static HashSet<DayOfWeek> ParseWeekDays(string value)
    {
        var result = new HashSet<DayOfWeek>();
        foreach (var day in value.Split(','))
        {
            var code = day.Length >= 2 ? day[^2..] : day;
            var parsed = code switch
            {
                "MO" => DayOfWeek.Monday,
                "TU" => DayOfWeek.Tuesday,
                "WE" => DayOfWeek.Wednesday,
                "TH" => DayOfWeek.Thursday,
                "FR" => DayOfWeek.Friday,
                "SA" => DayOfWeek.Saturday,
                "SU" => DayOfWeek.Sunday,
                _ => (DayOfWeek)(-1)
            };
            if ((int)parsed >= 0) result.Add(parsed);
        }
        return result;
    }

    private static string Unescape(string value) => value.Replace("\\N", "\n", StringComparison.OrdinalIgnoreCase)
        .Replace("\\,", ",").Replace("\\;", ";").Replace("\\\\", "\\");

    private sealed class CalendarEvent
    {
        public string? StartText;
        public string? StartParams;
        public string? EndText;
        public string? EndParams;
        public string? DurationText;
        public string Summary = "未命名日程";
        public string Location = string.Empty;
        public string? RuleText;
    }
}
