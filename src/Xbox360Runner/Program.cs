using System.Text;
using System.Text.Json;

namespace Xbox360Runner;

internal static class Program
{
    private static string FormatEncryption(ushort enc) => enc switch
    {
        0 => "None (Unencrypted)",
        1 => "Normal (Retail AES-CBC)",
        _ => $"Unknown ({enc})"
    };

    private static string FormatCompression(ushort comp) => comp switch
    {
        0 => "None",
        1 => "Basic (Zero-block)",
        2 => "Normal (LZX)",
        3 => "Delta",
        _ => $"Unknown ({comp})"
    };

    private static string ResolveXexPath(string input)
    {
        if (Directory.Exists(input))
        {
            string candidate = Path.Combine(input, "default.xex");
            if (File.Exists(candidate))
            {
                return candidate;
            }
        }
        return input;
    }

    public static unsafe int Main(string[] args)
    {
        Console.OutputEncoding = Encoding.UTF8;

        string? reReportPath = null;
        string? targetArg = null;
        bool listProfiles = false;
        bool listSharedApis = false;
        string? showProfileTitle = null;
        string? showProfileMedia = null;
        for (int i = 0; i < args.Length; i++)
        {
            if (args[i] == "--list-game-profiles")
            {
                listProfiles = true;
            }
            else if (args[i] == "--list-shared-apis")
            {
                listSharedApis = true;
            }
            else if (args[i] == "--show-game-profile" && i + 2 < args.Length)
            {
                showProfileTitle = args[++i];
                showProfileMedia = args[++i];
            }
            else if (args[i] == "--re-report" && i + 1 < args.Length)
            {
                reReportPath = args[++i];
            }
            else if (args[i] == "--re-report")
            {
                reReportPath = Path.Combine(AppContext.BaseDirectory, $"re_report_{DateTime.Now:yyyyMMdd_HHmmss}.json");
            }
            else if (!args[i].StartsWith("--") && targetArg == null)
            {
                targetArg = args[i];
            }
        }

        var compatibilityDb = new GameCompatibilityDatabase();
        if (listProfiles)
        {
            Console.WriteLine(JsonSerializer.Serialize(compatibilityDb.ListProfiles(), new JsonSerializerOptions { WriteIndented = true }));
            return 0;
        }
        if (listSharedApis)
        {
            Console.WriteLine(JsonSerializer.Serialize(compatibilityDb.ListSharedApis(), new JsonSerializerOptions { WriteIndented = true }));
            return 0;
        }
        if (showProfileTitle != null && showProfileMedia != null)
        {
            if (!TryParseId(showProfileTitle, out uint titleId) || !TryParseId(showProfileMedia, out uint mediaId))
            {
                Console.Error.WriteLine("Title ID e Media ID devem ser inteiros hexadecimais.");
                return 2;
            }
            GameCompatibilityProfile? profile = compatibilityDb.FindProfile(titleId, mediaId);
            Console.WriteLine(profile == null ? "Perfil não encontrado." :
                JsonSerializer.Serialize(profile, new JsonSerializerOptions { WriteIndented = true }));
            return profile == null ? 1 : 0;
        }

        Console.WriteLine($"Xbox 360 Runner (.NET 10 + CMake C++23 core v{NativeCore.GetCoreVersion()})");

        if (targetArg == null)
        {
            string localXex = Path.Combine(AppContext.BaseDirectory, "default.xex");
            string cwdXex = Path.Combine(Environment.CurrentDirectory, "default.xex");
            if (File.Exists(localXex))
            {
                targetArg = localXex;
            }
            else if (File.Exists(cwdXex))
            {
                targetArg = cwdXex;
            }
        }

        if (targetArg == null)
        {
            Console.Error.WriteLine("Error: provide the path to a game directory or XEX file.");
            Console.WriteLine("Usage: Xbox360Runner <path-to-game-dir-or-xex>");
            return 2;
        }

        string targetInput = targetArg;

        string xexPath = ResolveXexPath(targetInput);
        if (!File.Exists(xexPath))
        {
            Console.Error.WriteLine($"Error: XEX file not found: {xexPath}");
            Console.WriteLine("Usage: Xbox360Runner <path-to-game-dir-or-xex>");
            return 2;
        }

        string gameDir = Path.GetDirectoryName(Path.GetFullPath(xexPath)) ?? ".";
        bool hasMediaDir = Directory.Exists(Path.Combine(gameDir, "media"));

        Console.WriteLine($"Target XEX : {xexPath}");
        Console.WriteLine($"Game Dir   : {gameDir} (media/ present: {(hasMediaDir ? "Yes" : "No")})");

        nint rt = NativeCore.x360_runtime_create();
        if (rt == nint.Zero)
        {
            Console.Error.WriteLine("Error: Failed to create native X360Runtime.");
            return 5;
        }

        try
        {
            // Keep boot diagnostics useful without dumping every successful file read.
            NativeCore.x360_runtime_set_vfs_log_level(rt, 0);
            byte[] errBytes = new byte[1024];
            X360Status loadStatus;
            fixed (byte* pErr = errBytes)
            {
                loadStatus = NativeCore.x360_runtime_load_xex(rt, xexPath, pErr, errBytes.Length);
            }
            string loadMsg = Encoding.UTF8.GetString(errBytes).TrimEnd('\0');

            X360XexInfo xexInfo = default;
            bool hasXexInfo = NativeCore.x360_runtime_get_info(rt, out xexInfo) == X360Status.Ok;
            var importLibraries = new List<ImportLibraryProfile>();
            if (hasXexInfo)
            {
                Console.WriteLine();
                Console.WriteLine("=== XEX2 Metadata ===");
                Console.WriteLine($"  File Size      : {xexInfo.FileSize:N0} bytes");
                Console.WriteLine($"  Title ID       : 0x{xexInfo.TitleId:X8}");
                Console.WriteLine($"  Media ID       : 0x{xexInfo.MediaId:X8}");
                Console.WriteLine($"  Base Address   : 0x{xexInfo.BaseAddress:X8}");
                Console.WriteLine($"  Entry Point    : 0x{xexInfo.EntryPoint:X8}");
                Console.WriteLine($"  Image Size     : 0x{xexInfo.ImageSize:X8} ({xexInfo.ImageSize / (1024.0 * 1024.0):F2} MiB)");
                Console.WriteLine($"  Stack / Heap   : 0x{xexInfo.DefaultStackSize:X} / 0x{xexInfo.DefaultHeapSize:X}");
                Console.WriteLine($"  Encryption     : {FormatEncryption(xexInfo.EncryptionType)}");
                Console.WriteLine($"  Compression    : {FormatCompression(xexInfo.CompressionType)}");
                Console.WriteLine($"  Import Libs    : {xexInfo.ImportLibraryCount}");

                byte[] nameBytes = new byte[256];
                for (uint i = 0; i < xexInfo.ImportLibraryCount; i++)
                {
                    fixed (byte* pName = nameBytes)
                    {
                        if (NativeCore.x360_runtime_get_import_name(rt, i, pName, nameBytes.Length) == X360Status.Ok)
                        {
                            int nul = Array.IndexOf(nameBytes, (byte)0);
                            string libName = Encoding.UTF8.GetString(nameBytes, 0, nul >= 0 ? nul : nameBytes.Length);
                            var importedLibrary = new ImportLibraryProfile { Name = libName };
                            uint ordinalCount = NativeCore.x360_runtime_get_import_ordinal_count(rt, i);
                            for (uint ordinalIndex = 0; ordinalIndex < ordinalCount; ordinalIndex++)
                            {
                                if (NativeCore.x360_runtime_get_import_ordinal(rt, i, ordinalIndex, out ushort ordinal) == X360Status.Ok)
                                    importedLibrary.Ordinals.Add($"0x{ordinal:X4}");
                            }
                            importLibraries.Add(importedLibrary);
                            Console.WriteLine($"    [{i}] {libName} ({importedLibrary.Ordinals.Count} ordinals)");
                        }
                    }
                }
            }

            Console.WriteLine();
            Console.WriteLine($"Load Status: {loadStatus} - {loadMsg}");
            if (loadStatus != X360Status.Ok)
            {
                return (int)loadStatus;
            }

            if (hasXexInfo)
            {
                compatibilityDb.RecordXex(xexInfo, xexPath, importLibraries, NativeCore.GetCoreVersion());
                Console.WriteLine($"[Compatibility] Perfil salvo em {compatibilityDb.DatabasePath}");
                foreach (SharedApiKnowledge api in compatibilityDb.FindSharedApis(
                             importLibraries.Select(item => item.Name), xexInfo.TitleId))
                    Console.WriteLine($"[Compatibility] RE Lab confirmado em {string.Join(", ", api.ValidatedTitleIds)}: {api.Module}!{api.Ordinal} — {api.Name}");
            }

            // Configure VFS device mounts (optional vfs.json overrides defaults)
            var mountedDevices = new List<string>();
            MountDevice(rt, @"game:\", gameDir, mountedDevices);
            MountDevice(rt, @"\Device\Image\", gameDir, mountedDevices);
            MountDevice(rt, @"\Device\Cdrom0\", gameDir, mountedDevices);
            MountDevice(rt, @"\Device\Harddisk0\", gameDir, mountedDevices);
            MountDevice(rt, @"d:\", gameDir, mountedDevices);

            string vfsConfigPath = Path.Combine(AppContext.BaseDirectory, "vfs.json");
            if (File.Exists(vfsConfigPath))
            {
                try
                {
                    var mounts = JsonSerializer.Deserialize<Dictionary<string, string>>(File.ReadAllText(vfsConfigPath));
                    if (mounts != null)
                    {
                        foreach (var kv in mounts)
                        {
                            if (Directory.Exists(kv.Value))
                            {
                                MountDevice(rt, kv.Key, kv.Value, mountedDevices);
                            }
                        }
                    }
                }
                catch (Exception ex)
                {
                    Console.Error.WriteLine($"[VFS] Warning: failed to parse vfs.json: {ex.Message}");
                }
            }

            // Open native Game Window
            string gameName = Path.GetFileName(gameDir.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar));
            Console.WriteLine($"[Display] Opening game window for {gameName} (1280x720)...");
            GameWindow.SetRuntime(rt);
            GameWindow.Open($"Xbox 360 Runner - {gameName}", 1280, 720);

            int frameCount = 0;
            NativeCore.FrameCallback onFrame = (arg0, arg1) =>
            {
                int f = Interlocked.Increment(ref frameCount);
                GameWindow.NotifyFrame(f);
                if (f <= 3 || (f % 500) == 0)
                    Console.WriteLine($"[GPU VdSwap] FRAME #{f} frontbuffer=0x{arg0:X8} flags=0x{arg1:X8}");
            };
            NativeCore.x360_runtime_set_frame_callback(rt, onFrame);

            byte[] detailBytes = new byte[512];
            X360RunResult runRes = default;
            X360Status runStatus = X360Status.Ok;
            string detailMsg = "";
            ulong totalSteps = 0;
            string progressReportDirectory = Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                "YnixLabs", "Xbox360Runner", "re_reports");
            Directory.CreateDirectory(progressReportDirectory);
            string progressReportPath = Path.Combine(progressReportDirectory, "latest_runtime_progress.json");
            var sw = System.Diagnostics.Stopwatch.StartNew();
            var checkpointSw = System.Diagnostics.Stopwatch.StartNew();

            Console.WriteLine("[Runner] Starting direct continuous execution (no batching)...");

            Array.Clear(detailBytes, 0, detailBytes.Length);
            fixed (byte* pDetail = detailBytes)
            {
                runStatus = NativeCore.x360_runtime_run(rt, ulong.MaxValue, out runRes, pDetail, detailBytes.Length);
            }
            totalSteps = runRes.StepsExecuted;
            detailMsg = Encoding.UTF8.GetString(detailBytes).TrimEnd('\0');
            GameWindow.NotifyStep(totalSteps, runRes.LastPc);

            Console.WriteLine();
            Console.WriteLine("=== Xenon CPU Execution ===");
            Console.WriteLine($"  Steps Executed : {totalSteps}");
            Console.WriteLine($"  Last PC        : 0x{runRes.LastPc:X8}");
            Console.WriteLine($"  Stop Reason    : {runRes.StopReason} ({detailMsg})");
            if (string.IsNullOrEmpty(reReportPath) && hasXexInfo)
            {
                string reportDirectory = Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                    "YnixLabs", "Xbox360Runner", "re_reports");
                Directory.CreateDirectory(reportDirectory);
                reReportPath = Path.Combine(reportDirectory,
                    $"{xexInfo.TitleId:X8}_{xexInfo.MediaId:X8}_{DateTime.UtcNow:yyyyMMdd_HHmmss}.json");
            }
            NativeCore.x360_runtime_export_re_report(rt, progressReportPath);
            if (!string.IsNullOrEmpty(reReportPath))
            {
                reReportPath = Path.GetFullPath(reReportPath);
                string? reportDirectory = Path.GetDirectoryName(reReportPath);
                if (!string.IsNullOrEmpty(reportDirectory)) Directory.CreateDirectory(reportDirectory);
                var repStatus = NativeCore.x360_runtime_export_re_report(rt, reReportPath);
                Console.WriteLine($"  RE Report      : {(repStatus == X360Status.Ok ? reReportPath : $"Failed ({repStatus})")}");
                if (repStatus == X360Status.Ok && hasXexInfo)
                    compatibilityDb.MergeReLabReport(xexInfo.TitleId, xexInfo.MediaId, reReportPath);
            }
            if (hasXexInfo)
                compatibilityDb.RecordRuntime(xexInfo.TitleId, xexInfo.MediaId, runRes.StopReason,
                    detailMsg, totalSteps, runRes.LastPc, frameCount, mountedDevices, reReportPath ?? "");
            Console.WriteLine($"[Compatibility] Execução registrada em {compatibilityDb.DatabasePath}");
            if (runStatus != X360Status.Ok) return (int)runStatus;
            // Automation should treat a guest stop/fault as a failed test process.
            // The detailed reason remains in stdout and the compatibility profile.
            return runRes.StopReason == 0 ? 0 : 10 + (int)Math.Min(runRes.StopReason, 1000U);
        }
        finally
        {
            NativeCore.x360_runtime_destroy(rt);
        }
    }

    private static void MountDevice(nint runtime, string prefix, string hostDirectory, List<string> mounted)
    {
        if (NativeCore.x360_runtime_mount_device(runtime, prefix, hostDirectory) == X360Status.Ok)
            mounted.Add(prefix);
    }

    private static bool TryParseId(string value, out uint id)
    {
        string digits = value.StartsWith("0x", StringComparison.OrdinalIgnoreCase) ? value[2..] : value;
        return uint.TryParse(digits, System.Globalization.NumberStyles.HexNumber,
            System.Globalization.CultureInfo.InvariantCulture, out id);
    }
}
