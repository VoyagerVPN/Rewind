using System.IO;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace Rewind.Preview;

public sealed record StartupPreferences(bool AlwaysStartRecording = false, bool LastRecordingEnabled = false)
{
    [JsonIgnore] public bool ShouldStartRecording => AlwaysStartRecording || LastRecordingEnabled;
}

public sealed class StartupPreferencesFile(string path)
{
    private static readonly JsonSerializerOptions JsonOptions = new() { WriteIndented = true };

    public StartupPreferences Load() => !File.Exists(path) ? new() :
        JsonSerializer.Deserialize<StartupPreferences>(File.ReadAllText(path)) ?? throw new InvalidDataException(Localization.Text("Message.CouldNotReadStartupSettingsf84e6851"));

    public void Save(StartupPreferences preferences)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(path))!);
        string temporary = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            File.WriteAllText(temporary, JsonSerializer.Serialize(preferences, JsonOptions));
            File.Move(temporary, path, overwrite: true);
        }
        finally
        {
            try
            {
                if (File.Exists(temporary)) File.Delete(temporary);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
            }
        }
    }
}

public sealed record AppLaunchOptions(string Manifest, string DataDirectory, bool Background, string? Section)
{
    public string? ReplayDirectory { get; init; }

    public static string InstanceId(string directory) => Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(
        System.Text.Encoding.UTF8.GetBytes(Path.GetFullPath(directory).ToUpperInvariant())))[..16];

    public static bool IsValidSettingsSection(string section) =>
        section is "screens" or "audio" or "replay" or "storage" or "hotkeys";

    public static AppLaunchOptions Parse(IReadOnlyList<string> arguments, string applicationDirectory)
    {
        string[] positional = arguments.Where(argument => argument != "--background").ToArray();
        if (positional.Length != 0)
        {
            if (positional.Length is not (2 or 3) || positional.Any(argument => argument.StartsWith('-')))
                throw new ArgumentException(Localization.Text("Message.InvalidRewindLaunchArguments"));
            string? section = positional.ElementAtOrDefault(2);
            if (section is not null && !IsValidSettingsSection(section))
                throw new ArgumentException(Localization.Text("Message.UnknownSettingsSection"));
            return new(Path.GetFullPath(positional[0]), Path.GetFullPath(positional[1]), arguments.Contains("--background"), section);
        }

        string data = Path.Combine(applicationDirectory, "Data");
        string? replays = null;
        string pathsFile = Path.Combine(applicationDirectory, "install-paths.txt");
        if (File.Exists(pathsFile) && File.ReadAllLines(pathsFile) is [string dataPath, string replayPath] &&
            Path.IsPathFullyQualified(dataPath) && Path.IsPathFullyQualified(replayPath))
        {
            data = dataPath;
            replays = replayPath;
        }
        return new(Path.Combine(data, "live-clips.json"), data, arguments.Contains("--background"), null) { ReplayDirectory = replays };
    }
}
