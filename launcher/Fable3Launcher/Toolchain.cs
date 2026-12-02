using System.Diagnostics;
using System.IO;
using System.Text.RegularExpressions;

namespace Fable3Launcher;

/// <summary>
/// The compilers and build tools needed to compile the recompiled game, and
/// where to get each one. Versions match what the bundled SDK was built with:
/// clang 22 and the MSVC 14.52 STL (static libraries built with a newer MSVC
/// cannot be linked by an older one).
/// </summary>
public sealed class Toolchain
{
    public static readonly Version MinMsvc = new(14, 52);
    public const int MinClangMajor = 22;

    public const string VsBootstrapperUrl = "https://aka.ms/vs/18/stable/vs_buildtools.exe";
    public const string LlvmVersion = "22.1.8";
    public static readonly string LlvmUrl =
        $"https://github.com/llvm/llvm-project/releases/download/llvmorg-{LlvmVersion}/LLVM-{LlvmVersion}-win64.exe";
    public const string CmakeVersion = "4.4.2";
    public static readonly string CmakeUrl =
        $"https://github.com/Kitware/CMake/releases/download/v{CmakeVersion}/cmake-{CmakeVersion}-windows-x86_64.zip";
    public const string NinjaUrl = "https://github.com/ninja-build/ninja/releases/download/v1.13.1/ninja-win.zip";

    /// <summary>vcvars64.bat of a Visual Studio with MSVC &gt;= MinMsvc and a Windows SDK, or null.</summary>
    public string? VcVars { get; private set; }
    /// <summary>Build Tools 2026 install too old to use (updated instead of installed fresh).</summary>
    public string? OutdatedBuildTools { get; private set; }
    public string? MsvcVersion { get; private set; }
    public bool HasWindowsSdk { get; private set; }
    public string? ClangDir { get; private set; }
    public string? CmakeExe { get; private set; }
    public string? NinjaExe { get; private set; }

    public bool VisualStudioOk => VcVars != null && HasWindowsSdk;
    public bool IsComplete => VisualStudioOk && ClangDir != null && CmakeExe != null && NinjaExe != null;

    public static Toolchain Detect(GameLayout layout)
    {
        var t = new Toolchain();
        t.DetectVisualStudio();
        t.HasWindowsSdk = HasKernel32Lib();
        foreach (string dir in new[]
                 {
                     Path.Combine(layout.ToolsDir, "llvm", "bin"),
                     Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "LLVM", "bin"),
                 })
        {
            if (ClangMajor(Path.Combine(dir, "clang.exe")) >= MinClangMajor)
            {
                t.ClangDir = dir;
                break;
            }
        }
        string cmake = Path.Combine(layout.ToolsDir, "cmake", "bin", "cmake.exe");
        if (File.Exists(cmake)) t.CmakeExe = cmake;
        string ninja = Path.Combine(layout.ToolsDir, "ninja", "ninja.exe");
        if (File.Exists(ninja)) t.NinjaExe = ninja;
        return t;
    }

    private void DetectVisualStudio()
    {
        string vswhere = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86),
                                      "Microsoft Visual Studio", "Installer", "vswhere.exe");
        if (!File.Exists(vswhere)) return;
        string output = Run(vswhere, "-all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 " +
                                     "-property installationPath");
        Version? best = null;
        foreach (string path in output.Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
        {
            string versionFile = Path.Combine(path, "VC", "Auxiliary", "Build", "Microsoft.VCToolsVersion.default.txt");
            string vcvars = Path.Combine(path, "VC", "Auxiliary", "Build", "vcvars64.bat");
            if (!File.Exists(versionFile) || !File.Exists(vcvars)) continue;
            if (!Version.TryParse(File.ReadAllText(versionFile).Trim(), out Version? version)) continue;
            if (version >= MinMsvc && (best == null || version > best))
            {
                best = version;
                VcVars = vcvars;
                MsvcVersion = version.ToString();
            }
            else if (version < MinMsvc && path.Contains(Path.Combine("18", "BuildTools"), StringComparison.OrdinalIgnoreCase))
            {
                OutdatedBuildTools = path;
            }
        }
    }

    private static bool HasKernel32Lib()
    {
        string lib = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86),
                                  "Windows Kits", "10", "Lib");
        return Directory.Exists(lib) && Directory.EnumerateDirectories(lib, "10.*")
            .Any(d => File.Exists(Path.Combine(d, "um", "x64", "kernel32.lib")));
    }

    private static int ClangMajor(string clang)
    {
        if (!File.Exists(clang)) return 0;
        Match m = Regex.Match(Run(clang, "--version"), @"clang version (\d+)\.");
        return m.Success ? int.Parse(m.Groups[1].Value) : 0;
    }

    private static string Run(string exe, string arguments)
    {
        try
        {
            var start = new ProcessStartInfo(exe, arguments)
            {
                UseShellExecute = false, RedirectStandardOutput = true, CreateNoWindow = true,
            };
            using Process p = Process.Start(start)!;
            string output = p.StandardOutput.ReadToEnd();
            p.WaitForExit();
            return output;
        }
        catch (Exception)
        {
            return "";
        }
    }
}
