using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;

namespace Fable3Launcher;

/// <summary>Starts the recompiled game with the launcher settings, and makes the desktop shortcut.</summary>
public static class GameRunner
{
    public static Process Start(GameLayout layout, LauncherSettings settings)
    {
        var start = new ProcessStartInfo(layout.ExePath)
        {
            WorkingDirectory = layout.BuildDir,
            UseShellExecute = false,
        };
        start.ArgumentList.Add($"--game_data_root={layout.GameDir}");
        foreach (string argument in settings.ToArguments(layout)) start.ArgumentList.Add(argument);
        start.ArgumentList.Add("--log_file=fable_3.log");
        return Process.Start(start) ?? throw new InvalidOperationException("fable_3.exe did not start.");
    }

    /// <summary>
    /// RecompLauncher's start step (Fable3Launcher.exe --play): runs the game with the
    /// player's launcher settings and returns its exit code, so play time and
    /// crashes are tracked on the game itself.
    /// </summary>
    public static int Play()
    {
        var layout = new GameLayout();
        if (!layout.IsGameBuilt) return 8;
        using Process game = Start(layout, LauncherSettings.Load());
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
