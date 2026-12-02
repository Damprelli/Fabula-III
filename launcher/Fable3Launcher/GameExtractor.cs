using System.IO;

namespace Fable3Launcher;

/// <summary>Extracts the player's Fable III disc image into game\, checking the version first.</summary>
public static class GameExtractor
{
    /// <summary>
    /// Extracts <paramref name="isoPath"/> into layout.GameDir. default.xex goes
    /// first and must be the supported version, or nothing else is written.
    /// On failure or cancel, default.xex is deleted so a partial folder never
    /// reads as installed. progress(phase, fraction, detail).
    /// </summary>
    public static void Extract(GameLayout layout, string isoPath, Action<string, double, string> progress,
                               CancellationToken cancel)
    {
        try
        {
            ExtractCore(layout, isoPath, progress, cancel);
        }
        catch
        {
            try { if (File.Exists(layout.XexPath)) File.Delete(layout.XexPath); } catch (IOException) { }
            throw;
        }
    }

    private static void ExtractCore(GameLayout layout, string isoPath, Action<string, double, string> progress,
                                    CancellationToken cancel)
    {
        using var iso = new XisoReader(isoPath);
        // $SystemUpdate is a console dashboard update; the game never reads it.
        List<XisoFile> files = iso.ListFiles()
            .Where(f => !f.Path.StartsWith("$SystemUpdate\\", StringComparison.OrdinalIgnoreCase))
            .ToList();
        XisoFile xex = files.FirstOrDefault(f => f.Path.Equals("default.xex", StringComparison.OrdinalIgnoreCase))
            ?? throw new InvalidDataException("The disc image has no default.xex; it is not a game disc.");

        long total = files.Sum(f => f.Size);
        Directory.CreateDirectory(layout.GameDir);
        var drive = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(layout.GameDir))!);
        if (drive.AvailableFreeSpace < total)
            throw new IOException($"Not enough free space: {Gb(total)} needed, {Gb(drive.AvailableFreeSpace)} available.");

        long done = 0;
        long lastUi = 0;
        void Report(string phase, string file, long bytes)
        {
            done += bytes;
            long now = Environment.TickCount64;
            if (now - lastUi < 100 && done < total) return;
            lastUi = now;
            progress(phase, total == 0 ? 1 : (double)done / total, $"{file}   ·   {Gb(done)} of {Gb(total)}");
        }

        iso.Extract(xex, layout.XexPath, n => Report("Checking the game version…", xex.Path, n), cancel);
        if (GameLayout.Sha256Of(layout.XexPath) != GameLayout.ExpectedXexSha256)
            throw new WrongGameVersionException();
        foreach (XisoFile file in files)
        {
            if (ReferenceEquals(file, xex)) continue;
            iso.Extract(file, Path.Combine(layout.GameDir, file.Path),
                        n => Report("Extracting game files…", file.Path, n), cancel);
        }
    }

    private static string Gb(long bytes) => $"{bytes / 1073741824.0:0.0} GB";
}

public sealed class WrongGameVersionException : IOException
{
    public WrongGameVersionException()
        : base("This disc image holds a different version of Fable III, which this recomp does not support.") { }
}
