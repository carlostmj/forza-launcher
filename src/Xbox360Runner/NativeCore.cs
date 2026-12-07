using System.Runtime.InteropServices;

namespace Xbox360Runner;

internal enum X360Status
{
    Ok = 0,
    InvalidArg = 1,
    FileNotFound = 2,
    InvalidXex2 = 3,
    UnsupportedFormat = 4,
    Memory = 5
}

[StructLayout(LayoutKind.Sequential)]
internal struct X360XexInfo
{
    public uint ModuleFlags;
    public uint PeDataOffset;
    public uint SecurityInfoOffset;
    public uint OptionalHeaderCount;

    public uint BaseAddress;
    public uint EntryPoint;
    public uint DefaultStackSize;
    public uint DefaultHeapSize;
    public uint TitleId;
    public uint MediaId;
    public uint Version;
    public uint BaseVersion;

    public ushort EncryptionType;
    public ushort CompressionType;
    public uint ImageSize;
    public uint ImportLibraryCount;
    public ulong FileSize;
}

[StructLayout(LayoutKind.Sequential)]
internal struct X360RunResult
{
    public uint StopReason;
    public ulong StepsExecuted;
    public uint LastPc;
    public uint FaultPc;
    public uint FaultInsn;
    public uint FaultAddr;
}

internal static partial class NativeCore
{
    private const string DllName = "x360core";

    [LibraryImport(DllName)]
    public static partial nint x360_core_version();

    [LibraryImport(DllName, StringMarshalling = StringMarshalling.Utf8)]
    public static partial X360Status x360_inspect_xex(string pathUtf8, out X360XexInfo outInfo);

    [LibraryImport(DllName)]
    public static partial nint x360_runtime_create();

    [LibraryImport(DllName)]
    public static partial void x360_runtime_destroy(nint rt);

    [LibraryImport(DllName, StringMarshalling = StringMarshalling.Utf8)]
    public static unsafe partial X360Status x360_runtime_load_xex(
        nint rt,
        string pathUtf8,
        byte* errBuf,
        int errBufLen);

    [LibraryImport(DllName)]
    public static partial X360Status x360_runtime_get_info(nint rt, out X360XexInfo outInfo);

    [LibraryImport(DllName)]
    public static unsafe partial X360Status x360_runtime_get_import_name(
        nint rt,
        uint index,
        byte* nameBuf,
        int nameBufLen);

    [LibraryImport(DllName)]
    public static partial uint x360_runtime_get_import_ordinal_count(nint rt, uint libraryIndex);

    [LibraryImport(DllName)]
    public static partial X360Status x360_runtime_get_import_ordinal(
        nint rt, uint libraryIndex, uint ordinalIndex, out ushort ordinal);

    [LibraryImport(DllName, StringMarshalling = StringMarshalling.Utf8)]
    public static partial X360Status x360_runtime_mount_device(
        nint rt,
        string devicePrefixUtf8,
        string hostDirUtf8);

    [LibraryImport(DllName)]
    public static partial void x360_runtime_set_vfs_log_level(nint rt, uint level);

    public delegate void FrameCallback(uint arg0, uint arg1);

    [LibraryImport(DllName)]
    public static partial void x360_runtime_set_frame_callback(nint rt, FrameCallback cb);

    [LibraryImport(DllName, StringMarshalling = StringMarshalling.Utf8)]
    public static partial X360Status x360_runtime_export_re_report(nint rt, string jsonPathUtf8);

    [LibraryImport(DllName)]
    public static unsafe partial X360Status x360_runtime_get_framebuffer(
        nint rt,
        byte* outBgra,
        uint width,
        uint height,
        out uint outSeq);

    [LibraryImport(DllName)]
    public static partial void x360_runtime_get_gpu_stats(
        nint rt,
        out ulong outDraws,
        out ulong outResolves);

    [LibraryImport(DllName)]
    public static unsafe partial X360Status x360_runtime_run(
        nint rt,
        ulong maxSteps,
        out X360RunResult outResult,
        byte* detailBuf,
        int detailBufLen);

    public static string GetCoreVersion()
    {
        nint ptr = x360_core_version();
        return Marshal.PtrToStringUTF8(ptr) ?? "unknown";
    }
}
