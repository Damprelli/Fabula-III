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
        new MainWindow().Show();
    }
}
