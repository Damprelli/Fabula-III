using System.Windows;

namespace Fable3Launcher;

public partial class App : Application
{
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
        if (e.Args.Contains("--play"))
        {
            // RecompLauncher's start step: run the game, no window, pass its exit code on.
            // The arguments after --play (RecompLauncher's game settings) go to the game.
            ShutdownMode = ShutdownMode.OnExplicitShutdown;
            string[] extra = e.Args.SkipWhile(a => a != "--play").Skip(1).ToArray();
            int code = await Task.Run(() => GameRunner.Play(extra));
            Shutdown(code);
            return;
        }
        new MainWindow().Show();
    }
}
