using System.IO;
using System.Text;

namespace Fable3Launcher;

/// <summary>
/// Window-less setup for RecompLauncher's "prepare" step (recomplauncher.json):
///   Fable3Launcher.exe --setup [--game=&lt;disc image .iso&gt;] [--accept-build-tools-license]
/// Extracts the disc (unless game\ already holds the right version), installs the
/// missing build tools and recompiles the game. Progress goes to stdout and to
/// recomp\setup.log. Exit codes are listed in recomplauncher.json.
/// </summary>
public static class HeadlessSetup
{
    public const int Ok = 0;
    public const int WrongGame = 2;
    public const int LicenseNotAccepted = 3;
    public const int ToolsFailed = 4;
    public const int BuildFailed = 5;
    public const int NoSpace = 6;
    public const int NoGame = 7;

    public static async Task<int> RunAsync(string[] args)
    {
        var layout = new GameLayout();
        Directory.CreateDirectory(layout.RecompDir);
        await using var log = new StreamWriter(Path.Combine(layout.RecompDir, "setup.log"), false, Encoding.UTF8)
            { AutoFlush = true };
        string lastPhase = "";
        void Progress(string phase, double fraction, string detail)
        {
            if (phase == lastPhase && fraction > 0 && fraction < 1) return;  // one line per phase
            lastPhase = phase;
            string line = $"{DateTime.Now:HH:mm:ss} {phase} {detail}".TrimEnd();
            Console.WriteLine(line);
            log.WriteLine(line);
        }
        void Say(string text) => Progress(text, -1, "");

        string? iso = args.FirstOrDefault(a => a.StartsWith("--game=", StringComparison.Ordinal))?[7..];
        bool acceptLicense = args.Contains("--accept-build-tools-license");
        bool ptbr = args.Contains("--ptbr");
        var cancel = CancellationToken.None;

        // 1. Game files
        try
        {
            if (layout.CheckGameFiles() != null)
            {
                if (string.IsNullOrEmpty(iso) || !File.Exists(iso))
                {
                    Say("No game files: pass the Fable III disc image with --game=<file.iso>.");
                    return NoGame;
                }
                await Task.Run(() => GameExtractor.Extract(layout, iso, Progress, cancel));
                Say("Game files installed.");
            }
            else
            {
                Say("Game files already installed and verified.");
            }
        }
        catch (WrongGameVersionException ex)
        {
            Say(ex.Message);
            return WrongGame;
        }
        catch (IOException ex) when (ex.Message.StartsWith("Not enough free space", StringComparison.Ordinal))
        {
            Say(ex.Message);
            return NoSpace;
        }
        catch (InvalidDataException ex)
        {
            Say(ex.Message);
            return WrongGame;
        }

        // 2. Build tools
        Toolchain tools = Toolchain.Detect(layout);
        if (!tools.VisualStudioOk && !acceptLicense)
        {
            Say("Microsoft Visual Studio Build Tools 2026 (C++) are needed and their license was not accepted.");
            return LicenseNotAccepted;
        }
        if (!tools.IsComplete)
        {
            try
            {
                await new ToolInstaller(layout, Progress).InstallMissingAsync(tools, cancel);
            }
            catch (Exception ex)
            {
                Say("Installing the build tools failed: " + ex.Message);
                return ToolsFailed;
            }
            tools = Toolchain.Detect(layout);
            if (!tools.IsComplete)
            {
                Say("The build tools are still incomplete after installing them.");
                return ToolsFailed;
            }
        }
        Say($"Build tools ready (MSVC {tools.MsvcVersion}).");

        // The pt-BR translation option (also kept on for later updates and Play).
        if (ptbr)
        {
            var settings = LauncherSettings.Load();
            settings.PtBrTranslation = true;
            settings.Save();
            try { Translation.Apply(layout, true, Say); }
            catch (Exception ex) { Say("Installing the translation failed: " + ex.Message); }
        }

        // 3. Recompile
        if (layout.IsGameBuilt)
        {
            Say("The game is already recompiled.");
            return Ok;
        }
        try
        {
            await new GameBuilder(layout, tools, Progress).BuildAsync(cancel);
        }
        catch (Exception ex)
        {
            Say("Recompiling failed: " + ex.Message);
            return BuildFailed;
        }
        Say("Done. The game is ready to play.");
        return Ok;
    }
}
