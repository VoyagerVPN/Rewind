using System.IO;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace Rewind.Preview;

internal static class StorageBranding
{
    private const uint CoInitApartmentThreaded = 0x2;
    private const int SOk = 0;
    private const int SFalse = 1;
    private const int RpcEChangedMode = unchecked((int)0x80010106);

    private static readonly object ShortcutCacheGate = new();
    private static Dictionary<string, string>? _defaultShortcutIndex;

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct ShellFileInfo
    {
        public nint Icon;
        public int IconIndex;
        public uint Attributes;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string DisplayName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 80)] public string TypeName;
    }
    [DllImport("ole32.dll")] private static extern int CoInitializeEx(nint reserved, uint mode);
    [DllImport("ole32.dll")] private static extern void CoUninitialize();
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    private static extern nint SHGetFileInfo(string path, uint attributes, out ShellFileInfo info, uint size, uint flags);
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    private static extern uint ExtractIconEx(string path, int index, out nint large, nint small, uint count);
    [DllImport("user32.dll")] private static extern bool DestroyIcon(nint icon);

    public static string? FindExactShortcut(string name, IEnumerable<string> shortcuts) =>
        shortcuts.FirstOrDefault(path => string.Equals(Path.GetFileNameWithoutExtension(path), name, StringComparison.OrdinalIgnoreCase));

    private static Dictionary<string, string> BuildShortcutIndex(IEnumerable<string> folders)
    {
        var index = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (string folder in folders.Distinct(StringComparer.OrdinalIgnoreCase))
        {
            if (string.IsNullOrWhiteSpace(folder) || !Directory.Exists(folder)) continue;
            try
            {
                foreach (string path in Directory.EnumerateFiles(folder, "*", new EnumerationOptions { RecurseSubdirectories = true, IgnoreInaccessible = true }))
                {
                    string extension = Path.GetExtension(path);
                    if (!extension.Equals(".lnk", StringComparison.OrdinalIgnoreCase) &&
                        !extension.Equals(".url", StringComparison.OrdinalIgnoreCase)) continue;
                    string key = Path.GetFileNameWithoutExtension(path);
                    if (!string.IsNullOrEmpty(key)) index.TryAdd(key, path);
                }
            }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
        }
        return index;
    }

    private static Dictionary<string, string> GetDefaultShortcutIndex()
    {
        lock (ShortcutCacheGate)
        {
            if (_defaultShortcutIndex is not null) return _defaultShortcutIndex;
        }
        Dictionary<string, string> built = BuildShortcutIndex([
            Environment.GetFolderPath(Environment.SpecialFolder.Programs),
            Environment.GetFolderPath(Environment.SpecialFolder.CommonPrograms),
            Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory),
            Environment.GetFolderPath(Environment.SpecialFolder.CommonDesktopDirectory)
        ]);
        lock (ShortcutCacheGate) return _defaultShortcutIndex ??= built;
    }

    public static Dictionary<string, (BitmapSource Icon, Color Color)> Load(IEnumerable<string> names, IEnumerable<string>? folders = null)
    {
        Dictionary<string, string> shortcuts = folders is null ? GetDefaultShortcutIndex() : BuildShortcutIndex(folders);
        var matched = new List<(string Name, string Path)>();
        foreach (string name in names.Distinct(StringComparer.OrdinalIgnoreCase))
            if (shortcuts.TryGetValue(name, out string? path)) matched.Add((name, path));
        if (matched.Count == 0) return new(StringComparer.OrdinalIgnoreCase);

        Dictionary<string, (BitmapSource Icon, Color Color)>? result = null;
        Exception? failure = null;
        var thread = new Thread(() =>
        {
            try { result = LoadIconsOnSta(matched); }
            catch (Exception error) { failure = error; }
        }) { IsBackground = true, Name = "Rewind storage icon loader" };
        thread.SetApartmentState(ApartmentState.STA);
        thread.Start();
        thread.Join();
        if (failure is not null) System.Runtime.ExceptionServices.ExceptionDispatchInfo.Capture(failure).Throw();
        return result ?? new(StringComparer.OrdinalIgnoreCase);
    }

    private static Dictionary<string, (BitmapSource Icon, Color Color)> LoadIconsOnSta(List<(string Name, string Path)> matched)
    {
        int hr = CoInitializeEx(0, CoInitApartmentThreaded);
        bool shouldUninitialize = hr is SOk or SFalse;
        if (!shouldUninitialize && hr != RpcEChangedMode) Marshal.ThrowExceptionForHR(hr);
        try
        {
            var result = new Dictionary<string, (BitmapSource, Color)>(StringComparer.OrdinalIgnoreCase);
            foreach ((string name, string path) in matched)
            {
                nint handle = 0;
                if (Path.GetExtension(path).Equals(".url", StringComparison.OrdinalIgnoreCase))
                {
                    string? iconFile = null; int iconIndex = 0;
                    try
                    {
                        foreach (string line in File.ReadLines(path))
                        {
                            int separator = line.IndexOf('='); if (separator < 0) continue;
                            string key = line[..separator].Trim(), value = line[(separator + 1)..].Trim();
                            if (key.Equals("IconFile", StringComparison.OrdinalIgnoreCase)) iconFile = Environment.ExpandEnvironmentVariables(value.Trim('"'));
                            else if (key.Equals("IconIndex", StringComparison.OrdinalIgnoreCase) && int.TryParse(value, out int parsedIconIndex)) iconIndex = parsedIconIndex;
                        }
                        if (string.IsNullOrWhiteSpace(iconFile) || !File.Exists(iconFile) || ExtractIconEx(iconFile, iconIndex, out handle, 0, 1) == 0) continue;
                    }
                    catch (Exception error) when (error is IOException or UnauthorizedAccessException or ArgumentException) { continue; }
                }
                else
                {
                    if (SHGetFileInfo(path, 0, out ShellFileInfo info, (uint)Marshal.SizeOf<ShellFileInfo>(), 0x100) == 0) continue;
                    handle = info.Icon;
                }
                if (handle == 0) continue;
                try
                {
                    BitmapSource icon = Imaging.CreateBitmapSourceFromHIcon(handle, Int32Rect.Empty, BitmapSizeOptions.FromWidthAndHeight(48, 48));
                    icon.Freeze(); result[name] = (icon, DominantColor(icon));
                }
                finally { _ = DestroyIcon(handle); }
            }
            return result;
        }
        finally
        {
            if (shouldUninitialize) CoUninitialize();
        }
    }

    public static Color DominantColor(BitmapSource source)
    {
        var bitmap = new FormatConvertedBitmap(source, PixelFormats.Bgra32, null, 0);
        byte[] pixels = new byte[bitmap.PixelWidth * bitmap.PixelHeight * 4];
        bitmap.CopyPixels(pixels, bitmap.PixelWidth * 4, 0);
        long red = 0, green = 0, blue = 0, weight = 0;
        for (int index = 0; index < pixels.Length; index += 4)
        {
            int alpha = pixels[index + 3];
            red += pixels[index + 2] * alpha; green += pixels[index + 1] * alpha; blue += pixels[index] * alpha; weight += alpha;
        }
        return weight == 0 ? Color.FromRgb(139, 165, 181) : Color.FromRgb((byte)(red / weight), (byte)(green / weight), (byte)(blue / weight));
    }
}
