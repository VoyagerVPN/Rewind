using System.Collections;
using System.Globalization;
using System.Resources;
using System.Text.RegularExpressions;
using Rewind.Preview;
using Xunit;

namespace ReplayUiChecks;

[CollectionDefinition(Name, DisableParallelization = true)]
public sealed class LocalizationCollection
{
    public const string Name = "Localization";
}

internal sealed class TempDirectory : IDisposable
{
    public string Path { get; }

    public TempDirectory(string prefix)
    {
        Path = System.IO.Path.Combine(System.IO.Path.GetTempPath(), prefix + "-" + Guid.NewGuid().ToString("N"));
    }

    public void EnsureCreated() => Directory.CreateDirectory(Path);

    public string Combine(params string[] segments) => System.IO.Path.Combine([Path, .. segments]);

    public void Dispose()
    {
        if (Directory.Exists(Path))
            Directory.Delete(Path, recursive: true);
    }
}

[Collection(LocalizationCollection.Name)]
public sealed partial class LocalizationTests
{
    [GeneratedRegex(@"(?<!\{)\{(\d+)(?:[^}]*)\}", RegexOptions.CultureInvariant)]
    private static partial Regex PlaceholderRegex();

    [GeneratedRegex(@"\{DynamicResource\s+((?:Ui|Setup|Settings)\.[^}\s]+)\}|(?:Localization|UiLanguage)\.(?:Text|Format)\(""([^""]+)""", RegexOptions.CultureInvariant)]
    private static partial Regex ResourceReferenceRegex();

    private static string FindRepositoryRoot()
    {
        string[] candidates = [AppContext.BaseDirectory, Directory.GetCurrentDirectory()];
        foreach (string start in candidates)
        {
            if (string.IsNullOrWhiteSpace(start)) continue;
            DirectoryInfo? current = new(Path.GetFullPath(start));
            while (current is not null)
            {
                if (File.Exists(Path.Combine(current.FullName, "version.json")) &&
                    Directory.Exists(Path.Combine(current.FullName, "src", "ReplayUi")) &&
                    Directory.Exists(Path.Combine(current.FullName, "src", "Rewind.Core")))
                {
                    return current.FullName;
                }
                current = current.Parent;
            }
        }
        throw new DirectoryNotFoundException("Could not locate repository root containing version.json, src/ReplayUi, and src/Rewind.Core.");
    }

    [Fact]
    public void LocalizedResourcesChangeWithSelectedLanguage()
    {
        Localization.SetLanguage("en");
        Assert.Equal("Install", Localization.Text("Setup.Install"));

        Localization.SetLanguage("ru");
        Assert.Equal("Установить", Localization.Text("Setup.Install"));
        Assert.Contains(Localization.All(), entry => entry.Key == "Setup.Install" && entry.Value == "Установить");
    }

    [Fact]
    public void ResourceSetsAndFormatArgumentsMatch()
    {
        var resources = new ResourceManager("Rewind.Preview.Languages.Strings", typeof(Localization).Assembly);
        ResourceSet englishResources = resources.GetResourceSet(CultureInfo.InvariantCulture, true, false)
            ?? throw new InvalidOperationException("The neutral English resource set is missing.");
        ResourceSet russianResources = resources.GetResourceSet(CultureInfo.GetCultureInfo("ru"), true, false)
            ?? throw new InvalidOperationException("The Russian satellite resource set is missing.");

        string[] englishKeys = englishResources.Cast<DictionaryEntry>().Select(entry => (string)entry.Key).Order().ToArray();
        string[] russianKeys = russianResources.Cast<DictionaryEntry>().Select(entry => (string)entry.Key).Order().ToArray();
        Assert.Equal(englishKeys, russianKeys);

        foreach (string key in englishKeys)
        {
            string en = englishResources.GetString(key) ?? throw new InvalidOperationException("Missing English value: " + key);
            string ru = russianResources.GetString(key) ?? throw new InvalidOperationException("Missing Russian value: " + key);
            string[] enPlaceholders = PlaceholderRegex().Matches(en).Select(match => match.Groups[1].Value).Order().ToArray();
            string[] ruPlaceholders = PlaceholderRegex().Matches(ru).Select(match => match.Groups[1].Value).Order().ToArray();
            Assert.Equal(enPlaceholders, ruPlaceholders);
        }

        string repoRoot = FindRepositoryRoot();
        string[] sourceDirectories =
        [
            Path.Combine(repoRoot, "src", "Rewind.Core"),
            Path.Combine(repoRoot, "src", "ReplayUi"),
        ];

        int referencesChecked = 0;
        foreach (string directory in sourceDirectories)
        {
            foreach (string file in Directory.EnumerateFiles(directory, "*", SearchOption.TopDirectoryOnly)
                .Where(file => file.EndsWith(".xaml", StringComparison.OrdinalIgnoreCase) || file.EndsWith(".cs", StringComparison.OrdinalIgnoreCase)))
            {
                string source = File.ReadAllText(file);
                foreach (Match reference in ResourceReferenceRegex().Matches(source))
                {
                    referencesChecked++;
                    string key = reference.Groups[1].Success ? reference.Groups[1].Value : reference.Groups[2].Value;
                    Assert.True(
                        englishResources.GetString(key) is not null && russianResources.GetString(key) is not null,
                        $"Missing localized resource {key} in {Path.GetFileName(file)}.");
                }
            }
        }

        Assert.True(referencesChecked >= 100, $"Expected at least 100 localization references audited, got {referencesChecked}.");
    }

    [Fact]
    public void EnglishReplayNotificationsUseEnglishFormattingAndPlurals()
    {
        Localization.SetLanguage("en");
        Assert.Equal("5:00 · 1.0 MB · 1 screen\nfirst.mp4", ReplayNotificationText.SavedDetail(300, 1048576, ["first.mp4"]));
        Assert.Equal("2 screens", ReplayNotificationText.ScreenCount(2));
        Assert.Equal("0 screens", ReplayNotificationText.ScreenCount(0));
    }

    [Fact]
    public void LanguageSelectionSurvivesRestartAndDefaultsToSupportedSystemLanguage()
    {
        using var temp = new TempDirectory("rewind-language");
        string savedPath = temp.Combine("language.json");
        var language = new LanguagePreferencesFile(savedPath);

        Assert.Equal("ru", language.Load("ru-RU"));
        Assert.Equal("en", language.Load("en-US"));
        Assert.Equal("en", language.Load("fr-FR"));

        language.SetInitialLanguage("ru");
        Assert.Equal("ru", language.Load("en-US"));

        language.Save("en");
        Assert.Equal("en", new LanguagePreferencesFile(savedPath).Load("ru-RU"));

        language.SetInitialLanguage("ru");
        Assert.Equal("en", language.Load("ru-RU"));

        bool rejected = false;
        using (new FileStream(savedPath, FileMode.Open, FileAccess.Read, FileShare.None))
        {
            try { language.Save("ru"); }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException) { rejected = true; }
        }

        Assert.True(rejected);
        Assert.Equal("en", language.Load("ru-RU"));
        Assert.Empty(Directory.GetFiles(temp.Path, "*.new"));
    }

    [Fact]
    public void OneSaveToastFormatsParametersThenOneFilenamePerLine()
    {
        Localization.SetLanguage("ru");
        Assert.Equal("5:00 · 1,0 МБ · 1 экран\nfirst.mp4", ReplayNotificationText.SavedDetail(300, 1048576, ["first.mp4"]));
        Assert.Equal(
            "5:00 · 3,0 МБ · 3 экрана\nfirst.mp4\nsecond.mp4\nthird.mp4",
            ReplayNotificationText.SavedDetail(300, 3145728, ["first.mp4", "second.mp4", "third.mp4"]));
    }

    [Fact]
    public void NotificationScreenCountsUseRussianFormsIncludingTeensAndHundreds()
    {
        Localization.SetLanguage("ru");
        (int Count, string Expected)[] cases =
        [
            (0, "0 экранов"), (1, "1 экран"), (2, "2 экрана"), (3, "3 экрана"), (4, "4 экрана"),
            (5, "5 экранов"), (6, "6 экранов"), (7, "7 экранов"), (8, "8 экранов"), (9, "9 экранов"),
            (10, "10 экранов"), (11, "11 экранов"), (12, "12 экранов"), (13, "13 экранов"), (14, "14 экранов"), (15, "15 экранов"),
            (20, "20 экранов"), (21, "21 экран"), (22, "22 экрана"), (23, "23 экрана"), (24, "24 экрана"), (25, "25 экранов"),
            (101, "101 экран"), (102, "102 экрана"), (104, "104 экрана"), (105, "105 экранов"),
            (111, "111 экранов"), (112, "112 экранов"), (114, "114 экранов"), (115, "115 экранов"),
            (121, "121 экран"), (122, "122 экрана"), (1000, "1000 экранов"), (1001, "1001 экран"), (1011, "1011 экранов"),
        ];

        foreach (var (count, expected) in cases)
            Assert.Equal(expected, ReplayNotificationText.ScreenCount(count));
    }
}
