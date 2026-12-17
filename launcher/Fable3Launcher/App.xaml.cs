using System.Runtime.InteropServices;
using System.Windows;

namespace Fable3Launcher;

public partial class App : Application
{
    [DllImport("user32.dll")]
    private static extern short GetAsyncKeyState(int key);

    private static bool ShiftHeld => (GetAsyncKeyState(0x10) & 0x8000) != 0;

    protected override async void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);
        if (e.Args.Contains("--setup"))
        {
            // RecompLauncher's prepare step: no window.
            ShutdownMode = ShutdownMode.OnExplicitShutdown;
            int code = await HeadlessSetup.RunAsync(e.Args);
            Shutdown(code);
            return;
        }
        if (e.Args.Length == 3 && e.Args[0] == "--translation-build")
        {
            // Test hook: build the translated book.babel from an original one.
            ShutdownMode = ShutdownMode.OnExplicitShutdown;
            Shutdown(Translation.BuildForTest(e.Args[1], e.Args[2]) > 0 ? 0 : 1);
            return;
        }
        if (e.Args.Length == 2 && e.Args[0] == "--translation-apply")
        {
            // Test hook: turn the translation on or off in game\ next to the launcher.
            ShutdownMode = ShutdownMode.OnExplicitShutdown;
            var log = new System.Text.StringBuilder();
            try { Translation.Apply(new GameLayout(), e.Args[1] == "on", t => log.AppendLine(t)); }
            catch (Exception ex) { log.AppendLine("error: " + ex.Message); }
            System.IO.File.WriteAllText(System.IO.Path.Combine(AppContext.BaseDirectory, "translation-apply.log"), log.ToString());
            Shutdown(0);
            return;
        }

        // --play is RecompLauncher's start step; the arguments after it are its game settings.
        // Both it and a plain start (the desktop shortcut) open this window, unless the player
        // chose "Start the game directly" (Shift while opening shows the window anyway).
        bool play = e.Args.Contains("--play");
        string[] extra = play ? e.Args.SkipWhile(a => a != "--play").Skip(1).ToArray() : Array.Empty<string>();
        var settings = LauncherSettings.Load();
        if (settings.PlayDirect && !ShiftHeld && new GameLayout().IsGameBuilt)
        {
            ShutdownMode = ShutdownMode.OnExplicitShutdown;
            int code = await Task.Run(() => GameRunner.Play(extra));
            Shutdown(play ? code : 0);
            return;
        }
        new MainWindow(extra, play).Show();
    }
}
