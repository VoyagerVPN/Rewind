using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace Rewind.Preview;

internal sealed class TrayIndicator : IDisposable
{
    public const int CallbackMessage = 0x8001;
    private readonly record struct IconKey(bool HasColor, Color Color);

    private readonly object _gate = new();
    private readonly Dictionary<IconKey, nint> _iconCache = [];
    private readonly byte[] _logoPixels = new byte[32 * 32 * 4];
    private NotificationData _data;
    private Color? _color;
    private string _tip = "Rewind";
    private bool _added;
    private bool _disposed;

    public TrayIndicator(nint window)
    {
        _data = new NotificationData
        {
            Size = Marshal.SizeOf<NotificationData>(),
            Window = window,
            Id = 42,
            Flags = 1 | 2 | 4,
            Callback = CallbackMessage,
            Tip = "Rewind",
            Info = "",
            InfoTitle = ""
        };
        var logo = new BitmapImage();
        logo.BeginInit();
        logo.UriSource = new Uri("pack://application:,,,/Rewind;component/Assets/Rewind.png", UriKind.Absolute);
        logo.DecodePixelWidth = 32;
        logo.CacheOption = BitmapCacheOption.OnLoad;
        logo.EndInit();
        new FormatConvertedBitmap(logo, PixelFormats.Bgra32, null, 0).CopyPixels(_logoPixels, 32 * 4, 0);
        SetStatus(Color.FromRgb(196, 123, 116), Localization.Text("Message.RewindStopped"));
    }

    public void SetStatus(Color? color, string tip)
    {
        string normalizedTip = tip.Length > 127 ? tip[..127] : tip;
        lock (_gate)
        {
            if (_disposed) return;
            if (_added && _color == color && _tip == normalizedTip) return;
            nint icon = GetOrCreateIcon(color);
            NotificationData updated = _data;
            updated.Icon = icon;
            updated.Tip = normalizedTip;
            if (!ShellNotifyIcon(_added ? 1u : 0u, ref updated))
            {
                // Если explorer.exe перезапускался, NIM_MODIFY не сработает — пробуем добавить заново.
                if (!_added || !ShellNotifyIcon(0u, ref updated))
                    throw new Win32Exception(Localization.Text("Message.CouldNotAddTheRewindIconToTheNotificationArea"));
            }
            _data = updated;
            _added = true;
            _color = color;
            _tip = normalizedTip;
        }
    }

    public void Restore()
    {
        lock (_gate)
        {
            if (_disposed) return;
            _added = false;
            nint icon = GetOrCreateIcon(_color);
            NotificationData updated = _data;
            updated.Icon = icon;
            updated.Tip = _tip;
            if (!ShellNotifyIcon(0u, ref updated))
                throw new Win32Exception(Localization.Text("Message.CouldNotAddTheRewindIconToTheNotificationArea"));
            _data = updated;
            _added = true;
        }
    }

    private nint GetOrCreateIcon(Color? color)
    {
        IconKey key = color is Color value ? new(true, value) : default;
        if (_iconCache.TryGetValue(key, out nint cached) && cached != 0) return cached;

        byte[] mask = new byte[128];
        Array.Fill(mask, (byte)255);
        byte[] pixels = (byte[])_logoPixels.Clone();
        for (int y = 0; y < 32; y++)
            for (int x = 0; x < 32; x++)
            {
                int offset = (y * 32 + x) * 4;
                if (color is Color dot && (x - 26) * (x - 26) + (y - 26) * (y - 26) <= 5 * 5)
                {
                    pixels[offset] = dot.B;
                    pixels[offset + 1] = dot.G;
                    pixels[offset + 2] = dot.R;
                    pixels[offset + 3] = 255;
                }
                if (pixels[offset + 3] != 0) mask[y * 4 + x / 8] &= (byte)~(0x80 >> (x % 8));
            }
        nint icon = CreateIcon(0, 32, 32, 1, 32, mask, pixels);
        if (icon == 0) throw new Win32Exception(Marshal.GetLastWin32Error());
        _iconCache[key] = icon;
        return icon;
    }

    public void Dispose()
    {
        lock (_gate)
        {
            if (_disposed) return;
            _disposed = true;
            if (_added)
            {
                NotificationData current = _data;
                ShellNotifyIcon(2, ref current);
                _added = false;
            }
            foreach (nint icon in _iconCache.Values)
                if (icon != 0) DestroyIcon(icon);
            _iconCache.Clear();
            _data.Icon = 0;
        }
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct NotificationData
    {
        public int Size;
        public nint Window;
        public uint Id, Flags;
        public int Callback;
        public nint Icon;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string Tip;
        public uint State, StateMask;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Info;
        public uint Timeout;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)] public string InfoTitle;
        public uint InfoFlags;
        public Guid Item;
        public nint BalloonIcon;
    }

    [DllImport("shell32.dll", EntryPoint = "Shell_NotifyIconW", CharSet = CharSet.Unicode)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool ShellNotifyIcon(uint operation, ref NotificationData data);
    [DllImport("user32.dll", SetLastError = true)]
    private static extern nint CreateIcon(nint instance, int width, int height, byte planes, byte bitsPerPixel, byte[] mask, byte[] pixels);
    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DestroyIcon(nint icon);
}
