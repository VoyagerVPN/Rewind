using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;

namespace Rewind.Preview;

internal enum ClipRecycleResult
{
    Recycled,
    RequiresPermanentDeleteConfirmation
}

internal static class ReplayClipDeletion
{
    private const uint CoInitApartmentThreaded = 0x2;
    private const uint ClsCtxAll = 0x17;
    private const int SOk = 0;
    private const int SFalse = 1;
    private const int RpcEChangedMode = unchecked((int)0x80010106);

    private const uint FofSilent = 0x0004;
    private const uint FofNoConfirmation = 0x0010;
    private const uint FofNoErrorUi = 0x0400;
    private const uint FofNoConnectedElements = 0x2000;
    private const uint FofxRecycleOnDelete = 0x00080000;
    private const uint FofxEarlyFailure = 0x00100000;

    private const int CopyEngineUserCancelled = unchecked((int)0x80270000);
    private const int CopyEngineAccessDeniedDest = unchecked((int)0x80270022);
    private const int CopyEnginePathNotFoundDest = unchecked((int)0x80270024);
    private const int CopyEngineNetDisconnectDest = unchecked((int)0x80270026);
    private const int CopyEngineRecycleUnknownError = unchecked((int)0x80270035);
    private const int CopyEngineRecycleForceNuke = unchecked((int)0x80270036);
    private const int CopyEngineRecycleSizeTooBig = unchecked((int)0x80270037);
    private const int CopyEngineRecyclePathTooLong = unchecked((int)0x80270038);
    private const int CopyEngineRecycleBinNotFound = unchecked((int)0x8027003A);
    private const int HResultErrorCancelled = unchecked((int)0x800704C7);

    private static readonly Guid ClsidFileOperation = new("3ad05575-8857-4850-9277-11b85bdb8e09");
    private static readonly Guid IidIFileOperation = new("947aab5f-0a5c-4c13-b4d6-4bf7836fc9f8");
    private static readonly Guid IidIShellItem = new("43826d1e-e718-42ee-bc55-a1e261c37bfe");

    public static Task<ClipRecycleResult> RecycleAsync(string file)
    {
        var completion = new TaskCompletionSource<ClipRecycleResult>(TaskCreationOptions.RunContinuationsAsynchronously);
        var thread = new Thread(() =>
        {
            try { completion.TrySetResult(RecycleOnSta(file)); }
            catch (Exception error) { completion.TrySetException(error); }
        }) { IsBackground = true, Name = "Rewind clip recycle" };
        thread.SetApartmentState(ApartmentState.STA);
        thread.Start();
        return completion.Task;
    }

    public static Task DeletePermanentlyAsync(string file) => Task.Run(() =>
    {
        string path = ValidateFile(file);
        try { File.Delete(path); }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            throw new IOException(Localization.Text("Message.CouldNotDeleteTheClipTheFileMayBeInUseByAnotherApplication"), error);
        }
        if (File.Exists(path))
            throw new IOException(Localization.Text("Message.CouldNotDeleteTheClipTheFileMayBeInUseByAnotherApplication"));
    });

    private static string ValidateFile(string file)
    {
        string path = Path.GetFullPath(file);
        if (!File.Exists(path) || (File.GetAttributes(path) & (FileAttributes.Directory | FileAttributes.ReparsePoint)) != 0)
            throw new IOException(Localization.Text("Message.TheFileIsNoLongerAvailable"));
        return path;
    }

    private static ClipRecycleResult RecycleOnSta(string file)
    {
        string path = ValidateFile(file);
        int init = CoInitializeEx(0, CoInitApartmentThreaded);
        bool uninitialize = init is SOk or SFalse;
        if (!uninitialize && init != RpcEChangedMode) Marshal.ThrowExceptionForHR(init);

        IFileOperation? operation = null;
        IShellItem? item = null;
        try
        {
            Marshal.ThrowExceptionForHR(CoCreateInstance(in ClsidFileOperation, 0, ClsCtxAll, in IidIFileOperation, out operation));
            if (operation is null) throw new COMException("Could not create IFileOperation.");
            uint flags = FofSilent | FofNoConfirmation | FofNoErrorUi | FofNoConnectedElements | FofxRecycleOnDelete | FofxEarlyFailure;
            Marshal.ThrowExceptionForHR(operation.SetOperationFlags(flags));
            Marshal.ThrowExceptionForHR(SHCreateItemFromParsingName(path, 0, in IidIShellItem, out item));
            if (item is null) throw new IOException(Localization.Text("Message.TheFileIsNoLongerAvailable"));
            Marshal.ThrowExceptionForHR(operation.DeleteItem(item, 0));

            int result = operation.PerformOperations();
            bool aborted = operation.GetAnyOperationsAborted(out bool anyAborted) >= 0 && anyAborted;
            if (result >= 0 && !aborted && !File.Exists(path)) return ClipRecycleResult.Recycled;

            if (File.Exists(path) && (IsRecycleUnavailable(result) || (result >= 0 && aborted)))
                return ClipRecycleResult.RequiresPermanentDeleteConfirmation;

            throw new Win32Exception(result, Localization.Text("Message.CouldNotDeleteTheClipTheFileMayBeInUseByAnotherApplication"));
        }
        finally
        {
            if (item is not null) Marshal.ReleaseComObject(item);
            if (operation is not null) Marshal.ReleaseComObject(operation);
            if (uninitialize) CoUninitialize();
        }
    }

    private static bool IsRecycleUnavailable(int hresult) => hresult is
        CopyEngineRecycleUnknownError or
        CopyEngineRecycleForceNuke or
        CopyEngineRecycleSizeTooBig or
        CopyEngineRecyclePathTooLong or
        CopyEngineRecycleBinNotFound or
        CopyEngineAccessDeniedDest or
        CopyEnginePathNotFoundDest or
        CopyEngineNetDisconnectDest or
        CopyEngineUserCancelled or
        HResultErrorCancelled;

    [DllImport("ole32.dll", PreserveSig = true)]
    private static extern int CoInitializeEx(nint reserved, uint mode);

    [DllImport("ole32.dll")]
    private static extern void CoUninitialize();

    [DllImport("ole32.dll", PreserveSig = true)]
    private static extern int CoCreateInstance(
        in Guid rclsid,
        nint pUnkOuter,
        uint dwClsContext,
        in Guid riid,
        [MarshalAs(UnmanagedType.Interface)] out IFileOperation? ppv);

    [DllImport("shell32.dll", CharSet = CharSet.Unicode, PreserveSig = true)]
    private static extern int SHCreateItemFromParsingName(
        [MarshalAs(UnmanagedType.LPWStr)] string pszPath,
        nint pbc,
        in Guid riid,
        [MarshalAs(UnmanagedType.Interface)] out IShellItem? ppv);

    [ComImport]
    [Guid("43826d1e-e718-42ee-bc55-a1e261c37bfe")]
    [InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IShellItem { }

    [ComImport]
    [Guid("947aab5f-0a5c-4c13-b4d6-4bf7836fc9f8")]
    [InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IFileOperation
    {
        [PreserveSig] int Advise(nint pfops, out uint pdwCookie);
        [PreserveSig] int Unadvise(uint dwCookie);
        [PreserveSig] int SetOperationFlags(uint dwOperationFlags);
        [PreserveSig] int SetProgressMessage([MarshalAs(UnmanagedType.LPWStr)] string pszMessage);
        [PreserveSig] int SetProgressDialog(nint popd);
        [PreserveSig] int SetProperties(nint pproparray);
        [PreserveSig] int SetOwnerWindow(nint hwndOwner);
        [PreserveSig] int ApplyPropertiesToItem(IShellItem psiItem);
        [PreserveSig] int ApplyPropertiesToItems([MarshalAs(UnmanagedType.IUnknown)] object punkItems);
        [PreserveSig] int RenameItem(IShellItem psiItem, [MarshalAs(UnmanagedType.LPWStr)] string pszNewName, nint pfopsItem);
        [PreserveSig] int RenameItems([MarshalAs(UnmanagedType.IUnknown)] object punkItems, [MarshalAs(UnmanagedType.LPWStr)] string pszNewName);
        [PreserveSig] int MoveItem(IShellItem psiItem, IShellItem psiDestinationFolder, [MarshalAs(UnmanagedType.LPWStr)] string? pszNewName, nint pfopsItem);
        [PreserveSig] int MoveItems([MarshalAs(UnmanagedType.IUnknown)] object punkItems, IShellItem psiDestinationFolder);
        [PreserveSig] int CopyItem(IShellItem psiItem, IShellItem psiDestinationFolder, [MarshalAs(UnmanagedType.LPWStr)] string? pszCopyName, nint pfopsItem);
        [PreserveSig] int CopyItems([MarshalAs(UnmanagedType.IUnknown)] object punkItems, IShellItem psiDestinationFolder);
        [PreserveSig] int DeleteItem(IShellItem psiItem, nint pfopsItem);
        [PreserveSig] int DeleteItems([MarshalAs(UnmanagedType.IUnknown)] object punkItems);
        [PreserveSig] int NewItem(IShellItem psiDestinationFolder, uint dwFileAttributes, [MarshalAs(UnmanagedType.LPWStr)] string pszName, [MarshalAs(UnmanagedType.LPWStr)] string? pszTemplateName, nint pfopsItem);
        [PreserveSig] int PerformOperations();
        [PreserveSig] int GetAnyOperationsAborted([MarshalAs(UnmanagedType.Bool)] out bool pfAnyOperationsAborted);
    }
}

public sealed class ClipDeletedEventArgs(string file) : EventArgs { public string File { get; } = file; }
