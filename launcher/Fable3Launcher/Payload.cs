using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Security.Cryptography;

namespace Fable3Launcher;

/// <summary>
/// The files the launcher carries (embedded by launcher\make-payload.ps1):
///   payload/src.zip  project files: CMakeLists.txt, manifest, switch tables, src\, include\,
///                    thirdparty\ (FFmpeg subset, SIMDe, FSR 3.1 / XeSS headers and runtimes)
///   payload/sdk.zip  the ReXGlue codegen tool (rexglue.exe + rexruntime.dll)
/// Neither contains anything taken from the game.
/// </summary>
public static class Payload
{
    private const string SrcResource = "payload/src.zip";
    private const string SdkResource = "payload/sdk.zip";

    public static bool IsPresent =>
        Assembly.GetExecutingAssembly().GetManifestResourceInfo(SrcResource) != null &&
        Assembly.GetExecutingAssembly().GetManifestResourceInfo(SdkResource) != null;

    private static readonly Lazy<string> VersionLazy = new(() =>
    {
        if (!IsPresent) return "none";
        using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        foreach (string name in new[] { SrcResource, SdkResource })
        {
            using Stream stream = Open(name);
            byte[] buffer = new byte[1 << 20];
            int read;
            while ((read = stream.Read(buffer, 0, buffer.Length)) > 0) sha.AppendData(buffer, 0, read);
        }
        return Convert.ToHexString(sha.GetHashAndReset()).ToLowerInvariant()[..16];
    });

    /// <summary>Short hash of both payload archives; a new launcher release changes it.</summary>
    public static string Version => VersionLazy.Value;

    private static Stream Open(string name) =>
        Assembly.GetExecutingAssembly().GetManifestResourceStream(name)
        ?? throw new InvalidOperationException("This launcher build has no payload. Build it with launcher\\build-launcher.cmd.");

    /// <summary>Unpacks the project files, keeping an existing build folder (out\) for incremental rebuilds.</summary>
    public static void ExtractSources(string srcDir)
    {
        Directory.CreateDirectory(srcDir);
        foreach (string entry in Directory.EnumerateFileSystemEntries(srcDir))
        {
            string name = Path.GetFileName(entry);
            if (name.Equals("out", StringComparison.OrdinalIgnoreCase) ||
                name.Equals("generated", StringComparison.OrdinalIgnoreCase)) continue;
            if (Directory.Exists(entry)) Directory.Delete(entry, true); else File.Delete(entry);
        }
        using var zip = new ZipArchive(Open(SrcResource), ZipArchiveMode.Read);
        zip.ExtractToDirectory(srcDir, overwriteFiles: true);
        // Zip entries keep the packager's local time with no time zone, so on a PC
        // whose clock is behind they land in the future. CMake then regenerates
        // build.ninja forever ("still dirty after 100 tries"). Stamp them now,
        // which also makes the next build pick up every changed project file.
        TouchFiles(srcDir, onlyFuture: false, skipDirs: new[] { "out", "generated" });
    }

    private static void TouchFiles(string dir, bool onlyFuture, string[]? skipDirs = null)
    {
        DateTime now = DateTime.UtcNow;
        foreach (string sub in Directory.EnumerateDirectories(dir))
        {
            if (skipDirs != null && skipDirs.Contains(Path.GetFileName(sub), StringComparer.OrdinalIgnoreCase)) continue;
            TouchFiles(sub, onlyFuture);
        }
        foreach (string file in Directory.EnumerateFiles(dir))
        {
            if (!onlyFuture || File.GetLastWriteTimeUtc(file) > now) File.SetLastWriteTimeUtc(file, now);
        }
    }

    /// <summary>Unpacks the SDK unless this payload's SDK is already there.</summary>
    public static void ExtractSdk(string sdkDir)
    {
        string stamp = Path.Combine(sdkDir, "payload.stamp");
        if (File.Exists(stamp) && File.ReadAllText(stamp) == Version) return;
        if (Directory.Exists(sdkDir)) Directory.Delete(sdkDir, true);
        using var zip = new ZipArchive(Open(SdkResource), ZipArchiveMode.Read);
        zip.ExtractToDirectory(sdkDir);
        // The SDK's CMake package is a CMake input too: no file may be in the future.
        TouchFiles(sdkDir, onlyFuture: true);
        File.WriteAllText(stamp, Version);
    }
}
