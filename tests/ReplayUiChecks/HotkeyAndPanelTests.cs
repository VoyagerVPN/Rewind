using System.Text.Json;
using Rewind.Preview;
using Xunit;

namespace ReplayUiChecks;

public sealed class HotkeyAndPanelTests
{
    [Fact]
    public void RecordingChordRequiresSAndF10WithoutModifiersOrAutoRepeat()
    {
        var capturePress = new HeldKeyPressTracker(new HotkeyChord(0, 0x79, 0x53));
        Assert.False(capturePress.Update(0x79, true, 0, heldDown: false, windowsDown: false));

        capturePress.Update(0x79, false, 0, false, false);
        Assert.True(capturePress.Update(0x79, true, 0, true, false));
        Assert.False(capturePress.Update(0x79, true, 0, true, false));
        Assert.False(capturePress.Update(0x53, true, 0, true, false));

        capturePress.Update(0x79, false, 0, true, false);
        Assert.False(capturePress.Update(0x79, true, 4, true, false));

        capturePress.Update(0x79, false, 0, true, false);
        Assert.False(capturePress.Update(0x79, true, 0, true, true));

        capturePress.Update(0x79, false, 0, true, false);
        Assert.True(capturePress.Update(0x79, true, 0, true, false));
    }

    [Fact]
    public void LegacyHotkeysGainNewActionsWithoutLosingUserBindings()
    {
        using var temp = new TempDirectory("rewind-hotkeys");
        temp.EnsureCreated();
        string path = temp.Combine("hotkeys.json");
        var hotkeyFile = new HotkeySettingsFile(path);

        File.WriteAllText(path, """
            {"Panel":{"Modifiers":3,"Key":81},"Save":null,"SaveAll":null,
             "Player":{"Pause":{"Modifiers":0,"Key":74},"PreviousFrame":null,"NextFrame":null,"Backward":null,"Forward":null}}
            """);
        HotkeySettings migrated = hotkeyFile.Load();

        using var migratedJson = JsonDocument.Parse(JsonSerializer.Serialize(migrated));
        JsonElement keys = migratedJson.RootElement;
        Assert.True(keys.TryGetProperty("CaptureToggle", out JsonElement captureKey));
        Assert.Equal(0u, captureKey.GetProperty("Modifiers").GetUInt32());
        Assert.Equal(0x79u, captureKey.GetProperty("Key").GetUInt32());
        Assert.Equal(0x53u, captureKey.GetProperty("HeldKey").GetUInt32());
        Assert.Equal(2u, keys.GetProperty("Settings").GetProperty("Modifiers").GetUInt32());
        Assert.Equal(0xbcu, keys.GetProperty("Settings").GetProperty("Key").GetUInt32());
        Assert.Equal(0x24u, keys.GetProperty("Player").GetProperty("GoToStart").GetProperty("Key").GetUInt32());
        Assert.Equal(0x2eu, keys.GetProperty("Player").GetProperty("Delete").GetProperty("Key").GetUInt32());
        Assert.Equal(new HotkeyChord(3, 0x51), migrated.Panel);
        Assert.Null(migrated.Save);
        Assert.Equal(new HotkeyChord(0, 0x4a), migrated.PlayerBindings.Pause);
    }

    [Fact]
    public void NewDefaultsNeverReplaceConflictingLegacyBindings()
    {
        using var temp = new TempDirectory("rewind-hotkeys-conflict");
        temp.EnsureCreated();
        string path = temp.Combine("hotkeys.json");
        var hotkeyFile = new HotkeySettingsFile(path);

        File.WriteAllText(path, """
            {"Panel":{"Modifiers":2,"Key":188},"Save":null,"SaveAll":null,
             "Player":{"Pause":{"Modifiers":0,"Key":36},"PreviousFrame":null,"NextFrame":null,"Backward":{"Modifiers":0,"Key":46},"Forward":null}}
            """);
        HotkeySettings occupied = hotkeyFile.Load();

        Assert.Equal(new HotkeyChord(2, 0xbc), occupied.Panel);
        Assert.Equal(new HotkeyChord(0, 0x24), occupied.PlayerBindings.Pause);
        Assert.Null(occupied.Settings);
        Assert.Null(occupied.PlayerBindings.GoToStart);
        Assert.Null(occupied.PlayerBindings.Delete);
    }

    [Fact]
    public void CustomAndDisabledHotkeysSurviveRestart()
    {
        using var temp = new TempDirectory("rewind-hotkeys-persist");
        var hotkeyFile = new HotkeySettingsFile(temp.Combine("hotkeys.json"));

        Assert.Equal(HotkeySettings.Default, hotkeyFile.Load());

        HotkeySettings custom = HotkeySettings.Default with { Panel = new HotkeyChord(3, 0x51), SaveAll = null };
        hotkeyFile.Save(custom);
        Assert.Equal(custom, hotkeyFile.Load());
    }

    [Fact]
    public void LeftPanelUsesFullMonitorHeightAndDpi()
    {
        PanelBounds panel = PanelGeometry.ForMonitor(0, 0, 2560, 1440, 1.25, playerVisible: false);
        Assert.Equal(new PanelBounds(0, 0, 650, 1440), panel);
    }

    [Fact]
    public void PlayerExtendsSameOverlay()
    {
        PanelBounds withPlayer = PanelGeometry.ForMonitor(0, 0, 2560, 1440, 1.25, playerVisible: true);
        Assert.Equal(new PanelBounds(0, 0, 2560, 1440), withPlayer);
    }

    [Fact]
    public void PlayerSurfaceIsVerticallyCompact()
    {
        Assert.Equal(1240, PanelGeometry.PlayerSurfaceHeight(2040, 1440, 1));
    }

    [Fact]
    public void DesktopIsExposedAroundPlayerAtNormalAndScaledDpi()
    {
        Assert.Equal(new PanelBounds(536, 100, 2008, 1240), PanelGeometry.PlayerSurfaceBounds(2560, 1440, 1));
        Assert.Equal(new PanelBounds(670, 126, 1870, 1189), PanelGeometry.PlayerSurfaceBounds(2560, 1440, 1.25));
    }
}
