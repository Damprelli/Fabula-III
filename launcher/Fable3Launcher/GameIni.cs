using System.IO;

namespace Fable3Launcher;

/// <summary>
/// The game's video settings, fable3.ini next to fable3.exe ("key value" per line). The game's
/// F2 menu writes the same file, so the launcher reads it before showing or changing anything.
/// </summary>
public sealed class GameIni
{
    public bool Fullscreen = true;
    public bool VSync = true;
    /// <summary>30 (original) or 60.</summary>
    public int FpsLimit = 60;
    public bool ShowFps;
    /// <summary>Output resolution scale: 1 = 720p, 2 = 1440p, 3 = 2160p.</summary>
    public int ResScale = 1;
    /// <summary>0 off, 1 AMD FSR 3.1, 2 Intel XeSS.</summary>
    public int Upscaler;
    /// <summary>0 Native AA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance.</summary>
    public int UpQuality = 1;

    public static GameIni Load(GameLayout layout, LauncherSettings settings)
    {
        // First run: the display choices of the launchers before 0.8.5.
        var ini = new GameIni { Fullscreen = settings.Fullscreen, VSync = settings.VSync };
        try
        {
            if (!File.Exists(layout.GameIniPath)) return ini;
            foreach (string line in File.ReadAllLines(layout.GameIniPath))
            {
                string[] kv = line.Split(' ', 2, StringSplitOptions.RemoveEmptyEntries);
                if (kv.Length != 2 || !int.TryParse(kv[1], out int v)) continue;
                switch (kv[0])
                {
                    case "display": ini.Fullscreen = v == 1; break;
                    case "vsync": ini.VSync = v != 0; break;
                    case "fps": ini.FpsLimit = v == 30 ? 30 : 60; break;
                    case "showfps": ini.ShowFps = v != 0; break;
                    case "resscale": ini.ResScale = Math.Clamp(v, 1, 3); break;
                    case "upscaler": ini.Upscaler = Math.Clamp(v, 0, 2); break;
                    case "upquality": ini.UpQuality = Math.Clamp(v, 0, 4); break;
                }
            }
        }
        catch (IOException)
        {
        }
        return ini;
    }

    public void Save(GameLayout layout)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(layout.GameIniPath)!);
        File.WriteAllText(layout.GameIniPath,
            $"display {(Fullscreen ? 1 : 0)}\nvsync {(VSync ? 1 : 0)}\nfps {FpsLimit}\nshowfps {(ShowFps ? 1 : 0)}\n" +
            $"resscale {ResScale}\nupscaler {Upscaler}\nupquality {UpQuality}\n");
    }

    /// <summary>
    /// RecompLauncher's game settings (recomplauncher.json), given after --play. Unknown or
    /// old options are ignored.
    /// </summary>
    public void ApplyArguments(IEnumerable<string> args)
    {
        foreach (string arg in args)
        {
            int eq = arg.IndexOf('=');
            if (!arg.StartsWith("--", StringComparison.Ordinal) || eq < 0) continue;
            string name = arg[2..eq], value = arg[(eq + 1)..].ToLowerInvariant();
            switch (name)
            {
                case "fullscreen": Fullscreen = value == "true"; break;
                case "vsync": VSync = value == "true"; break;
                case "show_fps_overlay": ShowFps = value == "true"; break;
                case "fps_limit": FpsLimit = value == "30" ? 30 : 60; break;
                case "resolution_scale" when int.TryParse(value, out int s): ResScale = Math.Clamp(s, 1, 3); break;
                case "upscaler":
                    Upscaler = value switch { "fsr" => 1, "xess" => 2, _ => 0 };
                    break;
                case "upscale_quality":
                    UpQuality = value switch
                    {
                        "native" => 0, "balanced" => 2, "performance" => 3, "ultra" => 4, _ => 1,
                    };
                    break;
            }
        }
    }
}
