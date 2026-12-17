using System.IO;
using System.Security.Cryptography;

namespace Fable3Launcher;

/// <summary>
/// Everything lives next to Fable3Launcher.exe:
///   game\                      the player's extracted disc (never distributed)
///   recomp\tools\              CMake, Ninja (and LLVM, unless installed system-wide)
///   recomp\sdk\                the ReXGlue codegen tool (from the launcher payload)
///   recomp\src\                project files (from the launcher payload); the code
///                              generated from default.xex goes to recomp\src\generated\default
///                              and the build to recomp\src\out\build\native
/// The recompiled game is generated and compiled on the player's machine from
/// their own default.xex; no game code is ever downloaded.
/// </summary>
public sealed class GameLayout
{
    // Fable III (World), title 4D5308D6, version 0.0.0.3. Must match tools/check_game.py.
    public const string ExpectedXexSha256 = "fc725386570788ee08b72a3bff06cf8227c17922e322fe45860348dda31ddd54";

    public string Root { get; } = AppContext.BaseDirectory.TrimEnd(Path.DirectorySeparatorChar);
    public string GameDir => Path.Combine(Root, "game");
    public string XexPath => Path.Combine(GameDir, "default.xex");
    public string RecompDir => Path.Combine(Root, "recomp");
    public string ToolsDir => Path.Combine(RecompDir, "tools");
    public string DownloadsDir => Path.Combine(RecompDir, "downloads");
    public string SdkDir => Path.Combine(RecompDir, "sdk");
    public string SrcDir => Path.Combine(RecompDir, "src");
    public string BuildDir => Path.Combine(SrcDir, "out", "build", "native");
    public string ExePath => Path.Combine(BuildDir, "fable3.exe");
    /// <summary>Video settings, shared with the game's F2 menu.</summary>
    public string GameIniPath => Path.Combine(BuildDir, "fable3.ini");
    /// <summary>Keyboard and mouse settings the launcher writes for the game.</summary>
    public string InputIniPath => Path.Combine(BuildDir, "fable3_input.ini");
    public string GameLogPath => Path.Combine(BuildDir, "fable3.log");
    /// <summary>Build folder of the launchers before 0.8.5 (emulator-based runtime), removed after a native build.</summary>
    public string LegacyBuildDir => Path.Combine(SrcDir, "out", "build", "win-amd64-release");
    public string BuildLogPath => Path.Combine(RecompDir, "build.log");
    /// <summary>Written after a successful build: payload hash + default.xex hash.</summary>
    public string BuildStampPath => Path.Combine(RecompDir, "native.stamp");

    public bool HasGameFiles => File.Exists(XexPath) && Directory.Exists(Path.Combine(GameDir, "data"));

    public static string Sha256Of(string path)
    {
        using var stream = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
    }

    /// <summary>Null when the game files are present and the right version.</summary>
    public string? CheckGameFiles()
    {
        if (!HasGameFiles) return "No game files yet. Extract them from your Fable III disc image.";
        return Sha256Of(XexPath) == ExpectedXexSha256
            ? null
            : "game\\default.xex is a different version of Fable III, which this recomp does not support.";
    }

    /// <summary>The stamp a build made from the current payload and game must carry.</summary>
    public string ExpectedBuildStamp() => $"{Payload.Version}\n{ExpectedXexSha256}";

    /// <summary>True when fable3.exe exists and was built by this launcher version.</summary>
    public bool IsGameBuilt =>
        File.Exists(ExePath) && File.Exists(BuildStampPath) &&
        File.ReadAllText(BuildStampPath) == ExpectedBuildStamp();
}
