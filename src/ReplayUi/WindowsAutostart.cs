using System.IO;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
using System.Security;
using System.Text;
using Microsoft.Win32;

namespace Rewind.Preview;

public enum AutostartState
{
    Disabled,
    Enabled,
    BlockedByWindows
}

public static class WindowsAutostart
{
    public const string ShortcutFileName = "Rewind.lnk";
    public const string LegacyShortcutFileName = "Rewind (Setup).lnk";
    private const string StartupApprovedSubKey = @"Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\StartupFolder";

    private static string DefaultStartupDirectory() => Environment.GetFolderPath(Environment.SpecialFolder.Startup);

    private static string DefaultExecutablePath()
    {
        string? processPath = Environment.ProcessPath;
        if (!string.IsNullOrWhiteSpace(processPath)) return processPath;
        return Path.Combine(AppContext.BaseDirectory, "Rewind.exe");
    }

    public static AutostartState GetState(string? startupDirectory = null, bool checkStartupApproved = true)
    {
        string folder = startupDirectory ?? DefaultStartupDirectory();
        if (string.IsNullOrWhiteSpace(folder)) return AutostartState.Disabled;

        string primaryPath = Path.Combine(folder, ShortcutFileName);
        if (File.Exists(primaryPath))
            return checkStartupApproved && IsDisabledInStartupApproved(ShortcutFileName)
                ? AutostartState.BlockedByWindows
                : AutostartState.Enabled;

        string legacyPath = Path.Combine(folder, LegacyShortcutFileName);
        if (File.Exists(legacyPath))
            return checkStartupApproved && IsDisabledInStartupApproved(LegacyShortcutFileName)
                ? AutostartState.BlockedByWindows
                : AutostartState.Enabled;

        return AutostartState.Disabled;
    }

    public static bool IsEnabled(string? startupDirectory = null, bool checkStartupApproved = true) =>
        GetState(startupDirectory, checkStartupApproved) == AutostartState.Enabled;

    public static void SetEnabled(bool enabled, string? startupDirectory = null, string? executablePath = null, bool updateStartupApproved = true)
    {
        string folder = startupDirectory ?? DefaultStartupDirectory();
        if (string.IsNullOrWhiteSpace(folder))
            throw new IOException(Localization.Text("Message.StartupFolderUnavailable"));

        string primaryPath = Path.Combine(folder, ShortcutFileName);
        string legacyPath = Path.Combine(folder, LegacyShortcutFileName);

        // Всегда очищаем устаревший ярлык установщика, чтобы избежать дублирования записей автозапуска.
        if (File.Exists(legacyPath)) File.Delete(legacyPath);
        if (updateStartupApproved) ClearStartupApprovedEntry(LegacyShortcutFileName);

        if (enabled)
        {
            Directory.CreateDirectory(folder);
            string target = executablePath ?? DefaultExecutablePath();
            string workingDirectory = Path.GetDirectoryName(target) ?? AppContext.BaseDirectory;
            CreateShortcut(primaryPath, target, "--background", workingDirectory, "Rewind");
            if (updateStartupApproved) ClearStartupApprovedEntry(ShortcutFileName);
        }
        else
        {
            if (File.Exists(primaryPath)) File.Delete(primaryPath);
            if (updateStartupApproved) ClearStartupApprovedEntry(ShortcutFileName);
        }
    }

    internal static bool IsDisabledInStartupApproved(string shortcutName)
    {
        try
        {
            using RegistryKey? key = Registry.CurrentUser.OpenSubKey(StartupApprovedSubKey);
            return key?.GetValue(shortcutName) is byte[] bytes && bytes.Length > 0 && (bytes[0] & 1) == 1;
        }
        catch (Exception error) when (error is SecurityException or UnauthorizedAccessException or IOException)
        {
            return false;
        }
    }

    private static void ClearStartupApprovedEntry(string shortcutName)
    {
        try
        {
            using RegistryKey? key = Registry.CurrentUser.OpenSubKey(StartupApprovedSubKey, writable: true);
            key?.DeleteValue(shortcutName, throwOnMissingValue: false);
        }
        catch (Exception error) when (error is SecurityException or UnauthorizedAccessException or IOException)
        {
        }
    }

    private static void CreateShortcut(string shortcutPath, string targetPath, string arguments, string workingDirectory, string description)
    {
        var link = (IShellLinkW)new ShellLink();
        try
        {
            Marshal.ThrowExceptionForHR(link.SetPath(targetPath));
            Marshal.ThrowExceptionForHR(link.SetArguments(arguments));
            Marshal.ThrowExceptionForHR(link.SetWorkingDirectory(workingDirectory));
            Marshal.ThrowExceptionForHR(link.SetIconLocation(targetPath, 0));
            Marshal.ThrowExceptionForHR(link.SetDescription(description));
            var file = (IPersistFile)link;
            file.Save(shortcutPath, true);
        }
        finally
        {
            Marshal.FinalReleaseComObject(link);
        }
    }

    [ComImport]
    [Guid("00021401-0000-0000-C000-000000000046")]
    private class ShellLink
    {
    }

    [ComImport]
    [InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    [Guid("000214F9-0000-0000-C000-000000000046")]
    private interface IShellLinkW
    {
        [PreserveSig] int GetPath([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszFile, int cchMaxPath, nint pfd, uint fFlags);
        [PreserveSig] int GetIDList(out nint ppidl);
        [PreserveSig] int SetIDList(nint pidl);
        [PreserveSig] int GetDescription([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszName, int cchMaxName);
        [PreserveSig] int SetDescription([MarshalAs(UnmanagedType.LPWStr)] string pszName);
        [PreserveSig] int GetWorkingDirectory([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszDir, int cchMaxPath);
        [PreserveSig] int SetWorkingDirectory([MarshalAs(UnmanagedType.LPWStr)] string pszDir);
        [PreserveSig] int GetArguments([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszArgs, int cchMaxPath);
        [PreserveSig] int SetArguments([MarshalAs(UnmanagedType.LPWStr)] string pszArgs);
        [PreserveSig] int GetHotkey(out ushort pwHotkey);
        [PreserveSig] int SetHotkey(ushort wHotkey);
        [PreserveSig] int GetShowCmd(out int piShowCmd);
        [PreserveSig] int SetShowCmd(int iShowCmd);
        [PreserveSig] int GetIconLocation([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszIconPath, int cchIconPath, out int piIcon);
        [PreserveSig] int SetIconLocation([MarshalAs(UnmanagedType.LPWStr)] string pszIconPath, int iIcon);
        [PreserveSig] int SetRelativePath([MarshalAs(UnmanagedType.LPWStr)] string pszPathRel, uint dwReserved);
        [PreserveSig] int Resolve(nint hwnd, uint fFlags);
        [PreserveSig] int SetPath([MarshalAs(UnmanagedType.LPWStr)] string pszFile);
    }
}
