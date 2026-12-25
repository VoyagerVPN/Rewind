using System.Buffers;
using System.Globalization;
using System.IO;
using System.Text.RegularExpressions;

namespace Rewind.Preview;

public static partial class ReplayFileName
{
    public const string DefaultFormat = "{app} {date:yyyy.MM.dd} - {time:HH.mm.ss.ff}.DVR";

    private static readonly SearchValues<char> InvalidFileNameChars = SearchValues.Create("<>:\"/\\|?*");
    private static readonly SearchValues<char> PlaceholderBraces = SearchValues.Create("{}");

    [GeneratedRegex(@"\{(app|date|time|n|duration|screen|size)(?::([^{}]+))?\}", RegexOptions.CultureInvariant)]
    private static partial Regex TokensRegex();

    [GeneratedRegex(@"^(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])(?:\.|$)", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant)]
    private static partial Regex ReservedDosNameRegex();

    public static string ApplicationFolder(string application)
    {
        string clean = string.Concat(application.Select(character => char.IsControl(character) || InvalidFileNameChars.Contains(character) ? '_' : character)).Trim().TrimEnd('.');
        if (string.IsNullOrEmpty(clean)) clean = "Desktop";
        if (ReservedDosNameRegex().IsMatch(clean)) clean = "_" + clean;
        return clean[..Math.Min(80, clean.Length)];
    }
    public static void Validate(string template) => _ = Format(template, "Desktop", new DateTime(2026, 10, 23, 14, 5, 9), 90, 1, "1");
    public static string Format(string template, string application, DateTime time, double seconds, int ordinal, string screen, long sizeBytes = 0)
    {
        if (string.IsNullOrWhiteSpace(template) || template.Length > 200) throw new ArgumentException(Localization.Text("Message.TheFilenameFormatMustContain1To200Characters"));
        ArgumentOutOfRangeException.ThrowIfNegative(sizeBytes);
        string remaining = TokensRegex().Replace(template, "");
        if (remaining.AsSpan().ContainsAny(PlaceholderBraces)) throw new ArgumentException(Localization.Text("Message.UnknownFilenamePlaceholder"));
        string name;
        try
        {
            name = TokensRegex().Replace(template, match => match.Groups[1].Value switch
            {
                "app" => ApplicationFolder(application), "screen" => ApplicationFolder(screen),
                "date" => time.ToString(match.Groups[2].Success ? match.Groups[2].Value : "yyyy.MM.dd", CultureInfo.InvariantCulture),
                "time" => time.ToString(match.Groups[2].Success ? match.Groups[2].Value : "HH.mm.ss.ff", CultureInfo.InvariantCulture),
                "n" => ordinal.ToString(match.Groups[2].Success ? match.Groups[2].Value : "000", CultureInfo.InvariantCulture),
                "size" => match.Groups[2].Success ? throw new ArgumentException(Localization.Text("Message.UseTheSizePlaceholderWithoutAnAdditionalFormat")) : FormatSize(sizeBytes),
                _ => TimeSpan.FromSeconds(Math.Max(0, seconds)).ToString(@"mm\-ss", CultureInfo.InvariantCulture)
            });
        }
        catch (FormatException) { throw new ArgumentException(Localization.Text("Message.InvalidDateTimeOrNumberFormat")); }
        if (name.AsSpan().ContainsAny(InvalidFileNameChars) || name.Any(char.IsControl) || name is "." or ".." || name.Trim().Length == 0 || name.EndsWith('.') || name.Length > 220 || ReservedDosNameRegex().IsMatch(name.Trim()))
            throw new ArgumentException(Localization.Text("Message.TheNameContainsInvalidCharactersOrIsTooLong"));
        return name.EndsWith(".mp4", StringComparison.OrdinalIgnoreCase) ? name : name + ".mp4";
    }
    private static string FormatSize(long bytes)
    {
        string[] units = ["Б", "КБ", "МБ", "ГБ", "ТБ"];
        double value = bytes; int unit = 0;
        while (value >= 1024 && unit < units.Length - 1) { value /= 1024; unit++; }
        return value.ToString(unit == 0 ? "0" : "0.0", CultureInfo.InvariantCulture) + " " + units[unit];
    }

    public static string Reserve(string directory, string template, string application, DateTime time, double seconds, string screen, bool multiple, long sizeBytes = 0)
    {
        Directory.CreateDirectory(directory);
        int ordinal = template.Contains("{n", StringComparison.Ordinal) ? Directory.EnumerateFiles(directory, "*.mp4").Count(file => !file.EndsWith(".partial.mp4", StringComparison.OrdinalIgnoreCase)) + 1 : 1;
        string name = Format(template, application, time, seconds, ordinal, screen, sizeBytes);
        string baseName = Path.GetFileNameWithoutExtension(name);
        string screenSuffix = multiple && !template.Contains("{screen}", StringComparison.Ordinal) ? " - " + ApplicationFolder(screen) : "";
        string fullDirectory = Path.GetFullPath(directory);
        // Учитываем длину каталога и резервного суффикса .partial.mp4, чтобы путь оставался в пределах MAX_PATH и 255 символов NTFS.
        int availableInMaxPath = 259 - fullDirectory.Length - 1;
        int maxFileNameLength = availableInMaxPath >= 16 ? Math.Min(255, availableInMaxPath) : 32;
        for (int collision = 0; collision < 10000; collision++)
        {
            string collisionSuffix = collision == 0 ? "" : $" ({collision + 1})";
            int budgetBeforeExtension = Math.Max(1, maxFileNameLength - collisionSuffix.Length - ".partial.mp4".Length);
            string effectiveScreenSuffix = screenSuffix;
            if (effectiveScreenSuffix.Length > 0 && effectiveScreenSuffix.Length >= budgetBeforeExtension)
            {
                int maxScreen = Math.Max(0, budgetBeforeExtension - 2);
                effectiveScreenSuffix = maxScreen > 0 ? effectiveScreenSuffix[..maxScreen].TrimEnd(' ', '.') : "";
            }
            int maxBaseLength = Math.Max(1, budgetBeforeExtension - effectiveScreenSuffix.Length);
            string trimmedBase = baseName.Length > maxBaseLength ? baseName[..maxBaseLength].TrimEnd(' ', '.') : baseName;
            if (string.IsNullOrEmpty(trimmedBase) || ReservedDosNameRegex().IsMatch(trimmedBase))
                trimmedBase = maxBaseLength >= 6 ? "replay" : "r";
            string fileName = trimmedBase + effectiveScreenSuffix + collisionSuffix + ".mp4";
            string candidate = Path.Combine(directory, fileName);
            if (File.Exists(candidate)) continue;
            string reservationPath = Path.ChangeExtension(candidate, ".partial.mp4");
            try { using var reservation = new FileStream(reservationPath, FileMode.CreateNew, FileAccess.Write, FileShare.None); return candidate; }
            catch (IOException) when (File.Exists(reservationPath)) { }
        }
        throw new IOException(Localization.Text("Message.CouldNotFindAnAvailableClipName"));
    }
}
