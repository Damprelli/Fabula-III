using System.IO;
using System.Text.Json;

namespace Fable3Launcher;

/// <summary>
/// Launcher options, stored in launcher_settings.json next to the launcher. The video
/// settings live in the game's own fable3.ini (GameIni); the controls are written to
/// fable3_input.ini for the game when it starts.
/// </summary>
public sealed class LauncherSettings
{
    /// <summary>Display choices of the launchers before 0.8.5, the defaults for a new fable3.ini.</summary>
    public bool Fullscreen { get; set; } = true;
    public bool VSync { get; set; } = true;
    /// <summary>Opening the launcher (or its shortcut, or RecompLauncher's Play) starts the game without the window.</summary>
    public bool PlayDirect { get; set; }
    /// <summary>Where saves go: "documents" (Documents\fable_3), "portable" (saves\ next to the launcher) or "custom".</summary>
    public string SaveMode { get; set; } = "documents";
    public string? CustomSavePath { get; set; }

    /// <summary>Brazilian Portuguese text in the English language slot (Translation.cs).</summary>
    public bool PtBrTranslation { get; set; }

    // ------------------------------------------------------------- controls
    /// <summary>mnk_mode: the keyboard and mouse act as a controller (merged with a real one).</summary>
    public bool KeyboardMouse { get; set; }
    /// <summary>mnk_mouse: the mouse moves the camera (right stick).</summary>
    public bool MouseCamera { get; set; } = true;
    public double MouseSensitivity { get; set; } = 1.0;
    /// <summary>Changed bindings: keybind cvar suffix (a, lstick_up, ...) to keys ("W", "E,Space", "LMB").</summary>
    public Dictionary<string, string> KeyBinds { get; set; } = new();

    public sealed record Bind(string Key, string Button, string Action, string Default);

    /// <summary>Every controller input, with the launcher's keyboard defaults for Fable III.</summary>
    public static readonly Bind[] Binds =
    {
        new("lstick_up", "Left stick up", "Move forward", "W"),
        new("lstick_down", "Left stick down", "Move back", "S"),
        new("lstick_left", "Left stick left", "Move left", "A"),
        new("lstick_right", "Left stick right", "Move right", "D"),
        new("a", "A", "Interact, roll, confirm", "E,Space"),
        new("b", "B", "Magic, cancel", "Q,Backspace"),
        new("x", "X", "Melee attack", "LMB"),
        new("y", "Y", "Ranged attack", "RMB"),
        new("left_trigger", "Left trigger", "", "R"),
        new("right_trigger", "Right trigger", "", "Shift"),
        new("left_shoulder", "Left bumper", "", "Z"),
        new("right_shoulder", "Right bumper", "", "C"),
        new("rstick_up", "Right stick up", "Camera", "Up"),
        new("rstick_down", "Right stick down", "Camera", "Down"),
        new("rstick_left", "Right stick left", "Camera", "Left"),
        new("rstick_right", "Right stick right", "Camera", "Right"),
        new("lstick_press", "Left stick click", "", "V"),
        new("rstick_press", "Right stick click", "", "MMB"),
        new("dpad_up", "D-pad up", "", "1"),
        new("dpad_down", "D-pad down", "", "3"),
        new("dpad_left", "D-pad left", "", "4"),
        new("dpad_right", "D-pad right", "", "2"),
        new("back", "Back", "", "Tab"),
        new("start", "Start", "Sanctuary, pause", "Escape,Return"),
    };

    public string BindValue(Bind bind) =>
        KeyBinds.TryGetValue(bind.Key, out string? value) ? value : bind.Default;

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

    /// <summary>Saves outside Documents\fable_3: the game's NX_SAVEDIR (the title folder inside the save root).</summary>
    public string? SaveDirOverride(GameLayout layout) =>
        SaveMode == "documents" ? null : Path.Combine(SaveRoot(layout), "B13EBABEBABEBABE", "4D5308D6");

    /// <summary>fable3_input.ini: keyboard/mouse switch, mouse camera, sensitivity and every key binding.</summary>
    public void WriteInputFile(GameLayout layout, bool? keyboardOverride = null)
    {
        var lines = new List<string>
        {
            $"mnk {((keyboardOverride ?? KeyboardMouse) ? 1 : 0)}",
            $"mouse_camera {(MouseCamera ? 1 : 0)}",
            "sensitivity " + MouseSensitivity.ToString("0.###", System.Globalization.CultureInfo.InvariantCulture),
        };
        foreach (Bind bind in Binds)
        {
            string value = BindValue(bind);
            lines.Add($"{bind.Key} {(value.Length == 0 ? "None" : value)}");
        }
        Directory.CreateDirectory(Path.GetDirectoryName(layout.InputIniPath)!);
        File.WriteAllLines(layout.InputIniPath, lines);
    }
}
