using System.IO;
using System.Text.Json;

namespace Fable3Launcher;

/// <summary>
/// Launcher options, stored in launcher_settings.json next to the launcher and
/// passed to fable_3.exe as command-line flags (they override fable_3.toml).
/// </summary>
public sealed class LauncherSettings
{
    public bool Fullscreen { get; set; } = true;
    public bool ExclusiveFullscreen { get; set; }
    public bool VSync { get; set; } = true;
    /// <summary>anisotropic_override: -1 game default, 0 off, 1..5 = 1x, 2x, 4x, 8x, 16x.</summary>
    public int Anisotropic { get; set; } = -1;
    /// <summary>Where saves go: "documents" (Documents\fable_3), "portable" (saves\ next to the launcher) or "custom".</summary>
    public string SaveMode { get; set; } = "documents";
    public string? CustomSavePath { get; set; }

    private static string FilePath => Path.Combine(AppContext.BaseDirectory, "launcher_settings.json");
    private static readonly JsonSerializerOptions Json = new() { WriteIndented = true };

    public static LauncherSettings Load()
    {
        try
        {
            if (File.Exists(FilePath))
                return JsonSerializer.Deserialize<LauncherSettings>(File.ReadAllText(FilePath)) ?? new();
        }
        catch (Exception)
        {
            // A broken settings file falls back to the defaults.
        }
        return new();
    }

    public void Save() => File.WriteAllText(FilePath, JsonSerializer.Serialize(this, Json));

    /// <summary>The runtime's default user-data folder (saves, profile, shader cache).</summary>
    public static string DocumentsSaveRoot =>
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "fable_3");

    public static string PortableSaveRoot(GameLayout layout) => Path.Combine(layout.Root, "saves");

    /// <summary>The folder the game keeps its saves in with these settings.</summary>
    public string SaveRoot(GameLayout layout) => SaveMode switch
    {
        "portable" => PortableSaveRoot(layout),
        "custom" when !string.IsNullOrWhiteSpace(CustomSavePath) => CustomSavePath!,
        _ => DocumentsSaveRoot,
    };

    public IEnumerable<string> ToArguments(GameLayout layout)
    {
        yield return $"--fullscreen={Bool(Fullscreen)}";
        yield return $"--fullscreen_exclusive={Bool(Fullscreen && ExclusiveFullscreen)}";
        yield return $"--vsync={Bool(VSync)}";
        yield return $"--anisotropic_override={Anisotropic}";
        if (SaveMode != "documents") yield return $"--user_data_root={SaveRoot(layout)}";
    }

    private static string Bool(bool value) => value ? "true" : "false";
}
