using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;

namespace Fable3Launcher;

/// <summary>Starts the recompiled game with the launcher settings, and makes the desktop shortcut.</summary>
public static class GameRunner
{
    /// <summary>
    /// Starts fable3.exe. extra: RecompLauncher's game settings (after --play); they are written
    /// into the game's settings like a change made in the launcher.
    /// </summary>
    public static Process Start(GameLayout layout, LauncherSettings settings, IReadOnlyList<string>? extra = null)
    {
        extra ??= Array.Empty<string>();
        // --ptbr=on|off (RecompLauncher setting) turns the translation on or off for good.
        string? ptbr = extra.FirstOrDefault(a => a.StartsWith("--ptbr=", StringComparison.Ordinal))?[7..];
        if (ptbr is "on" or "off")
        {
            settings.PtBrTranslation = ptbr == "on";
            try { settings.Save(); } catch (IOException) { }
        }
        try
        {
            Translation.Apply(layout, settings.PtBrTranslation);
        }
        catch (Exception)
        {
            // The game still starts, in the language the text file has now.
        }

        GameIni ini = GameIni.Load(layout, settings);
        ini.ApplyArguments(extra);
        ini.Save(layout);
        string? mnk = extra.FirstOrDefault(a => a.StartsWith("--mnk_mode=", StringComparison.Ordinal))?[11..];
        settings.WriteInputFile(layout, mnk is "true" or "false" ? mnk == "true" : null);

        var start = new ProcessStartInfo(layout.ExePath)
        {
            WorkingDirectory = layout.BuildDir,
            UseShellExecute = false,
        };
        start.ArgumentList.Add("--game");
        start.ArgumentList.Add(layout.GameDir);
        string? saves = settings.SaveDirOverride(layout);
        if (saves != null) start.Environment["NX_SAVEDIR"] = saves;
        return Process.Start(start) ?? throw new InvalidOperationException("fable3.exe did not start.");
    }

    /// <summary>
    /// Runs the game with the player's launcher settings and returns its exit code, so
    /// RecompLauncher tracks play time and crashes on the game itself.
    /// </summary>
    public static int Play(string[] extra)
    {
        var layout = new GameLayout();
        if (!layout.IsGameBuilt) return 8;
        using Process game = Start(layout, LauncherSettings.Load(), extra);
        game.WaitForExit();
        return game.ExitCode;
    }

    public static string DesktopShortcutPath =>
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), "Fable III Recompiled.lnk");

    /// <summary>Creates (or replaces) the desktop shortcut to this launcher.</summary>
    public static void CreateDesktopShortcut()
    {
        string exe = Environment.ProcessPath ?? Path.Combine(AppContext.BaseDirectory, "Fable3Launcher.exe");
        var link = (IShellLinkW)new ShellLink();
        link.SetPath(exe);
        link.SetWorkingDirectory(Path.GetDirectoryName(exe)!);
        link.SetIconLocation(exe, 0);
        link.SetDescription("Fable III Recompiled");
        ((IPersistFile)link).Save(DesktopShortcutPath, true);
        Marshal.ReleaseComObject(link);
    }

    [ComImport, Guid("00021401-0000-0000-C000-000000000046")]
    private class ShellLink { }

    [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown), Guid("000214F9-0000-0000-C000-000000000046")]
    private interface IShellLinkW
    {
        void GetPath([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder file, int cch, IntPtr fd, uint flags);
        void GetIDList(out IntPtr ppidl);
        void SetIDList(IntPtr pidl);
        void GetDescription([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder name, int cch);
        void SetDescription([MarshalAs(UnmanagedType.LPWStr)] string name);
        void GetWorkingDirectory([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder dir, int cch);
        void SetWorkingDirectory([MarshalAs(UnmanagedType.LPWStr)] string dir);
        void GetArguments([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder args, int cch);
        void SetArguments([MarshalAs(UnmanagedType.LPWStr)] string args);
        void GetHotkey(out short hotkey);
        void SetHotkey(short hotkey);
        void GetShowCmd(out int showCmd);
        void SetShowCmd(int showCmd);
        void GetIconLocation([Out, MarshalAs(UnmanagedType.LPWStr)] System.Text.StringBuilder path, int cch, out int icon);
        void SetIconLocation([MarshalAs(UnmanagedType.LPWStr)] string path, int icon);
        void SetRelativePath([MarshalAs(UnmanagedType.LPWStr)] string path, uint reserved);
        void Resolve(IntPtr hwnd, uint flags);
        void SetPath([MarshalAs(UnmanagedType.LPWStr)] string file);
    }
}
