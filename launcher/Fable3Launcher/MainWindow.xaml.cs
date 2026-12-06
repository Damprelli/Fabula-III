using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Shapes;
using Microsoft.Win32;
using Path = System.IO.Path;

namespace Fable3Launcher;

public partial class MainWindow : Window
{
    private const string AppName = "Fable III Recompiled";

    private readonly GameLayout _layout = new();
    private readonly LauncherSettings _settings = LauncherSettings.Load();
    private Toolchain _tools = new();
    private bool _filesOk;
    private CancellationTokenSource? _task;
    private bool _loadingSettings;

    public MainWindow()
    {
        InitializeComponent();
        var assembly = System.Reflection.Assembly.GetExecutingAssembly();
        string? version = (System.Attribute.GetCustomAttribute(assembly,
            typeof(System.Reflection.AssemblyInformationalVersionAttribute))
            as System.Reflection.AssemblyInformationalVersionAttribute)?.InformationalVersion?.Split('+')[0]
            ?? assembly.GetName().Version?.ToString(3);
        FooterText.Text = $"v{version}   ·   {_layout.Root}";
        LoadSettingsIntoUi();
        Loaded += async (_, _) => await RefreshStatusAsync();
    }

    // ---------------------------------------------------------------- chrome
    private void OnMinimize(object sender, RoutedEventArgs e) => WindowState = WindowState.Minimized;

    private void OnClose(object sender, RoutedEventArgs e) => Close();

    protected override void OnClosing(System.ComponentModel.CancelEventArgs e)
    {
        if (_task != null &&
            MessageBox.Show(this, "Setup is still running. Stop it and close?", AppName,
                            MessageBoxButton.YesNo, MessageBoxImage.Warning) != MessageBoxResult.Yes)
        {
            e.Cancel = true;
            return;
        }
        _task?.Cancel();
        base.OnClosing(e);
    }

    private void OnTab(object sender, RoutedEventArgs e)
    {
        if (PagePlay == null) return;  // fires during InitializeComponent
        PagePlay.Visibility = TabPlay.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
        PageFiles.Visibility = TabFiles.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
        PageSettings.Visibility = TabSettings.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
    }

    // ---------------------------------------------------------------- status
    private async Task RefreshStatusAsync()
    {
        foreach (TextBlock t in new[] { StatusFiles, StatusTools, StatusExe })
        {
            t.Text = "Checking…";
            t.Foreground = Brush("Muted");
        }
        string? filesProblem = await Task.Run(_layout.CheckGameFiles);
        _tools = await Task.Run(() => Toolchain.Detect(_layout));
        _filesOk = filesProblem == null;
        bool toolsOk = _tools.IsComplete;
        bool built = _layout.IsGameBuilt;
        bool busy = _task != null;

        SetStatus(StatusFiles, _filesOk, _filesOk ? "Ready" : _layout.HasGameFiles ? "Wrong version" : "Missing");
        SetStatus(StatusTools, toolsOk, toolsOk ? "Ready" : "Not installed");
        SetStatus(StatusExe, built, built ? "Ready" : File.Exists(_layout.ExePath) ? "Out of date" : "Not built");

        // Step 1: game files
        SetStep(FilesBadge, FilesMark, "1", _filesOk);
        FilesState.Text = _filesOk
            ? "Installed and verified (Fable III, version 0.0.0.3)."
            : _layout.HasGameFiles ? filesProblem : "Choose your Fable III disc image (.iso). About 6 GB.";
        FilesButton.Content = _filesOk ? "Extract again…" : "Extract from disc image…";
        FilesButton.Style = (Style)FindResource(_filesOk ? "GhostButton" : "PrimaryButton");
        FilesButton.IsEnabled = !busy;

        // Step 2: build tools
        SetStep(ToolsBadge, ToolsMark, "2", toolsOk);
        ToolsState.Text = toolsOk ? $"Visual Studio Build Tools (MSVC {_tools.MsvcVersion}), LLVM, CMake and Ninja are ready."
                                  : "Missing: " + string.Join(", ", MissingTools()) + ".";
        ToolsButton.Visibility = toolsOk ? Visibility.Collapsed : Visibility.Visible;
        ToolsButton.IsEnabled = !busy;

        // Step 3: recompile
        SetStep(BuildBadge, BuildMark, "3", built);
        BuildState.Text = built ? "fable_3.exe is built for this version of the launcher."
            : !_filesOk || !toolsOk ? "Needs steps 1 and 2."
            : File.Exists(_layout.ExePath) ? "The launcher was updated: recompile to apply the changes."
            : "Generates C++ from your default.xex and compiles it. Takes 20–60 minutes.";
        BuildButton.Style = (Style)FindResource(built ? "GhostButton" : "PrimaryButton");
        BuildButton.IsEnabled = !busy && _filesOk && toolsOk;
        LogButton.Visibility = File.Exists(_layout.BuildLogPath) ? Visibility.Visible : Visibility.Collapsed;

        var problems = new List<string>();
        if (!Payload.IsPresent) problems.Add("This launcher build has no payload; build it with launcher\\build-launcher.cmd.");
        StatusDetail.Text = string.Join("\n\n", problems);
        StatusDetail.Visibility = problems.Count > 0 ? Visibility.Visible : Visibility.Collapsed;

        PlayButton.IsEnabled = _filesOk && built && !busy;
        PlayHint.Text = _filesOk && built ? "" : "Open Setup to get the game ready.";
    }

    private IEnumerable<string> MissingTools()
    {
        if (!_tools.VisualStudioOk) yield return $"Visual Studio Build Tools 2026 (C++, MSVC {Toolchain.MinMsvc}+)";
        if (_tools.ClangDir == null) yield return $"LLVM {Toolchain.MinClangMajor}+";
        if (_tools.CmakeExe == null) yield return "CMake";
        if (_tools.NinjaExe == null) yield return "Ninja";
    }

    private Brush Brush(string key) => (Brush)FindResource(key);

    private void SetStatus(TextBlock block, bool ok, string text)
    {
        block.Text = (ok ? "✓  " : "✕  ") + text;
        block.Foreground = Brush(ok ? "Good" : "Bad");
    }

    private void SetStep(Ellipse badge, TextBlock mark, string number, bool done)
    {
        badge.Fill = done ? Brush("GoldFill") : Brushes.Transparent;
        badge.Stroke = Brush(done ? "Gold" : "GoldLine");
        mark.Text = done ? "✓" : number;
        mark.Foreground = done ? new SolidColorBrush(Color.FromRgb(0x1A, 0x12, 0x08)) : Brush("Gold");
    }

    // ------------------------------------------------------------------ play
    private void OnPlay(object sender, RoutedEventArgs e)
    {
        try
        {
            GameRunner.Start(_layout, _settings).Dispose();
            WindowState = WindowState.Minimized;
        }
        catch (Exception ex)
        {
            MessageBox.Show(this, $"Could not start the game:\n{ex.Message}", AppName,
                            MessageBoxButton.OK, MessageBoxImage.Error);
        }
    }

    // ------------------------------------------------------- background tasks
    private void OnCancelTask(object sender, RoutedEventArgs e) => _task?.Cancel();

    /// <summary>Runs one setup step with the shared progress card; reports errors and refreshes the status.</summary>
    private async Task RunTaskAsync(string doneText, Func<CancellationToken, Task> work, Action? onFailure = null)
    {
        _task = new CancellationTokenSource();
        ProgressCard.Visibility = Visibility.Visible;
        CancelButton.IsEnabled = true;
        ShowProgress("Starting…", -1, "");
        await RefreshStatusAsync();
        string? error = null;
        bool cancelled = false;
        try
        {
            await work(_task.Token);
        }
        catch (OperationCanceledException ex)
        {
            cancelled = true;
            error = ex.Message == new OperationCanceledException().Message ? null : ex.Message;
        }
        catch (Exception ex)
        {
            error = ex.Message;
        }
        if (cancelled || error != null)
        {
            onFailure?.Invoke();
            ShowProgress(cancelled ? "Stopped." : "Something went wrong.", 0, error ?? "Run the step again to continue.");
        }
        else
        {
            ShowProgress(doneText, 1, "");
        }
        CancelButton.IsEnabled = false;
        _task.Dispose();
        _task = null;
        await RefreshStatusAsync();
    }

    /// <summary>Thread-safe progress update; fraction &lt; 0 shows an indeterminate bar.</summary>
    private void ReportProgress(string phase, double fraction, string detail) =>
        Dispatcher.BeginInvoke(() => ShowProgress(phase, fraction, detail));

    private void ShowProgress(string phase, double fraction, string detail)
    {
        ProgressPhase.Text = phase;
        ProgressBar.IsIndeterminate = fraction < 0;
        ProgressBar.Value = Math.Max(0, fraction);
        ProgressPercent.Text = fraction < 0 ? "" : $"{fraction:P0}";
        ProgressFile.Text = detail;
    }

    // ------------------------------------------------------- step 1: extract
    private void OnOpenFolder(object sender, RoutedEventArgs e)
    {
        Directory.CreateDirectory(_layout.GameDir);
        Process.Start(new ProcessStartInfo("explorer.exe", $"\"{_layout.GameDir}\"") { UseShellExecute = true });
    }

    private async void OnFiles(object sender, RoutedEventArgs e)
    {
        var dialog = new OpenFileDialog
        {
            Title = "Choose your Fable III disc image",
            Filter = "Xbox 360 disc image (*.iso)|*.iso|All files (*.*)|*.*",
        };
        if (dialog.ShowDialog(this) != true) return;
        if (_layout.HasGameFiles &&
            MessageBox.Show(this, "The game folder already has game files. Replace them?", AppName,
                            MessageBoxButton.YesNo, MessageBoxImage.Question) != MessageBoxResult.Yes)
            return;
        // Without default.xex the folder reads as "not installed", so a partial
        // extraction is never taken for a complete one.
        await RunTaskAsync("The game files are installed.",
                           cancel => Task.Run(() => GameExtractor.Extract(_layout, dialog.FileName, ReportProgress, cancel), cancel),
                           () => TryDelete(_layout.XexPath));
    }

    private static void TryDelete(string path)
    {
        try { if (File.Exists(path)) File.Delete(path); } catch (IOException) { } catch (UnauthorizedAccessException) { }
    }

    // ---------------------------------------------------- step 2: build tools
    private async void OnTools(object sender, RoutedEventArgs e)
    {
        var lines = new List<string>();
        if (_tools.CmakeExe == null || _tools.NinjaExe == null)
            lines.Add("•  CMake and Ninja (portable, about 50 MB, into the recomp folder)");
        if (_tools.ClangDir == null)
            lines.Add($"•  LLVM {Toolchain.LlvmVersion} (about 500 MB download, 2.5 GB installed)");
        if (!_tools.VisualStudioOk)
            lines.Add("•  Microsoft Visual Studio Build Tools 2026 with the C++ workload (several GB)");
        string message =
            "These free tools are needed to compile the game on your PC:\n\n" + string.Join("\n", lines) +
            "\n\nThey are downloaded from their official sources (github.com, Microsoft). LLVM and the " +
            "Build Tools ask for administrator rights." +
            (_tools.VisualStudioOk ? "" :
                "\n\nBy continuing you accept the Microsoft Visual Studio Build Tools license terms " +
                "(https://visualstudio.microsoft.com/license-terms/).") +
            "\n\nContinue?";
        if (MessageBox.Show(this, message, AppName, MessageBoxButton.YesNo, MessageBoxImage.Information) !=
            MessageBoxResult.Yes)
            return;
        Toolchain tools = _tools;
        await RunTaskAsync("The build tools are installed.",
                           cancel => new ToolInstaller(_layout, ReportProgress).InstallMissingAsync(tools, cancel));
    }

    // ------------------------------------------------------ step 3: recompile
    private async void OnBuild(object sender, RoutedEventArgs e)
    {
        Toolchain tools = _tools;
        await RunTaskAsync("Done. The game is ready to play.",
                           cancel => new GameBuilder(_layout, tools, ReportProgress).BuildAsync(cancel));
        if (_layout.IsGameBuilt && !File.Exists(GameRunner.DesktopShortcutPath))
        {
            try { GameRunner.CreateDesktopShortcut(); } catch (Exception) { /* optional */ }
        }
    }

    private void OnOpenLog(object sender, RoutedEventArgs e)
    {
        if (File.Exists(_layout.BuildLogPath))
            Process.Start(new ProcessStartInfo(_layout.BuildLogPath) { UseShellExecute = true });
    }

    // -------------------------------------------------------------- settings
    private void LoadSettingsIntoUi()
    {
        _loadingSettings = true;
        OptFullscreen.IsChecked = _settings.Fullscreen;
        OptExclusive.IsChecked = _settings.ExclusiveFullscreen;
        OptVSync.IsChecked = _settings.VSync;
        OptExclusive.IsEnabled = _settings.Fullscreen;
        foreach (RadioButton chip in AnisoPanel.Children.OfType<RadioButton>())
            chip.IsChecked = int.Parse((string)chip.Tag) == _settings.Anisotropic;
        foreach (RadioButton chip in SavePanel.Children.OfType<RadioButton>())
            chip.IsChecked = (string)chip.Tag == _settings.SaveMode;
        SavePathText.Text = _settings.SaveRoot(_layout);
        _loadingSettings = false;
    }

    private void OnSettingChanged(object sender, RoutedEventArgs e)
    {
        if (_loadingSettings || OptExclusive == null || OptVSync == null) return;
        _settings.Fullscreen = OptFullscreen.IsChecked == true;
        _settings.ExclusiveFullscreen = OptExclusive.IsChecked == true;
        _settings.VSync = OptVSync.IsChecked == true;
        OptExclusive.IsEnabled = _settings.Fullscreen;
        SaveSettings();
    }

    private void OnAnisoChanged(object sender, RoutedEventArgs e)
    {
        if (_loadingSettings) return;
        _settings.Anisotropic = int.Parse((string)((RadioButton)sender).Tag);
        SaveSettings();
    }

    private void OnSaveModeChanged(object sender, RoutedEventArgs e)
    {
        if (_loadingSettings) return;
        string mode = (string)((RadioButton)sender).Tag;
        string oldRoot = _settings.SaveRoot(_layout);
        string? custom = _settings.CustomSavePath;
        if (mode == "custom")
        {
            var dialog = new OpenFolderDialog { Title = "Choose the folder for your Fable III saves" };
            if (dialog.ShowDialog(this) != true)
            {
                LoadSettingsIntoUi();  // back to the previous choice
                return;
            }
            custom = Path.Combine(dialog.FolderName, "fable_3");
        }
        var next = new LauncherSettings { SaveMode = mode, CustomSavePath = custom };
        string newRoot = next.SaveRoot(_layout);
        if (!string.Equals(Path.GetFullPath(oldRoot), Path.GetFullPath(newRoot), StringComparison.OrdinalIgnoreCase) &&
            Directory.Exists(oldRoot) && Directory.EnumerateFileSystemEntries(oldRoot).Any() &&
            (!Directory.Exists(newRoot) || !Directory.EnumerateFileSystemEntries(newRoot).Any()) &&
            MessageBox.Show(this, $"Copy your current saves to the new folder?\n\nFrom: {oldRoot}\nTo: {newRoot}",
                            AppName, MessageBoxButton.YesNo, MessageBoxImage.Question) == MessageBoxResult.Yes)
        {
            try
            {
                CopyDirectory(oldRoot, newRoot);
            }
            catch (Exception ex)
            {
                MessageBox.Show(this, $"Could not copy the saves:\n{ex.Message}", AppName,
                                MessageBoxButton.OK, MessageBoxImage.Warning);
            }
        }
        _settings.SaveMode = mode;
        _settings.CustomSavePath = custom;
        SavePathText.Text = newRoot;
        SaveSettings();
    }

    private static void CopyDirectory(string from, string to)
    {
        foreach (string dir in Directory.EnumerateDirectories(from, "*", SearchOption.AllDirectories))
            Directory.CreateDirectory(Path.Combine(to, Path.GetRelativePath(from, dir)));
        Directory.CreateDirectory(to);
        foreach (string file in Directory.EnumerateFiles(from, "*", SearchOption.AllDirectories))
            File.Copy(file, Path.Combine(to, Path.GetRelativePath(from, file)), overwrite: false);
    }

    private void OnOpenSaves(object sender, RoutedEventArgs e)
    {
        string root = _settings.SaveRoot(_layout);
        Directory.CreateDirectory(root);
        Process.Start(new ProcessStartInfo("explorer.exe", $"\"{root}\"") { UseShellExecute = true });
    }

    private void OnShortcut(object sender, RoutedEventArgs e)
    {
        try
        {
            GameRunner.CreateDesktopShortcut();
            MessageBox.Show(this, "The shortcut \"Fable III Recompiled\" is on your desktop.", AppName,
                            MessageBoxButton.OK, MessageBoxImage.Information);
        }
        catch (Exception ex)
        {
            MessageBox.Show(this, $"Could not create the shortcut:\n{ex.Message}", AppName,
                            MessageBoxButton.OK, MessageBoxImage.Warning);
        }
    }

    private void SaveSettings()
    {
        try
        {
            _settings.Save();
        }
        catch (Exception ex)
        {
            MessageBox.Show(this, $"Could not save the settings:\n{ex.Message}", AppName,
                            MessageBoxButton.OK, MessageBoxImage.Warning);
        }
    }
}
