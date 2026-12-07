using System.Text.Json;
using System.Text.Json.Serialization;

namespace Xbox360Runner;

/// <summary>Persistent XEX profiles and RE Lab knowledge shared by Xbox360Runner instances.</summary>
internal sealed class GameCompatibilityDatabase
{
    private static readonly JsonSerializerOptions JsonOptions = new()
    {
        WriteIndented = true,
        PropertyNameCaseInsensitive = true,
        Converters = { new JsonStringEnumConverter() }
    };

    private static readonly object ProcessLock = new();
    private readonly string _databasePath;
    private readonly string _lockPath;

    public GameCompatibilityDatabase(string? databasePath = null)
    {
        string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        string directory = Path.Combine(local, "YnixLabs", "Xbox360Runner");
        Directory.CreateDirectory(directory);
        _databasePath = databasePath ?? Path.Combine(directory, "game_compatibility.json");
        string legacyDatabasePath = Path.Combine(local, "YnixLabs", "ForzaLauncher", "game_compatibility.json");
        if (databasePath == null && !File.Exists(_databasePath) && File.Exists(legacyDatabasePath))
        {
            File.Copy(legacyDatabasePath, _databasePath);
        }
        _lockPath = _databasePath + ".lock";
    }

    public string DatabasePath => _databasePath;

    public void RecordXex(X360XexInfo info, string xexPath, IReadOnlyCollection<ImportLibraryProfile> imports, string runnerVersion)
    {
        Mutate(catalog =>
        {
            GameCompatibilityProfile profile = GetOrCreate(catalog, info.TitleId, info.MediaId);
            profile.XexPath = xexPath;
            profile.LastSeenUtc = DateTimeOffset.UtcNow;
            profile.RunnerVersion = runnerVersion;
            profile.XexInfo = new XexProfileInfo
            {
                FileSize = info.FileSize,
                BaseAddress = Hex(info.BaseAddress),
                EntryPoint = Hex(info.EntryPoint),
                ImageSize = Hex(info.ImageSize),
                Version = Hex(info.Version),
                BaseVersion = Hex(info.BaseVersion),
                DefaultStackSize = Hex(info.DefaultStackSize),
                DefaultHeapSize = Hex(info.DefaultHeapSize),
                EncryptionType = info.EncryptionType,
                CompressionType = info.CompressionType
            };
            profile.Imports = imports.ToList();
            profile.MemoryRequirements = new Dictionary<string, string>
            {
                ["defaultGuestStack"] = Hex(info.DefaultStackSize),
                ["defaultGuestHeap"] = Hex(info.DefaultHeapSize),
                ["imageSize"] = Hex(info.ImageSize)
            };
            profile.CompatibilityState = "XEX loaded";
        });
    }

    public void RecordRuntime(
        uint titleId, uint mediaId, uint stopReason, string detail, ulong steps,
        uint lastPc, int frameCount, IEnumerable<string> mountedDevices, string reReportPath)
    {
        Mutate(catalog =>
        {
            GameCompatibilityProfile profile = GetOrCreate(catalog, titleId, mediaId);
            string state = stopReason == 0 ? "running" : stopReason == 2 ? "execution fault" : $"stopped ({stopReason})";
            var record = new RuntimeTestRecord
            {
                TimestampUtc = DateTimeOffset.UtcNow,
                State = state,
                StopReason = stopReason,
                Detail = detail,
                Steps = steps,
                LastPc = Hex(lastPc),
                FramesPresented = frameCount,
                ReLabReportPath = reReportPath
            };
            profile.Tests.Add(record);
            profile.MountedDevices = mountedDevices.Distinct(StringComparer.OrdinalIgnoreCase).ToList();
            profile.GraphicsAudio = new GraphicsAudioProfile
            {
                WindowOpened = true,
                Resolution = "1280x720",
                FramesPresented = frameCount
            };
            profile.LastSeenUtc = DateTimeOffset.UtcNow;
            profile.CompatibilityState = frameCount > 0 ? "frame presented" : state;
            if (stopReason != 0 && !string.IsNullOrWhiteSpace(detail))
                AddUnique(profile.KnownProblems, $"Stop Reason {stopReason}: {detail}");
        });
    }

    public void MergeReLabReport(uint titleId, uint mediaId, string reportPath)
    {
        if (!File.Exists(reportPath)) return;
        ReLabReport? report;
        try
        {
            string json = File.ReadAllText(reportPath);
            using JsonDocument document = JsonDocument.Parse(json);
            report = document.RootElement.ValueKind == JsonValueKind.Array
                ? new ReLabReport { ApiDiscoveries = JsonSerializer.Deserialize<List<ReLabApiEntry>>(json, JsonOptions) ?? [] }
                : JsonSerializer.Deserialize<ReLabReport>(json, JsonOptions);
        }
        catch (JsonException)
        {
            return;
        }
        if (report?.ApiDiscoveries is not { } discoveries) return;

        Mutate(catalog =>
        {
            GameCompatibilityProfile profile = GetOrCreate(catalog, titleId, mediaId);
            foreach (ReLabApiEntry item in discoveries)
            {
                ApiDiscovery discovery = new()
                {
                    Module = item.Module ?? "unknown",
                    Ordinal = item.Ordinal ?? "",
                    Name = item.Name ?? "unknown",
                    Signature = item.Signature ?? "",
                    Confidence = item.Confidence,
                    SamplePc = item.Pc ?? "",
                    SampleLr = item.Lr ?? "",
                    Notes = item.Notes ?? "",
                    EvidenceReport = reportPath
                };
                UpsertApi(profile.ApiDiscoveries, discovery);
                if (discovery.Confidence == ApiConfidence.Unknown || discovery.Name.Equals("unknown", StringComparison.OrdinalIgnoreCase))
                    AddUnique(profile.UnimplementedApis, $"{discovery.Module}!{discovery.Ordinal}");
                else
                    profile.UnimplementedApis.RemoveAll(api => api.Equals(
                        $"{discovery.Module}!{discovery.Ordinal}", StringComparison.OrdinalIgnoreCase));
                if (discovery.Confidence >= ApiConfidence.Confirmed && !string.IsNullOrWhiteSpace(discovery.Signature))
                {
                    SharedApiKnowledge shared = catalog.SharedApis.FirstOrDefault(api =>
                        api.Module.Equals(discovery.Module, StringComparison.OrdinalIgnoreCase) &&
                        api.Ordinal.Equals(discovery.Ordinal, StringComparison.OrdinalIgnoreCase)) ?? new SharedApiKnowledge
                    {
                        Module = discovery.Module,
                        Ordinal = discovery.Ordinal
                    };
                    shared.Name = discovery.Name;
                    shared.Signature = discovery.Signature;
                    shared.Confidence = discovery.Confidence;
                    shared.EvidenceReports.Add(reportPath);
                    AddUnique(shared.ValidatedTitleIds, Hex(titleId));
                    if (!catalog.SharedApis.Contains(shared)) catalog.SharedApis.Add(shared);
                }
            }
            profile.LastReLabReport = reportPath;
            profile.LastSeenUtc = DateTimeOffset.UtcNow;
        });
    }

    public IReadOnlyList<GameCompatibilityProfile> ListProfiles()
    {
        lock (ProcessLock)
        {
            using FileStream fileLock = AcquireLock();
            return Load().Profiles.Values.OrderBy(p => p.TitleId).ToList();
        }
    }

    public IReadOnlyList<SharedApiKnowledge> ListSharedApis()
    {
        lock (ProcessLock)
        {
            using FileStream fileLock = AcquireLock();
            return Load().SharedApis.ToList();
        }
    }

    public IReadOnlyList<SharedApiKnowledge> FindSharedApis(IEnumerable<string> importedModules, uint currentTitleId)
    {
        HashSet<string> modules = new(importedModules, StringComparer.OrdinalIgnoreCase);
        string currentId = Hex(currentTitleId);
        lock (ProcessLock)
        {
            using FileStream fileLock = AcquireLock();
            return Load().SharedApis.Where(api => modules.Contains(api.Module) &&
                api.ValidatedTitleIds.Any(id => !id.Equals(currentId, StringComparison.OrdinalIgnoreCase))).ToList();
        }
    }

    public GameCompatibilityProfile? FindProfile(uint titleId, uint mediaId)
    {
        lock (ProcessLock)
        {
            using FileStream fileLock = AcquireLock();
            CompatibilityCatalog catalog = Load();
            return catalog.Profiles.GetValueOrDefault(ProfileKey(titleId, mediaId));
        }
    }

    private void Mutate(Action<CompatibilityCatalog> update)
    {
        lock (ProcessLock)
        {
            using FileStream fileLock = AcquireLock();
            CompatibilityCatalog catalog = Load();
            update(catalog);
            Save(catalog);
        }
    }

    private FileStream AcquireLock()
    {
        Directory.CreateDirectory(Path.GetDirectoryName(_databasePath)!);
        for (int attempt = 0; ; attempt++)
        {
            try { return new FileStream(_lockPath, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None); }
            catch (IOException) when (attempt < 40) { Thread.Sleep(50); }
        }
    }

    private CompatibilityCatalog Load()
    {
        if (!File.Exists(_databasePath)) return new CompatibilityCatalog();
        try
        {
            return JsonSerializer.Deserialize<CompatibilityCatalog>(File.ReadAllText(_databasePath), JsonOptions)
                   ?? new CompatibilityCatalog();
        }
        catch (JsonException)
        {
            string backup = _databasePath + $".corrupt-{DateTime.UtcNow:yyyyMMddHHmmss}.bak";
            File.Copy(_databasePath, backup, overwrite: false);
            return new CompatibilityCatalog();
        }
    }

    private void Save(CompatibilityCatalog catalog)
    {
        string tempPath = _databasePath + ".tmp";
        File.WriteAllText(tempPath, JsonSerializer.Serialize(catalog, JsonOptions));
        File.Move(tempPath, _databasePath, overwrite: true);
    }

    private static GameCompatibilityProfile GetOrCreate(CompatibilityCatalog catalog, uint titleId, uint mediaId)
    {
        string key = ProfileKey(titleId, mediaId);
        if (!catalog.Profiles.TryGetValue(key, out GameCompatibilityProfile? profile))
        {
            profile = new GameCompatibilityProfile { TitleId = Hex(titleId), MediaId = Hex(mediaId) };
            catalog.Profiles.Add(key, profile);
        }
        return profile;
    }

    private static string ProfileKey(uint titleId, uint mediaId) => $"{titleId:X8}:{mediaId:X8}";
    private static string Hex(uint value) => $"0x{value:X8}";

    private static void AddUnique(List<string> values, string value)
    {
        if (!values.Contains(value, StringComparer.OrdinalIgnoreCase)) values.Add(value);
    }

    private static void UpsertApi(List<ApiDiscovery> entries, ApiDiscovery value)
    {
        ApiDiscovery? existing = entries.FirstOrDefault(item =>
            item.Module.Equals(value.Module, StringComparison.OrdinalIgnoreCase) &&
            item.Ordinal.Equals(value.Ordinal, StringComparison.OrdinalIgnoreCase));
        if (existing is null) entries.Add(value);
        else if (value.Confidence >= existing.Confidence)
        {
            entries.Remove(existing);
            entries.Add(value);
        }
    }
}

internal sealed class CompatibilityCatalog
{
    public int SchemaVersion { get; set; } = 1;
    public Dictionary<string, GameCompatibilityProfile> Profiles { get; set; } = new(StringComparer.OrdinalIgnoreCase);
    public List<SharedApiKnowledge> SharedApis { get; set; } = [];
}

internal sealed class GameCompatibilityProfile
{
    public string TitleId { get; set; } = "";
    public string MediaId { get; set; } = "";
    public string XexPath { get; set; } = "";
    public string RunnerVersion { get; set; } = "";
    public DateTimeOffset LastSeenUtc { get; set; }
    public XexProfileInfo XexInfo { get; set; } = new();
    public List<ImportLibraryProfile> Imports { get; set; } = [];
    public List<ApiDiscovery> ApiDiscoveries { get; set; } = [];
    public List<string> UnimplementedApis { get; set; } = [];
    public Dictionary<string, string> MemoryRequirements { get; set; } = new();
    public List<string> MountedDevices { get; set; } = [];
    public GraphicsAudioProfile GraphicsAudio { get; set; } = new();
    public List<string> KnownProblems { get; set; } = [];
    public List<RuntimeTestRecord> Tests { get; set; } = [];
    public string CompatibilityState { get; set; } = "unknown";
    public string LastReLabReport { get; set; } = "";
}

internal sealed class XexProfileInfo
{
    public ulong FileSize { get; set; }
    public string BaseAddress { get; set; } = "";
    public string EntryPoint { get; set; } = "";
    public string ImageSize { get; set; } = "";
    public string Version { get; set; } = "";
    public string BaseVersion { get; set; } = "";
    public string DefaultStackSize { get; set; } = "";
    public string DefaultHeapSize { get; set; } = "";
    public ushort EncryptionType { get; set; }
    public ushort CompressionType { get; set; }
}

internal sealed class ImportLibraryProfile
{
    public string Name { get; set; } = "";
    public List<string> Ordinals { get; set; } = [];
}

internal sealed class ApiDiscovery
{
    public string Module { get; set; } = "";
    public string Ordinal { get; set; } = "";
    public string Name { get; set; } = "";
    public string Signature { get; set; } = "";
    public ApiConfidence Confidence { get; set; }
    public string SamplePc { get; set; } = "";
    public string SampleLr { get; set; } = "";
    public string Notes { get; set; } = "";
    public string EvidenceReport { get; set; } = "";
}

internal sealed class SharedApiKnowledge
{
    public string Module { get; set; } = "";
    public string Ordinal { get; set; } = "";
    public string Name { get; set; } = "";
    public string Signature { get; set; } = "";
    public ApiConfidence Confidence { get; set; }
    public List<string> ValidatedTitleIds { get; set; } = [];
    public List<string> EvidenceReports { get; set; } = [];
}

internal sealed class RuntimeTestRecord
{
    public DateTimeOffset TimestampUtc { get; set; }
    public string State { get; set; } = "";
    public uint StopReason { get; set; }
    public string Detail { get; set; } = "";
    public ulong Steps { get; set; }
    public string LastPc { get; set; } = "";
    public int FramesPresented { get; set; }
    public string ReLabReportPath { get; set; } = "";
}

internal sealed class GraphicsAudioProfile
{
    public bool WindowOpened { get; set; }
    public string Resolution { get; set; } = "";
    public int FramesPresented { get; set; }
    public List<string> AudioFeaturesObserved { get; set; } = [];
}

internal enum ApiConfidence : byte
{
    Unknown = 0,
    WeakHypothesis = 1,
    ProbableHypothesis = 2,
    Confirmed = 3
}

internal sealed class ReLabApiEntry
{
    public string? Module { get; set; }
    public string? Ordinal { get; set; }
    public string? Name { get; set; }
    public string? Signature { get; set; }
    public ApiConfidence Confidence { get; set; }
    public string? Pc { get; set; }
    public string? Lr { get; set; }
    public string? Notes { get; set; }
}

internal sealed class ReLabReport
{
    public List<ReLabApiEntry> ApiDiscoveries { get; set; } = [];
    public List<string> GraphicsImports { get; set; } = [];
    public List<ReLabExecutionEntry> ExecutionTrace { get; set; } = [];
    public List<ReLabGpuEvent> GpuDiagnostics { get; set; } = [];
}

internal sealed class ReLabExecutionEntry
{
    public uint ThreadId { get; set; }
    public string Pc { get; set; } = "";
    public string Lr { get; set; } = "";
    public string Target { get; set; } = "";
    public string Module { get; set; } = "";
}

internal sealed class ReLabGpuEvent
{
    public string Type { get; set; } = "";
    public uint ThreadId { get; set; }
    public string Pc { get; set; } = "";
    public string Lr { get; set; } = "";
    public string Address { get; set; } = "";
    public string Value { get; set; } = "";
    public string Arg0 { get; set; } = "";
    public string Arg1 { get; set; } = "";
}
