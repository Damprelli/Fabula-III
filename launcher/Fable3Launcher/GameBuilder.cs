using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.RegularExpressions;

namespace Fable3Launcher;

/// <summary>
/// Recompiles the game on this machine:
///   1. unpack the project files and the codegen tool from the launcher payload;
///   2. rexglue codegen: game\default.xex + fable_3_manifest.toml -> generated\default (C++);
///   3. cmake (Ninja + clang) configure and build of the native runtime + generated code -> fable3.exe.
/// All output goes to recomp\build.log.
/// </summary>
public sealed class GameBuilder
{
    private static readonly Regex NinjaStep = new(@"^\[(\d+)/(\d+)\]", RegexOptions.Compiled);

    private readonly GameLayout _layout;
    private readonly Toolchain _tools;
    private readonly Action<string, double, string> _progress;  // phase, fraction (-1 = busy), detail
    private StreamWriter? _log;

    public GameBuilder(GameLayout layout, Toolchain tools, Action<string, double, string> progress)
    {
        _layout = layout;
        _tools = tools;
        _progress = progress;
    }

    public async Task BuildAsync(CancellationToken cancel)
    {
        Directory.CreateDirectory(_layout.RecompDir);
        File.Delete(_layout.BuildStampPath);
        await using var log = new StreamWriter(_layout.BuildLogPath, append: false, Encoding.UTF8) { AutoFlush = true };
        _log = log;
        Log($"Fable III Recompiled native build, payload {Payload.Version}, {DateTime.Now:yyyy-MM-dd HH:mm:ss}");

        _progress("Preparing the project…", -1, "Unpacking the codegen tool and project files.");
        await Task.Run(() =>
        {
            Payload.ExtractSdk(_layout.SdkDir);
            Payload.ExtractSources(_layout.SrcDir);
            PointManifestAtGame();
        }, cancel);

        Dictionary<string, string> env = await Task.Run(CaptureBuildEnvironment, cancel);
        string cmake = _tools.CmakeExe!;

        // rexglue keeps its own fingerprint of the inputs: an up-to-date generated\default is not rewritten.
        _progress("Generating C++ from default.xex…", -1, "rexglue codegen (about 5 to 15 minutes)");
        await RunAsync(Path.Combine(_layout.SdkDir, "bin", "rexglue.exe"), "codegen fable_3_manifest.toml", env, cancel);

        _progress("Configuring the build…", -1, "cmake");
        string clang = Path.Combine(_tools.ClangDir!, "clang.exe").Replace('\\', '/');
        string clangxx = Path.Combine(_tools.ClangDir!, "clang++.exe").Replace('\\', '/');
        await RunAsync(cmake,
            $"-S . -B \"{_layout.BuildDir}\" -G Ninja -DCMAKE_BUILD_TYPE=Release " +
            $"\"-DCMAKE_C_COMPILER={clang}\" \"-DCMAKE_CXX_COMPILER={clangxx}\" " +
            $"\"-DCMAKE_MAKE_PROGRAM={_tools.NinjaExe!.Replace('\\', '/')}\"", env, cancel);

        int jobs = ParallelJobs();
        Log($"Compiling with {jobs} parallel jobs.");
        _progress("Compiling the game…", 0, "Starting…");
        var started = Stopwatch.StartNew();
        await RunAsync(cmake, $"--build \"{_layout.BuildDir}\" -j {jobs}", env, cancel, line =>
        {
            Match m = NinjaStep.Match(line);
            if (!m.Success) return;
            int step = int.Parse(m.Groups[1].Value), total = int.Parse(m.Groups[2].Value);
            _progress("Compiling the game…", (double)step / total,
                      $"Step {step} of {total}   ·   {started.Elapsed:h\\:mm\\:ss} elapsed");
        });

        if (!File.Exists(_layout.ExePath))
            throw new InvalidOperationException("The build finished but fable3.exe is missing. See recomp\\build.log.");
        CopyUpscalerRuntimes();
        File.WriteAllText(_layout.BuildStampPath, _layout.ExpectedBuildStamp());
        RemoveLegacyBuild();
        Log($"Done in {started.Elapsed:h\\:mm\\:ss}.");
    }

    /// <summary>AMD FSR 3.1 and Intel XeSS DLLs next to fable3.exe (the build copies them too).</summary>
    private void CopyUpscalerRuntimes()
    {
        foreach (string rel in new[] { @"thirdparty\fidelityfx\bin\amd_fidelityfx_loader_dx12.dll",
                                       @"thirdparty\fidelityfx\bin\amd_fidelityfx_upscaler_dx12.dll",
                                       @"thirdparty\xess\bin\libxess.dll" })
        {
            string from = Path.Combine(_layout.SrcDir, rel), to = Path.Combine(_layout.BuildDir, Path.GetFileName(rel));
            if (File.Exists(from) && (!File.Exists(to) || new FileInfo(to).Length != new FileInfo(from).Length))
                File.Copy(from, to, overwrite: true);
        }
    }

    /// <summary>The build of the launchers before 0.8.5 (several GB) is no longer used.</summary>
    private void RemoveLegacyBuild()
    {
        try
        {
            if (Directory.Exists(_layout.LegacyBuildDir))
            {
                Directory.Delete(_layout.LegacyBuildDir, true);
                Log("Removed the old build folder (out\\build\\win-amd64-release).");
            }
            string oldStamp = Path.Combine(_layout.RecompDir, "build.stamp");
            if (File.Exists(oldStamp)) File.Delete(oldStamp);
        }
        catch (Exception ex)
        {
            Log("Could not remove the old build folder: " + ex.Message);
        }
    }

    /// <summary>The manifest names game\default.xex relative to the repository; point it at this install's game folder.</summary>
    private void PointManifestAtGame()
    {
        string manifest = Path.Combine(_layout.SrcDir, "fable_3_manifest.toml");
        string text = File.ReadAllText(manifest);
        string gameDir = _layout.GameDir.Replace('\\', '/');
        text = text.Replace("game_root = \"game\"", $"game_root = '{gameDir}'")
                   .Replace("file_path = \"game/default.xex\"", $"file_path = '{gameDir}/default.xex'");
        if (!text.Contains($"'{gameDir}/default.xex'"))
            throw new InvalidDataException("Unexpected fable_3_manifest.toml layout in the launcher payload.");
        File.WriteAllText(manifest, text);
    }

    /// <summary>Environment of a Visual Studio x64 developer prompt, plus clang, CMake and Ninja on PATH.</summary>
    private Dictionary<string, string> CaptureBuildEnvironment()
    {
        var start = new ProcessStartInfo("cmd.exe", $"/s /c \"\"{_tools.VcVars}\" >nul 2>&1 && set\"")
        {
            UseShellExecute = false, RedirectStandardOutput = true, CreateNoWindow = true,
        };
        using Process p = Process.Start(start)!;
        string output = p.StandardOutput.ReadToEnd();
        p.WaitForExit();
        var env = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (string line in output.Split('\n'))
        {
            int eq = line.IndexOf('=');
            if (eq > 0) env[line[..eq]] = line[(eq + 1)..].TrimEnd('\r');
        }
        if (!env.ContainsKey("VCToolsInstallDir"))
            throw new InvalidOperationException("Could not set up the Visual Studio build environment (vcvars64.bat failed).");
        env["PATH"] = string.Join(';', _tools.ClangDir!, Path.GetDirectoryName(_tools.CmakeExe)!,
                                  Path.GetDirectoryName(_tools.NinjaExe)!, env.GetValueOrDefault("PATH", ""));
        return env;
    }

    /// <summary>One clang job per core, but at most one per ~3 GB of RAM: the generated files are large.</summary>
    private static int ParallelJobs()
    {
        long ramGb = GC.GetGCMemoryInfo().TotalAvailableMemoryBytes / (1L << 30);
        return (int)Math.Clamp(Math.Min(Environment.ProcessorCount, ramGb / 3), 1, 64);
    }

    private async Task RunAsync(string exe, string arguments, Dictionary<string, string> env,
                                CancellationToken cancel, Action<string>? onLine = null)
    {
        Log($"> {Path.GetFileName(exe)} {arguments}");
        var start = new ProcessStartInfo(exe, arguments)
        {
            WorkingDirectory = _layout.SrcDir,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true,
        };
        start.Environment.Clear();
        foreach (var (key, value) in env) start.Environment[key] = value;

        using var process = new Process { StartInfo = start };
        string lastLine = "";
        void Handle(string? line)
        {
            if (line == null) return;
            Log(line);
            lastLine = line;
            onLine?.Invoke(line);
        }
        process.OutputDataReceived += (_, e) => Handle(e.Data);
        process.ErrorDataReceived += (_, e) => Handle(e.Data);
        process.Start();
        process.BeginOutputReadLine();
        process.BeginErrorReadLine();
        try
        {
            await process.WaitForExitAsync(cancel);
        }
        catch (OperationCanceledException)
        {
            try { process.Kill(entireProcessTree: true); } catch (InvalidOperationException) { }
            throw;
        }
        process.WaitForExit();  // flush the async output readers
        if (process.ExitCode != 0)
            throw new InvalidOperationException(
                $"{Path.GetFileName(exe)} failed (exit code {process.ExitCode}). See recomp\\build.log.\n{lastLine}");
    }

    private void Log(string line)
    {
        lock (this) _log?.WriteLine(line);
    }
}
