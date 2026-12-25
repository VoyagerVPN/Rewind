using NAudio.CoreAudioApi;
using NAudio.CoreAudioApi.Interfaces;
using Microsoft.Win32.SafeHandles;
using System.ComponentModel;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Rewind.Preview;

public sealed record AudioDeviceChoice(string? Id, string Name)
{
    public override string ToString() => Name;
}

internal static class AudioDeviceCatalog
{
    private const uint ProcessQueryLimitedInformation = 0x1000;

    public static AudioDeviceChoice[] Microphones()
    {
        using var enumerator = new MMDeviceEnumerator();
        using var devices = enumerator.EnumerateAudioEndPoints(DataFlow.Capture, DeviceState.Active);
        var result = new List<AudioDeviceChoice> { new(null, Localization.Text("Message.WindowsDefaultAutomatic")) };
        foreach (MMDevice device in devices) using (device) result.Add(new(device.ID, device.FriendlyName));
        try { result[0] = new(null, Localization.Text("Message.WindowsDefault") + ResolveMicrophone(enumerator, null).Name); }
        catch (Exception error) when (error is COMException or InvalidOperationException or UnauthorizedAccessException or Win32Exception)
        {
            result[0] = new(null, Localization.Text("Message.WindowsDefaultDeviceUnavailable"));
        }
        return result.ToArray();
    }

    public static string DefaultOutput()
    {
        using var enumerator = new MMDeviceEnumerator();
        using MMDevice device = enumerator.GetDefaultAudioEndpoint(DataFlow.Render, Role.Multimedia);
        return device.FriendlyName;
    }

    public static (string Id, string Name) ResolveMicrophone(string? id)
    {
        using var enumerator = new MMDeviceEnumerator();
        return ResolveMicrophone(enumerator, id);
    }

    private static (string Id, string Name) ResolveMicrophone(MMDeviceEnumerator enumerator, string? id)
    {
        using MMDevice device = id is null
            ? enumerator.GetDefaultAudioEndpoint(DataFlow.Capture, Role.Multimedia) : enumerator.GetDevice(id);
        if (device.State != DeviceState.Active) throw new InvalidOperationException(Localization.Text("Message.TheSelectedMicrophoneIsDisconnected"));
        return (device.ID, device.FriendlyName);
    }

    public static uint? DiscordProcess()
    {
        // Голос Discord может работать в дочернем Electron-процессе: выбираем корень дерева.
        using SafeFileHandle snapshot = CreateToolhelp32Snapshot(2, 0);
        if (snapshot.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error());
        var entry = new ProcessEntry { Size = (uint)Unsafe.SizeOf<ProcessEntry>() };
        var matches = new Dictionary<uint, uint>();
        if (Process32FirstW(snapshot, ref entry))
        {
            do
            {
                ReadOnlySpan<ushort> raw = entry.ExeFile;
                ReadOnlySpan<char> chars = MemoryMarshal.Cast<ushort, char>(raw);
                int terminator = chars.IndexOf('\0');
                ReadOnlySpan<char> exe = terminator >= 0 ? chars[..terminator] : chars;
                if (exe.Equals("Discord.exe", StringComparison.OrdinalIgnoreCase) ||
                    exe.Equals("DiscordPTB.exe", StringComparison.OrdinalIgnoreCase) ||
                    exe.Equals("DiscordCanary.exe", StringComparison.OrdinalIgnoreCase))
                    matches[entry.ProcessId] = entry.ParentProcessId;
            } while (Process32NextW(snapshot, ref entry));
        }
        if (matches.Count == 0) return null;

        // Время запуска защищает граф от ложных связей при повторном использовании PID родителем.
        var startTimes = new Dictionary<uint, long>(matches.Count);
        foreach (uint pid in matches.Keys)
        {
            if (TryGetProcessStartTicks(pid, out long started))
                startTimes[pid] = started;
        }

        var validParent = new Dictionary<uint, uint>(matches.Count);
        foreach ((uint pid, uint parentPid) in matches)
        {
            if (parentPid == pid || !matches.ContainsKey(parentPid)) continue;
            if (startTimes.TryGetValue(pid, out long childStart) &&
                startTimes.TryGetValue(parentPid, out long parentStart) &&
                parentStart > childStart)
                continue;
            validParent[pid] = parentPid;
        }

        var trees = new Dictionary<uint, HashSet<uint>>();
        var resolvedRoot = new Dictionary<uint, uint>(matches.Count);
        foreach (uint pid in matches.Keys)
        {
            uint root = ResolveRoot(pid, validParent, startTimes, resolvedRoot);
            if (!trees.TryGetValue(root, out HashSet<uint>? members))
            {
                members = [];
                trees[root] = members;
            }
            members.Add(pid);
        }

        if (trees.Count == 1)
        {
            foreach (uint root in trees.Keys) return root;
        }

        // Если найдено несколько деревьев Discord (например, Discord + PTB или «зависший» процесс),
        // пытаемся однозначно выбрать экземпляр с активной WASAPI-аудиосессией.
        if (TryCollectRenderAudioSessionPids(out HashSet<uint> activePids, out HashSet<uint> allSessionPids))
        {
            uint[] activeRoots = trees.Where(pair => pair.Value.Overlaps(activePids)).Select(pair => pair.Key).ToArray();
            if (activeRoots.Length == 1) return activeRoots[0];
            if (activeRoots.Length == 0)
            {
                uint[] sessionRoots = trees.Where(pair => pair.Value.Overlaps(allSessionPids)).Select(pair => pair.Key).ToArray();
                if (sessionRoots.Length == 1) return sessionRoots[0];
            }
        }

        throw new InvalidOperationException(Localization.Text("Message.MultipleDiscordInstancesAreRunningLeaveOneRunningToSeparateItsAud"));
    }

    private static uint ResolveRoot(uint startPid, Dictionary<uint, uint> validParent, Dictionary<uint, long> startTimes, Dictionary<uint, uint> cache)
    {
        if (cache.TryGetValue(startPid, out uint cached)) return cached;
        var path = new List<uint>();
        var visited = new Dictionary<uint, int>();
        uint current = startPid;
        uint root;
        while (true)
        {
            if (cache.TryGetValue(current, out uint existing)) { root = existing; break; }
            if (visited.TryGetValue(current, out int cycleStart))
            {
                // Разрываем возможный цикл детерминированно: берём самый старый процесс в цикле.
                root = current;
                long oldestStart = startTimes.GetValueOrDefault(root, long.MaxValue);
                for (int index = cycleStart; index < path.Count; index++)
                {
                    uint candidate = path[index];
                    long candidateStart = startTimes.GetValueOrDefault(candidate, long.MaxValue);
                    if (candidateStart < oldestStart || (candidateStart == oldestStart && candidate < root))
                    {
                        root = candidate;
                        oldestStart = candidateStart;
                    }
                }
                break;
            }
            visited[current] = path.Count;
            path.Add(current);
            if (!validParent.TryGetValue(current, out uint parent))
            {
                root = current;
                break;
            }
            current = parent;
        }
        foreach (uint pid in path) cache[pid] = root;
        return root;
    }

    private static bool TryGetProcessStartTicks(uint processId, out long creationTime)
    {
        creationTime = 0;
        using SafeProcessHandle handle = OpenProcess(ProcessQueryLimitedInformation, false, processId);
        if (handle.IsInvalid) return false;
        return GetProcessTimes(handle, out creationTime, out _, out _, out _);
    }

    private static bool TryCollectRenderAudioSessionPids(out HashSet<uint> activePids, out HashSet<uint> allSessionPids)
    {
        activePids = [];
        allSessionPids = [];
        try
        {
            using var enumerator = new MMDeviceEnumerator();
            using MMDeviceCollection endpoints = enumerator.EnumerateAudioEndPoints(DataFlow.Render, DeviceState.Active);
            foreach (MMDevice endpoint in endpoints)
            {
                using (endpoint)
                {
                    try
                    {
                        SessionCollection sessions = endpoint.AudioSessionManager.Sessions;
                        for (int index = 0; index < sessions.Count; index++)
                        {
                            using AudioSessionControl session = sessions[index];
                            uint sessionPid = session.GetProcessID;
                            if (sessionPid == 0) continue;
                            AudioSessionState state = session.State;
                            if (state == AudioSessionState.AudioSessionStateActive)
                            {
                                activePids.Add(sessionPid);
                                allSessionPids.Add(sessionPid);
                            }
                            else if (state == AudioSessionState.AudioSessionStateInactive)
                            {
                                allSessionPids.Add(sessionPid);
                            }
                        }
                    }
                    catch (Exception error) when (error is COMException or InvalidOperationException or UnauthorizedAccessException)
                    {
                    }
                }
            }
            return true;
        }
        catch (Exception error) when (error is COMException or InvalidOperationException or UnauthorizedAccessException)
        {
            return false;
        }
    }

    [InlineArray(260)]
    private struct ExeNameBuffer
    {
        private ushort _first;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ProcessEntry
    {
        public uint Size, Usage, ProcessId;
        public nuint DefaultHeapId;
        public uint ModuleId, Threads, ParentProcessId;
        public int Priority;
        public uint Flags;
        public ExeNameBuffer ExeFile;
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern SafeFileHandle CreateToolhelp32Snapshot(uint flags, uint processId);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)] private static extern bool Process32FirstW(SafeFileHandle snapshot, ref ProcessEntry entry);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)] private static extern bool Process32NextW(SafeFileHandle snapshot, ref ProcessEntry entry);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern SafeProcessHandle OpenProcess(uint access, [MarshalAs(UnmanagedType.Bool)] bool inherit, uint processId);
    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)] private static extern bool GetProcessTimes(SafeProcessHandle process, out long creation, out long exit, out long kernel, out long user);
}
