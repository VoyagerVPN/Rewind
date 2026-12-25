using System.Buffers;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace Rewind.Preview;

internal sealed record ApplicationCaptureContext(string Name, string? SessionId = null, DateTime? SessionStartedUtc = null);

internal static partial class CaptureApplication
{
    private const int ErrorInsufficientBuffer = 122;
    private const int MaxProductCacheEntries = 64;

    private static readonly HashSet<string> DesktopExecutables = new(StringComparer.OrdinalIgnoreCase)
    {
        "explorer", "Rewind", "Rewind.Preview", "ShellExperienceHost", "StartMenuExperienceHost"
    };
    private static readonly object ProductCacheLock = new();
    private static readonly Dictionary<string, string?> ProductCache = new(StringComparer.OrdinalIgnoreCase);
    private static readonly Queue<string> ProductCacheOrder = new();

    [LibraryImport("user32.dll", SetLastError = true)]
    private static partial uint GetWindowThreadProcessId(nint window, out uint processId);

    [LibraryImport("kernel32.dll", SetLastError = true)]
    private static partial SafeProcessHandle OpenProcess(uint access, [MarshalAs(UnmanagedType.Bool)] bool inherit, uint processId);

    [LibraryImport("kernel32.dll", StringMarshalling = StringMarshalling.Utf16, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool QueryFullProcessImageNameW(SafeProcessHandle process, uint flags, [Out] char[] name, ref uint size);

    [LibraryImport("user32.dll", StringMarshalling = StringMarshalling.Utf16, SetLastError = true)]
    private static partial int GetClassNameW(nint window, [Out] char[] name, int maximum);

    [LibraryImport("user32.dll", StringMarshalling = StringMarshalling.Utf16, SetLastError = true)]
    private static partial int GetWindowTextW(nint window, [Out] char[] text, int maximum);

    private static bool IsJava(string executable) => executable.Equals("java", StringComparison.OrdinalIgnoreCase) || executable.Equals("javaw", StringComparison.OrdinalIgnoreCase);
    private static bool IsMinecraftWindowClass(string? windowClass) =>
        string.Equals(windowClass, "GLFW30", StringComparison.OrdinalIgnoreCase) ||
        string.Equals(windowClass, "LWJGL", StringComparison.OrdinalIgnoreCase);

    public static string ResolveName(string executable, string? product, string? windowClass = null, string? windowTitle = null)
    {
        // Сохраняем только известное имя игры, без названия мира или сервера из заголовка.
        if (IsJava(executable) && IsMinecraftWindowClass(windowClass) &&
            windowTitle is not null && (windowTitle == "Minecraft" ||
                (windowTitle.StartsWith("Minecraft ", StringComparison.Ordinal) && windowTitle.Length > 10 && char.IsAsciiDigit(windowTitle[10])) ||
                (windowTitle.StartsWith("Minecraft* ", StringComparison.Ordinal) && windowTitle.Length > 11 && char.IsAsciiDigit(windowTitle[11]))))
            return "Minecraft";
        return ReplayFileName.ApplicationFolder(string.IsNullOrWhiteSpace(product) || product.Contains("Unreal Engine", StringComparison.OrdinalIgnoreCase) ? executable : product);
    }

    public static ApplicationCaptureContext Read(nint window)
    {
        if (window == 0 || GetWindowThreadProcessId(window, out uint processId) == 0 || processId == 0)
            return new("Desktop");
        try
        {
            using Process process = Process.GetProcessById((int)processId);
            string executable = process.ProcessName;
            if (DesktopExecutables.Contains(executable) || processId == (uint)Environment.ProcessId) return new("Desktop");
            // Используем имя продукта приложения; заголовок окна часто содержит текущий документ или чат.
            string? product = null;
            try
            {
                // Защищённые игры запрещают перечисление модулей, но разрешают чтение пути образа.
                using SafeProcessHandle handle = OpenProcess(0x1000, false, processId);
                if (!handle.IsInvalid && TryQueryImagePath(handle, out string imagePath))
                    product = GetCachedProductName(imagePath);
            }
            catch (Exception error) when (error is Win32Exception or IOException or UnauthorizedAccessException) { }
            string? windowClass = null, windowTitle = null;
            if (IsJava(executable))
            {
                windowClass = ReadWindowString(window, static (hwnd, buffer, max) => GetClassNameW(hwnd, buffer, max), 256);
                if (IsMinecraftWindowClass(windowClass))
                    windowTitle = ReadWindowString(window, static (hwnd, buffer, max) => GetWindowTextW(hwnd, buffer, max), 256);
            }
            string name = ResolveName(executable, product, windowClass, windowTitle);
            try
            {
                DateTime started = process.StartTime.ToUniversalTime();
                string id = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(executable + ":" + processId + ":" + started.Ticks)));
                return new(name, id, started);
            }
            catch (Exception error) when (error is Win32Exception or InvalidOperationException) { return new(name); }
        }
        catch (Exception error) when (error is ArgumentException or InvalidOperationException or Win32Exception) { return new("Desktop"); }
    }

    private static bool TryQueryImagePath(SafeProcessHandle handle, out string imagePath)
    {
        imagePath = "";
        int capacity = 512;
        while (capacity <= 32768)
        {
            char[] buffer = ArrayPool<char>.Shared.Rent(capacity);
            try
            {
                uint size = (uint)buffer.Length;
                if (QueryFullProcessImageNameW(handle, 0, buffer, ref size))
                {
                    imagePath = new string(buffer, 0, (int)size);
                    return true;
                }
                if (Marshal.GetLastWin32Error() != ErrorInsufficientBuffer) return false;
            }
            finally
            {
                ArrayPool<char>.Shared.Return(buffer);
            }
            capacity *= 2;
        }
        return false;
    }

    private static string ReadWindowString(nint window, Func<nint, char[], int, int> reader, int length)
    {
        char[] buffer = ArrayPool<char>.Shared.Rent(length);
        try
        {
            int written = reader(window, buffer, length);
            return written > 0 ? new string(buffer, 0, Math.Min(written, length)) : "";
        }
        finally
        {
            ArrayPool<char>.Shared.Return(buffer);
        }
    }

    private static string? GetCachedProductName(string imagePath)
    {
        lock (ProductCacheLock)
        {
            if (ProductCache.TryGetValue(imagePath, out string? cached))
                return cached;
        }
        string? product = FileVersionInfo.GetVersionInfo(imagePath).ProductName;
        lock (ProductCacheLock)
        {
            if (!ProductCache.ContainsKey(imagePath))
            {
                while (ProductCache.Count >= MaxProductCacheEntries && ProductCacheOrder.Count > 0)
                    ProductCache.Remove(ProductCacheOrder.Dequeue());
                ProductCache[imagePath] = product;
                ProductCacheOrder.Enqueue(imagePath);
            }
        }
        return product;
    }
}
