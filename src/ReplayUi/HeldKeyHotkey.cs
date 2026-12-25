using System.ComponentModel;
using System.Runtime.ExceptionServices;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace Rewind.Preview;

internal sealed class HeldKeyHotkey : IDisposable
{
    private readonly LowLevelKeyboardHook _hook;
    public bool IsDisposed => _hook.IsDisposed;

    public HeldKeyHotkey(HotkeyChord chord, Action pressed)
    {
        chord.Validate();
        if (chord.HeldKey is not uint held) throw new ArgumentException(Localization.Text("Message.AHeldKeyIsRequired"), nameof(chord));
        var tracker = new HeldKeyPressTracker(chord, LowLevelKeyboardHook.Down(chord.Key));
        _hook = new LowLevelKeyboardHook((key, down) =>
        {
            if (key == chord.Key)
            {
                uint modifiers = (LowLevelKeyboardHook.Down(0x11) ? 2u : 0) | (LowLevelKeyboardHook.Down(0x12) ? 1u : 0) |
                    (LowLevelKeyboardHook.Down(0x10) ? 4u : 0);
                if (tracker.Update(key, down, modifiers, LowLevelKeyboardHook.Down(held),
                    LowLevelKeyboardHook.Down(0x5b) || LowLevelKeyboardHook.Down(0x5c))) pressed();
            }
            // Буква и F-клавиша продолжают поступать в активное приложение.
            return false;
        });
    }

    public void Dispose() => _hook.Dispose();
}

internal sealed partial class LowLevelKeyboardHook : IDisposable
{
    private readonly LowLevelHookLoop _loop;
    private int _disposed;
    public bool IsDisposed => Volatile.Read(ref _disposed) != 0 || _loop.IsDisposed;

    public LowLevelKeyboardHook(Func<uint, bool, bool> handle)
    {
        _loop = new LowLevelHookLoop(13, "Rewind keyboard hook", (code, message, data) =>
        {
            try
            {
                if (code >= 0 && Volatile.Read(ref _disposed) == 0 &&
                    (long)message is 0x0100 or 0x0101 or 0x0104 or 0x0105 &&
                    handle((uint)Marshal.ReadInt32(data), (long)message is 0x0100 or 0x0104))
                    return 1;
            }
            catch
            {
                // Никогда не пробрасываем управляемое исключение через user32.dll.
            }
            return LowLevelHookLoop.CallNext(code, message, data);
        });
    }

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        _loop.Dispose();
    }

    public static bool Down(uint key) => (GetAsyncKeyState((int)key) & 0x8000) != 0;

    [LibraryImport("user32.dll")]
    private static partial short GetAsyncKeyState(int key);
}

internal sealed class SafeHookHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    private LowLevelHookLoop.HookCallback? _callback;

    public SafeHookHandle() : base(ownsHandle: true) { }

    internal void KeepAlive(LowLevelHookLoop.HookCallback callback) => _callback = callback;

    protected override bool ReleaseHandle()
    {
        bool released = LowLevelHookLoop.UnhookWindowsHookEx(handle);
        _callback = null;
        return released;
    }
}

internal sealed partial class LowLevelHookLoop : IDisposable
{
    [UnmanagedFunctionPointer(CallingConvention.Winapi)]
    internal delegate nint HookCallback(int code, nint message, nint data);

    private readonly HookCallback _callback;
    private readonly Thread _thread;
    private SafeHookHandle? _hook;
    private uint _threadId;
    private int _disposed;

    public bool IsDisposed => Volatile.Read(ref _disposed) != 0 || Volatile.Read(ref _hook) is not { IsInvalid: false, IsClosed: false };

    public LowLevelHookLoop(int hookType, string threadName, HookCallback callback)
    {
        _callback = callback;
        using var ready = new ManualResetEventSlim(false);
        Exception? startupError = null;
        _thread = new Thread(() =>
        {
            bool signaled = false;
            SafeHookHandle? hook = null;
            Volatile.Write(ref _threadId, GetCurrentThreadId());
            // Создаём очередь сообщений Win32 до сигнала готовности, чтобы PostThreadMessageW(WM_QUIT) всегда работал.
            PeekMessageW(out _, 0, 0, 0, 0);
            try
            {
                if (Volatile.Read(ref _disposed) != 0) return;
                nint callbackPointer = Marshal.GetFunctionPointerForDelegate(_callback);
                hook = SetWindowsHookExW(hookType, callbackPointer, GetModuleHandleW(null), 0);
                if (hook.IsInvalid)
                {
                    startupError = new Win32Exception(Marshal.GetLastWin32Error());
                    hook.Dispose();
                    hook = null;
                    return;
                }
                hook.KeepAlive(_callback);
                Volatile.Write(ref _hook, hook);
                hook = null;
                signaled = true;
                ready.Set();
                while (Volatile.Read(ref _disposed) == 0 && GetMessageW(out NativeMessage message, 0, 0, 0) > 0)
                {
                    TranslateMessage(ref message);
                    DispatchMessageW(ref message);
                }
            }
            catch (Exception error)
            {
                startupError ??= error;
            }
            finally
            {
                // При штатном Dispose снятие хука выполняется на том же выделенном STA-потоке цикла сообщений.
                SafeHookHandle? installed = Interlocked.Exchange(ref _hook, null) ?? hook;
                installed?.Dispose();
                GC.KeepAlive(_callback);
                if (!signaled) ready.Set();
            }
        })
        {
            IsBackground = true,
            Name = threadName,
            Priority = ThreadPriority.AboveNormal
        };
        _thread.SetApartmentState(ApartmentState.STA);
        _thread.Start();
        ready.Wait();
        if (startupError is not null)
        {
            Volatile.Write(ref _disposed, 1);
            if (_thread != Thread.CurrentThread) _thread.Join(TimeSpan.FromMilliseconds(500));
            Interlocked.Exchange(ref _hook, null)?.Dispose();
            ExceptionDispatchInfo.Capture(startupError).Throw();
        }
    }

    public static nint CallNext(int code, nint message, nint data) => CallNextHookEx(0, code, message, data);

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        uint tid = Volatile.Read(ref _threadId);
        if (tid != 0) PostThreadMessageW(tid, 0x0012, 0, 0);
        if (_thread != Thread.CurrentThread) _thread.Join(TimeSpan.FromSeconds(1));
        Interlocked.Exchange(ref _hook, null)?.Dispose();
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeMessage
    {
        public nint Window;
        public uint Id;
        public nint WParam, LParam;
        public uint Time;
        public int X, Y;
        public uint Private;
    }

    [LibraryImport("user32.dll", EntryPoint = "SetWindowsHookExW", SetLastError = true)]
    private static partial SafeHookHandle SetWindowsHookExW(int type, nint callback, nint module, uint thread);
    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    internal static partial bool UnhookWindowsHookEx(nint hook);
    [LibraryImport("user32.dll")]
    private static partial nint CallNextHookEx(nint hook, int code, nint message, nint data);
    [LibraryImport("user32.dll", EntryPoint = "PeekMessageW")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool PeekMessageW(out NativeMessage message, nint window, uint min, uint max, uint remove);
    [LibraryImport("user32.dll", EntryPoint = "GetMessageW", SetLastError = true)]
    private static partial int GetMessageW(out NativeMessage message, nint window, uint min, uint max);
    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool TranslateMessage(ref NativeMessage message);
    [LibraryImport("user32.dll", EntryPoint = "DispatchMessageW")]
    private static partial nint DispatchMessageW(ref NativeMessage message);
    [LibraryImport("user32.dll", EntryPoint = "PostThreadMessageW", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool PostThreadMessageW(uint threadId, uint message, nint wParam, nint lParam);
    [LibraryImport("kernel32.dll")]
    private static partial uint GetCurrentThreadId();
    [LibraryImport("kernel32.dll", EntryPoint = "GetModuleHandleW", StringMarshalling = StringMarshalling.Utf16)]
    private static partial nint GetModuleHandleW(string? name);
}
