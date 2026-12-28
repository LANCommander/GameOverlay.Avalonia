using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;

namespace GameOverlay.Avalonia;

/// <summary>
/// Linux <see cref="IProcessInjector"/>: the payload is preloaded into the game
/// at start (<c>LD_PRELOAD</c> for GL, a Vulkan layer for Vulkan / DXVK / VKD3D),
/// either by <see cref="Launch"/> or by a caller that starts the game itself with
/// an environment prepared by <see cref="ConfigureEnvironment"/>.
/// </summary>
/// <remarks>
/// There is no remote-thread injection and nothing to suspend: the dynamic
/// loader binds the payload's exported <c>glXSwapBuffers</c> ahead of libGL's
/// before the game runs a line, so the overlay is in place from the first frame.
/// <see cref="Open"/> attaches to a process that was started that way (for
/// example a Wine game several processes below a Proton launcher); a process
/// started without the payload cannot be attached to (that would need
/// <c>ptrace</c>).
/// </remarks>
internal sealed class LinuxProcessInjector : IProcessInjector
{
    private const string LayerName = "VK_LAYER_GAMEOVERLAY_present";
    private const string PayloadFileName = "GameOverlay.Native.so";
    private const string LayerFileName = "libVkLayer_gameoverlay.so";
    private const string ManifestFileName = "VkLayer_gameoverlay.json";

    private readonly Process _process;
    private bool _disposed;

    public int Pid => _process.Id;
    public bool IsSuspended => false;   // LD_PRELOAD games start running immediately
    // Both payloads are preloaded and the loader picks the matching one, so the
    // host never needs to choose a payload by the target's bitness.
    public bool Is32BitTarget => false;

    public bool IsAlive
    {
        get { try { return !_disposed && !_process.HasExited; } catch { return false; } }
    }

    private LinuxProcessInjector(Process process) => _process = process;

    public static LinuxProcessInjector Launch(string exePath, string? arguments, Action<string>? log)
    {
        exePath = Path.GetFullPath(exePath);
        if (!File.Exists(exePath)) throw new FileNotFoundException("Game not found", exePath);

        var psi = new ProcessStartInfo
        {
            FileName = exePath,
            Arguments = arguments ?? string.Empty,
            UseShellExecute = false,
            WorkingDirectory = Path.GetDirectoryName(exePath) ?? Environment.CurrentDirectory,
        };

        if (!ConfigureEnvironment(psi.Environment, log))
            throw new FileNotFoundException(
                $"{PayloadFileName} was not found next to the application, under " +
                "runtimes/linux-x64/native, or in a build-linux/bin tree.");

        var proc = Process.Start(psi)
                   ?? throw new InvalidOperationException($"Failed to start '{exePath}'");

        log?.Invoke($"[inject] launched {Path.GetFileName(exePath)} pid {proc.Id} " +
                    $"(LD_PRELOAD={psi.Environment["LD_PRELOAD"]}; VK layer enabled)");
        return new LinuxProcessInjector(proc);
    }

    /// <summary>
    /// Wraps a running process whose payload was preloaded at start (see
    /// <see cref="ConfigureEnvironment"/>). Nothing is injected: the session
    /// opens the shared block by pid and waits for the payload's handshake.
    /// </summary>
    public static LinuxProcessInjector Open(int pid, Action<string>? log)
    {
        var proc = Process.GetProcessById(pid);   // throws ArgumentException if it has exited
        log?.Invoke($"[inject] attaching to preloaded process pid {pid}");
        return new LinuxProcessInjector(proc);
    }

    /// <summary>
    /// Adds what a game needs to load the overlay at start to a process
    /// environment: both payloads (x86-64 and i686) in <c>LD_PRELOAD</c> and the
    /// overlay's Vulkan layer enabled by name. Existing values are kept.
    /// </summary>
    /// <remarks>
    /// <para>
    /// Both bitnesses, because Proton runs most 32-bit Windows games as 32-bit
    /// (i686) Linux processes. The dynamic loader skips a preload of the wrong ELF
    /// class (logging one "wrong ELF class ... ignored" line), so one environment
    /// covers either kind of game and any child processes of the other bitness.
    /// </para>
    /// <para>
    /// The layer is found through manifests installed in the user's Vulkan
    /// explicit-layer directory rather than through <c>VK_ADD_LAYER_PATH</c>,
    /// which container runtimes such as umu / pressure-vessel (Proton) drop.
    /// Explicit layers load only when named, so the manifests do nothing for
    /// any other program. Each records its library's bitness (library_arch), so
    /// the loader picks the one that matches the process.
    /// </para>
    /// </remarks>
    /// <returns>False when no x86-64 payload is found (nothing is changed).</returns>
    public static bool ConfigureEnvironment(IDictionary<string, string?> environment, Action<string>? log)
    {
        PayloadSet? x64 = ResolvePayloadSet(x86: false);
        if (x64 is null)
        {
            log?.Invoke($"[inject] {PayloadFileName} not found; the overlay can't be loaded");
            return false;
        }
        PayloadSet? x86 = ResolvePayloadSet(x86: true);
        if (x86 is null)
            log?.Invoke("[inject] no i686 payload found; 32-bit games will run without the overlay");

        string payloads = x86 is null ? x64.Value.Payload : $"{x64.Value.Payload}:{x86.Value.Payload}";
        Prepend(environment, "LD_PRELOAD", payloads);

        bool layer = InstallLayerManifest(x64.Value, "x86_64", log);
        if (x86 is not null)
            InstallLayerManifest(x86.Value, "x86", log);
        if (layer)
            Append(environment, "VK_INSTANCE_LAYERS", LayerName);

        return true;
    }

    private static void Prepend(IDictionary<string, string?> env, string key, string value)
    {
        string? existing = env.TryGetValue(key, out string? v) ? v : null;
        env[key] = string.IsNullOrEmpty(existing) ? value : $"{value}:{existing}";
    }

    private static void Append(IDictionary<string, string?> env, string key, string value)
    {
        string? existing = env.TryGetValue(key, out string? v) ? v : null;
        if (string.IsNullOrEmpty(existing))
            env[key] = value;
        else if (Array.IndexOf(existing.Split(':'), value) < 0)
            env[key] = $"{existing}:{value}";
    }

    /// <summary>
    /// Writes (only when changed) a copy of the build's layer manifest with an
    /// absolute library path into <c>$XDG_DATA_HOME/vulkan/explicit_layer.d</c>.
    /// </summary>
    private static bool InstallLayerManifest(PayloadSet set, string arch, Action<string>? log)
    {
        string source = Path.Combine(set.LayerDir, ManifestFileName);
        string library = Path.Combine(set.LayerDir, LayerFileName);
        if (!File.Exists(source) || !File.Exists(library))
        {
            log?.Invoke($"[inject] Vulkan layer ({arch}) not found in {set.LayerDir}; Vulkan games get no overlay");
            return false;
        }

        try
        {
            string dataHome = Environment.GetEnvironmentVariable("XDG_DATA_HOME") is { Length: > 0 } x
                ? x
                : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "share");
            string dir = Path.Combine(dataHome, "vulkan", "explicit_layer.d");
            string target = Path.Combine(dir, $"GameOverlay.Avalonia.{arch}.json");

            // The build's manifest names its library relative to itself; the
            // installed copy must point at it absolutely. Escape for a JSON string.
            string json = File.ReadAllText(source).Replace(
                "\"./" + LayerFileName + "\"",
                "\"" + library.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\"");

            if (File.Exists(target) && File.ReadAllText(target) == json)
                return true;

            Directory.CreateDirectory(dir);
            string temp = target + ".tmp";
            File.WriteAllText(temp, json);
            File.Move(temp, target, overwrite: true);   // atomic: a game starting now never reads half a file
            log?.Invoke($"[inject] installed Vulkan layer manifest {target}");
            return true;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            log?.Invoke($"[inject] could not install the Vulkan layer manifest ({arch}): {e.Message}");
            return false;
        }
    }

    /// <summary>One bitness's payload .so and the directory holding its Vulkan layer + manifest.</summary>
    private readonly record struct PayloadSet(string Payload, string LayerDir);

    /// <summary>
    /// Finds the x86-64 or i686 payload. Same layout as Windows: the i686 build
    /// rides alongside the x86-64 one under an "x86" subfolder (a linux-x86 RID
    /// asset would not deploy for a linux-x64 app), and in a dev tree comes from
    /// the parallel build-linux-x86/bin.
    /// </summary>
    private static PayloadSet? ResolvePayloadSet(bool x86)
    {
        string sub = x86 ? "x86" : string.Empty;
        string baseDir = AppContext.BaseDirectory;
        string[] candidates =
        {
            Path.Combine(baseDir, "runtimes", "linux-x64", "native", sub, PayloadFileName),
            Path.Combine(baseDir, sub, PayloadFileName),
        };
        foreach (string c in candidates)
            if (File.Exists(c)) return new PayloadSet(c, Path.GetDirectoryName(c)!);

        // Dev convenience: walk up to a CMake build-linux[-x86]/bin tree.
        string tree = x86 ? "build-linux-x86" : "build-linux";
        for (var dir = new DirectoryInfo(baseDir); dir is not null; dir = dir.Parent)
        {
            string build = Path.Combine(dir.FullName, tree, "bin", PayloadFileName);
            if (File.Exists(build)) return new PayloadSet(build, Path.GetDirectoryName(build)!);
        }

        return null;
    }

    /// <summary>
    /// True when a payload in <paramref name="pid"/> has created its shared block,
    /// which it does once the process starts presenting frames (so a launcher,
    /// Wine helper or other process that never renders is not reported).
    /// The block outlives its process (nothing unlinks it), so the process must
    /// also be alive with the payload mapped: a reused pid with an old block
    /// left behind is not reported, and that block is removed.
    /// </summary>
    public static bool HasPayload(int pid)
    {
        string state = $"/dev/shm/{OverlaySharedState.StateName((uint)pid)}";
        if (!File.Exists(state)) return false;

        bool mapped;
        try
        {
            mapped = false;
            foreach (string line in File.ReadLines($"/proc/{pid}/maps"))
            {
                if (line.EndsWith("/" + PayloadFileName, StringComparison.Ordinal))
                {
                    mapped = true;
                    break;
                }
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            // No such process (or not ours to inspect).
            mapped = false;
        }

        if (!mapped && !Directory.Exists($"/proc/{pid}"))
        {
            // The process is gone: the block is stale. Best effort; another
            // user's block, or one already removed, is simply left alone.
            try { File.Delete(state); } catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
        }
        return mapped;
    }

    // Nothing to resume: the game is already running with the payload preloaded.
    public void ResumeMainThread() { }

    // The payload is loaded by the dynamic loader at launch, so there is nothing
    // to inject or unload after the fact; process exit reclaims it.
    public void InjectPayload(string payloadPath) { }
    public void DetachPayload(string payloadPath) { }

    // GPU handle transport is a Windows-only concern; the Linux CPU frame path
    // shares memory by name, not by duplicated handle.
    public IntPtr DuplicateHandleInto(IntPtr localHandle)
        => throw new PlatformNotSupportedException("Handle transport is not used by the Linux CPU frame path.");

    public IntPtr DuplicateHandleFrom(IntPtr handleInTargetProcess)
        => throw new PlatformNotSupportedException("Handle transport is not used by the Linux CPU frame path.");

    public void CloseRemoteHandle(IntPtr remoteHandle) { }

    public void Dispose()
    {
        _disposed = true;
        _process.Dispose();
    }
}
