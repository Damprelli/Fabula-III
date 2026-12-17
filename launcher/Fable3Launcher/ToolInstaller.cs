using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Net.Http;

namespace Fable3Launcher;

/// <summary>
/// Downloads and installs the missing build tools.
/// CMake and Ninja are portable zips unpacked into recomp\tools (no admin).
/// LLVM and the Visual Studio Build Tools use their official installers, which
/// ask for administrator rights (one UAC prompt each).
/// </summary>
public sealed class ToolInstaller
{
    private readonly GameLayout _layout;
    private readonly Action<string, double, string> _progress;  // phase, fraction (-1 = busy), detail
    private static readonly HttpClient Http = CreateClient();

    public ToolInstaller(GameLayout layout, Action<string, double, string> progress)
    {
        _layout = layout;
        _progress = progress;
    }

    private static HttpClient CreateClient()
    {
        var client = new HttpClient { Timeout = TimeSpan.FromHours(2) };
        client.DefaultRequestHeaders.UserAgent.ParseAdd("Fable3RecompiledLauncher/1.0");
        return client;
    }

    public async Task InstallMissingAsync(Toolchain tools, CancellationToken cancel)
    {
        Directory.CreateDirectory(_layout.ToolsDir);
        Directory.CreateDirectory(_layout.DownloadsDir);

        if (tools.CmakeExe == null)
        {
            string zip = await DownloadAsync(Toolchain.CmakeUrl, "CMake", cancel);
            _progress("Unpacking CMake…", -1, "");
            string temp = Path.Combine(_layout.ToolsDir, "cmake.tmp");
            if (Directory.Exists(temp)) Directory.Delete(temp, true);
            await Task.Run(() => ZipFile.ExtractToDirectory(zip, temp), cancel);
            string inner = Directory.GetDirectories(temp).Single();
            string target = Path.Combine(_layout.ToolsDir, "cmake");
            if (Directory.Exists(target)) Directory.Delete(target, true);
            await MoveWithRetryAsync(inner, target, cancel);
            try { Directory.Delete(temp, true); } catch (IOException) { } catch (UnauthorizedAccessException) { }
        }

        if (tools.NinjaExe == null)
        {
            string zip = await DownloadAsync(Toolchain.NinjaUrl, "Ninja", cancel);
            string target = Path.Combine(_layout.ToolsDir, "ninja");
            Directory.CreateDirectory(target);
            await Task.Run(() => ZipFile.ExtractToDirectory(zip, target, overwriteFiles: true), cancel);
        }

        if (tools.ClangDir == null)
        {
            string setup = await DownloadAsync(Toolchain.LlvmUrl, "LLVM", cancel);
            _progress("Installing LLVM…", -1, "Approve the administrator prompt to continue.");
            // NSIS: /D must be the last argument and is never quoted.
            int code = await RunElevatedAsync(setup, $"/S /D={Path.Combine(_layout.ToolsDir, "llvm")}", cancel);
            if (code != 0) throw new InvalidOperationException($"The LLVM installer failed (exit code {code}).");
        }

        if (!tools.VisualStudioOk)
        {
            string setup = await DownloadAsync(Toolchain.VsBootstrapperUrl, "Visual Studio Build Tools", cancel);
            const string components = "--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended";
            if (tools.OutdatedBuildTools != null)
            {
                _progress("Updating Visual Studio Build Tools…", -1,
                          "This downloads several GB and can take a while. Approve the administrator prompt.");
                await RunVsInstallerAsync(setup,
                    $"update --installPath \"{tools.OutdatedBuildTools}\" --passive --wait --norestart", cancel);
                await RunVsInstallerAsync(setup,
                    $"modify --installPath \"{tools.OutdatedBuildTools}\" {components} --passive --wait --norestart", cancel);
            }
            else
            {
                _progress("Installing Visual Studio Build Tools…", -1,
                          "This downloads several GB and can take a while. Approve the administrator prompt.");
                await RunVsInstallerAsync(setup, $"{components} --passive --wait --norestart", cancel);
            }
        }
    }

    private async Task RunVsInstallerAsync(string setup, string arguments, CancellationToken cancel)
    {
        int code = await RunElevatedAsync(setup, arguments, cancel);
        // 3010 / 1641: success, a restart is recommended.
        if (code != 0 && code != 3010 && code != 1641)
            throw new InvalidOperationException($"The Visual Studio Build Tools installer failed (exit code {code}).");
    }

    private async Task<string> DownloadAsync(string url, string name, CancellationToken cancel)
    {
        string file = Path.Combine(_layout.DownloadsDir, Path.GetFileName(new Uri(url).LocalPath));
        string partial = file + ".part";
        if (File.Exists(file)) return file;
        _progress($"Downloading {name}…", 0, url);
        using HttpResponseMessage response = await Http.GetAsync(url, HttpCompletionOption.ResponseHeadersRead, cancel);
        response.EnsureSuccessStatusCode();
        long? total = response.Content.Headers.ContentLength;
        await using (Stream input = await response.Content.ReadAsStreamAsync(cancel))
        await using (var output = new FileStream(partial, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20, true))
        {
            byte[] buffer = new byte[1 << 20];
            long done = 0;
            long lastUi = 0;
            int read;
            while ((read = await input.ReadAsync(buffer, cancel)) > 0)
            {
                await output.WriteAsync(buffer.AsMemory(0, read), cancel);
                done += read;
                long now = Environment.TickCount64;
                if (now - lastUi > 150)
                {
                    lastUi = now;
                    _progress($"Downloading {name}…", total is > 0 ? (double)done / total.Value : -1,
                              total is > 0 ? $"{Mb(done)} of {Mb(total.Value)}" : Mb(done));
                }
            }
        }
        File.Move(partial, file, overwrite: true);
        return file;
    }

    private static async Task<int> RunElevatedAsync(string exe, string arguments, CancellationToken cancel)
    {
        var start = new ProcessStartInfo(exe, arguments) { UseShellExecute = true, Verb = "runas" };
        Process process;
        try
        {
            process = Process.Start(start) ?? throw new InvalidOperationException($"Could not start {exe}.");
        }
        catch (Win32Exception ex) when (ex.NativeErrorCode == 1223)
        {
            throw new OperationCanceledException("The administrator prompt was declined.");
        }
        using (process)
        {
            await process.WaitForExitAsync(cancel);
            return process.ExitCode;
        }
    }

    private static string Mb(long bytes) => $"{bytes / 1048576.0:0} MB";

    /// <summary>
    /// Antivirus scanners hold freshly unpacked executables for a few seconds, which makes the
    /// move fail with "access denied": retry for up to half a minute.
    /// </summary>
    private static async Task MoveWithRetryAsync(string from, string to, CancellationToken cancel)
    {
        for (int attempt = 1; ; attempt++)
        {
            try
            {
                Directory.Move(from, to);
                return;
            }
            catch (Exception ex) when (attempt < 30 && ex is IOException or UnauthorizedAccessException)
            {
                await Task.Delay(1000, cancel);
            }
        }
    }
}
