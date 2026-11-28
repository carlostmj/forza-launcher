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
        Console.WriteLine($"Xbox360Runner (.NET 10 + CMake C++23 core v{NativeCore.GetCoreVersion()})");

        string targetInput = args.Length > 0
            ? args[0]
            : Path.Combine(AppContext.BaseDirectory, "Forza Horizon");

        if (!File.Exists(targetInput) && !Directory.Exists(targetInput))
        {
            // Fallback: check current working directory's Forza Horizon folder
            string cwdCandidate = Path.Combine(Environment.CurrentDirectory, "Forza Horizon");
            if (Directory.Exists(cwdCandidate))
            {
                targetInput = cwdCandidate;
            }
        }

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
            byte[] errBytes = new byte[1024];
            X360Status loadStatus;
            fixed (byte* pErr = errBytes)
            {
                loadStatus = NativeCore.x360_runtime_load_xex(rt, xexPath, pErr, errBytes.Length);
            }
            string loadMsg = Encoding.UTF8.GetString(errBytes).TrimEnd('\0');

            if (NativeCore.x360_runtime_get_info(rt, out X360XexInfo info) == X360Status.Ok)
            {
                Console.WriteLine();
                Console.WriteLine("=== XEX2 Metadata ===");
                Console.WriteLine($"  File Size      : {info.FileSize:N0} bytes");
                Console.WriteLine($"  Title ID       : 0x{info.TitleId:X8}");
                Console.WriteLine($"  Media ID       : 0x{info.MediaId:X8}");
                Console.WriteLine($"  Base Address   : 0x{info.BaseAddress:X8}");
                Console.WriteLine($"  Entry Point    : 0x{info.EntryPoint:X8}");
                Console.WriteLine($"  Image Size     : 0x{info.ImageSize:X8} ({info.ImageSize / (1024.0 * 1024.0):F2} MiB)");
                Console.WriteLine($"  Stack / Heap   : 0x{info.DefaultStackSize:X} / 0x{info.DefaultHeapSize:X}");
                Console.WriteLine($"  Encryption     : {FormatEncryption(info.EncryptionType)}");
                Console.WriteLine($"  Compression    : {FormatCompression(info.CompressionType)}");
                Console.WriteLine($"  Import Libs    : {info.ImportLibraryCount}");

                byte[] nameBytes = new byte[256];
                for (uint i = 0; i < info.ImportLibraryCount; i++)
                {
                    fixed (byte* pName = nameBytes)
                    {
                        if (NativeCore.x360_runtime_get_import_name(rt, i, pName, nameBytes.Length) == X360Status.Ok)
                        {
                            int nul = Array.IndexOf(nameBytes, (byte)0);
                            string libName = Encoding.UTF8.GetString(nameBytes, 0, nul >= 0 ? nul : nameBytes.Length);
                            Console.WriteLine($"    [{i}] {libName}");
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

            // Configure VFS device mounts (optional vfs.json overrides defaults)
            NativeCore.x360_runtime_mount_device(rt, @"game:\", gameDir);
            NativeCore.x360_runtime_mount_device(rt, @"\Device\Image\", gameDir);
            NativeCore.x360_runtime_mount_device(rt, @"\Device\Cdrom0\", gameDir);
            NativeCore.x360_runtime_mount_device(rt, @"\Device\Harddisk0\", gameDir);
            NativeCore.x360_runtime_mount_device(rt, @"d:\", gameDir);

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
                                NativeCore.x360_runtime_mount_device(rt, kv.Key, kv.Value);
                            }
                        }
                    }
                }
                catch (Exception ex)
                {
                    Console.Error.WriteLine($"[VFS] Warning: failed to parse vfs.json: {ex.Message}");
                }
            }

            byte[] detailBytes = new byte[512];
            X360RunResult runRes;
            X360Status runStatus;
            fixed (byte* pDetail = detailBytes)
            {
                runStatus = NativeCore.x360_runtime_run(rt, 50_000_000, out runRes, pDetail, detailBytes.Length);
            }
            string detailMsg = Encoding.UTF8.GetString(detailBytes).TrimEnd('\0');

            Console.WriteLine();
            Console.WriteLine("=== Xenon CPU Execution ===");
            Console.WriteLine($"  Steps Executed : {runRes.StepsExecuted}");
            Console.WriteLine($"  Last PC        : 0x{runRes.LastPc:X8}");
            Console.WriteLine($"  Stop Reason    : {runRes.StopReason} ({detailMsg})");
            return runStatus == X360Status.Ok ? 0 : (int)runStatus;
        }
        finally
        {
            NativeCore.x360_runtime_destroy(rt);
        }
    }
}
