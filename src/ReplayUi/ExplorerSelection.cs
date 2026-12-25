using System.IO;
using System.Runtime.InteropServices;

namespace Rewind.Preview;

internal static class ExplorerSelection
{
    private const uint CoInitApartmentThreaded = 0x2;
    private const int SOk = 0;
    private const int SFalse = 1;
    private const int RpcEChangedMode = unchecked((int)0x80010106);

    public static void SelectFile(string file)
    {
        Task operation = SelectFileAsync(file);
        _ = operation.ContinueWith(static completed => { _ = completed.Exception; },
            CancellationToken.None, TaskContinuationOptions.OnlyOnFaulted | TaskContinuationOptions.ExecuteSynchronously,
            TaskScheduler.Default);
    }

    public static Task SelectFileAsync(string file)
    {
        string fullPath = Path.GetFullPath(file);
        if (!File.Exists(fullPath)) throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), fullPath);
        var completion = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var thread = new Thread(() =>
        {
            try
            {
                SelectFileOnSta(fullPath);
                completion.TrySetResult();
            }
            catch (Exception error) { completion.TrySetException(error); }
        }) { IsBackground = true, Name = "Rewind Explorer selection" };
        thread.SetApartmentState(ApartmentState.STA);
        thread.Start();
        return completion.Task;
    }

    private static void SelectFileOnSta(string fullPath)
    {
        int hr = CoInitializeEx(0, CoInitApartmentThreaded);
        bool shouldUninitialize = hr is SOk or SFalse;
        if (!shouldUninitialize && hr != RpcEChangedMode) Marshal.ThrowExceptionForHR(hr);
        nint item = 0;
        try
        {
            Marshal.ThrowExceptionForHR(SHParseDisplayName(fullPath, 0, out item, 0, out _));
            Marshal.ThrowExceptionForHR(SHOpenFolderAndSelectItems(item, 0, 0, 0));
        }
        finally
        {
            if (item != 0) Marshal.FreeCoTaskMem(item);
            if (shouldUninitialize) CoUninitialize();
        }
    }

    [DllImport("ole32.dll")] private static extern int CoInitializeEx(nint reserved, uint mode);
    [DllImport("ole32.dll")] private static extern void CoUninitialize();
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)] private static extern int SHParseDisplayName(string name, nint context, out nint item, uint attributes, out uint resultAttributes);
    [DllImport("shell32.dll")] private static extern int SHOpenFolderAndSelectItems(nint item, uint count, nint children, uint flags);
}
