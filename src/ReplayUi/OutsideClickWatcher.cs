using System.Runtime.InteropServices;
using System.Windows.Threading;

namespace Rewind.Preview;

internal sealed class OutsideClickWatcher : IDisposable
{
    private readonly LowLevelHookLoop _loop;
    private int _disposed;

    public OutsideClickWatcher(nint panel, Dispatcher dispatcher, Action outside)
    {
        _loop = new LowLevelHookLoop(14, "Rewind mouse hook", (code, message, data) =>
        {
            try
            {
                if (code >= 0 && Volatile.Read(ref _disposed) == 0 &&
                    (long)message is 0x0201 or 0x0204 or 0x0207 or 0x020B)
                {
                    Native.Point point = new() { X = Marshal.ReadInt32(data), Y = Marshal.ReadInt32(data, sizeof(int)) };
                    // Никогда не вызываем WindowFromPoint внутри WH_MOUSE_LL: проверяем принадлежность на UI-потоке.
                    _ = dispatcher.BeginInvoke(DispatcherPriority.Input, () =>
                    {
                        if (Volatile.Read(ref _disposed) != 0) return;
                        if (!IsOwnedByPanel(panel, point)) outside();
                    });
                }
            }
            catch
            {
                // Никогда не пробрасываем управляемое исключение через user32.dll.
            }
            // Наблюдаем клик, не блокируя его доставку другому приложению.
            return LowLevelHookLoop.CallNext(code, message, data);
        });
    }

    private static bool IsOwnedByPanel(nint panel, Native.Point point)
    {
        if (panel == 0 || !Native.IsWindow(panel)) return true;
        nint window = Native.WindowFromPoint(point);
        if (window == 0) return false;
        nint hit = Native.GetAncestor(window, 2);
        // Выпадающие меню и файловый диалог принадлежат панели, даже когда выходят за её края.
        for (int depth = 0; hit != 0 && depth < 16; depth++, hit = Native.GetWindow(hit, 4))
            if (hit == panel) return true;
        return false;
    }

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        _loop.Dispose();
    }
}
