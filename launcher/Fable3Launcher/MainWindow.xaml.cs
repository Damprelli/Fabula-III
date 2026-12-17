using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Shapes;
using System.Globalization;
using System.Windows.Input;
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
    private GameIni _ini = new();
    private readonly string[] _playArgs;
    private readonly bool _playMode;

    /// <param name="playArgs">RecompLauncher's game settings (after --play), used by the Play button.</param>
    /// <param name="playMode">Opened by RecompLauncher's Play: the launcher exits with the game's exit code.</param>
    public MainWindow(string[]? playArgs = null, bool playMode = false)
    {
        _playArgs = playArgs ?? Array.Empty<string>();
        _playMode = playMode;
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
        PageControls.Visibility = TabControls.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
        EndCapture(save: false);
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
        BuildState.Text = built ? "fable3.exe is built for this version of the launcher."
            : !_filesOk || !toolsOk ? "Needs steps 1 and 2."
            : File.Exists(_layout.ExePath) ? "The launcher was updated: recompile to apply the changes."
            : File.Exists(Path.Combine(_layout.RecompDir, "build.stamp"))
                ? "Version 0.8.5 is a new native build: recompile once (20–60 minutes)."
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
    private async void OnPlay(object sender, RoutedEventArgs e)
    {
        Process game;
        try
        {
            game = GameRunner.Start(_layout, _settings, _playArgs);
        }
        catch (Exception ex)
        {
            MessageBox.Show(this, $"Could not start the game:\n{ex.Message}", AppName,
                            MessageBoxButton.OK, MessageBoxImage.Error);
            return;
        }
        // Hidden while the game runs. From RecompLauncher's Play the launcher then exits with the
        // game's exit code (its play time and crash tracking follow the game); otherwise it comes back.
        Hide();
        await game.WaitForExitAsync();
        int code = game.ExitCode;
        game.Dispose();
        if (_playMode)
        {
            Application.Current.Shutdown(code);
            return;
        }
        LoadSettingsIntoUi();  // the F2 menu may have changed the video settings
        Show();
        Activate();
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
        _ini = GameIni.Load(_layout, _settings);
        OptFullscreen.IsChecked = _ini.Fullscreen;
        OptVSync.IsChecked = _ini.VSync;
        OptShowFps.IsChecked = _ini.ShowFps;
        OptPtBr.IsChecked = _settings.PtBrTranslation;
        OptPtBr.IsEnabled = Translation.IsAvailable;
        OptPlayDirect.IsChecked = _settings.PlayDirect;
        CheckChip(FpsPanel, _ini.FpsLimit);
        CheckChip(ResPanel, _ini.ResScale);
        CheckChip(UpPanel, _ini.Upscaler);
        CheckChip(QualPanel, _ini.UpQuality);
        QualPanel.Visibility = _ini.Upscaler != 0 ? Visibility.Visible : Visibility.Collapsed;
        foreach (RadioButton chip in SavePanel.Children.OfType<RadioButton>())
            chip.IsChecked = (string)chip.Tag == _settings.SaveMode;
        SavePathText.Text = _settings.SaveRoot(_layout);
        OptKeyboard.IsChecked = _settings.KeyboardMouse;
        OptMouseCamera.IsChecked = _settings.MouseCamera;
        foreach (RadioButton chip in SensPanel.Children.OfType<RadioButton>())
            chip.IsChecked = Math.Abs(double.Parse((string)chip.Tag, CultureInfo.InvariantCulture) -
                                      _settings.MouseSensitivity) < 0.001;
        BuildBindRows();
        UpdateControlsEnabled();
        _loadingSettings = false;
    }

    private static void CheckChip(Panel panel, int value)
    {
        foreach (RadioButton chip in panel.Children.OfType<RadioButton>())
            chip.IsChecked = int.Parse((string)chip.Tag) == value;
    }

    private void OnSettingChanged(object sender, RoutedEventArgs e)
    {
        if (_loadingSettings || OptPlayDirect == null || OptShowFps == null || OptPtBr == null) return;
        _settings.PtBrTranslation = OptPtBr.IsChecked == true;
        _settings.PlayDirect = OptPlayDirect.IsChecked == true;
        _settings.Fullscreen = _ini.Fullscreen = OptFullscreen.IsChecked == true;
        _settings.VSync = _ini.VSync = OptVSync.IsChecked == true;
        _ini.ShowFps = OptShowFps.IsChecked == true;
        SaveSettings();
    }

    private void OnVideoChip(object sender, RoutedEventArgs e)
    {
        if (_loadingSettings || QualPanel == null) return;
        var chip = (RadioButton)sender;
        int value = int.Parse((string)chip.Tag);
        if (chip.Parent == FpsPanel) _ini.FpsLimit = value;
        else if (chip.Parent == ResPanel) _ini.ResScale = value;
        else if (chip.Parent == UpPanel) _ini.Upscaler = value;
        else if (chip.Parent == QualPanel) _ini.UpQuality = value;
        QualPanel.Visibility = _ini.Upscaler != 0 ? Visibility.Visible : Visibility.Collapsed;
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

    // -------------------------------------------------------------- controls
    private readonly Dictionary<string, Button> _bindButtons = new();
    private LauncherSettings.Bind? _capturing;

    /// <summary>Keys the game itself uses (overlays), never bound to the controller.</summary>
    private static readonly HashSet<string> ReservedKeys = new() { "F2", "F3", "F4", "F7", "Backtick" };

    private void OnControlsChanged(object sender, RoutedEventArgs e)
    {
        if (_loadingSettings || OptMouseCamera == null) return;
        _settings.KeyboardMouse = OptKeyboard.IsChecked == true;
        _settings.MouseCamera = OptMouseCamera.IsChecked == true;
        UpdateControlsEnabled();
        SaveSettings();
    }

    private void OnSensChanged(object sender, RoutedEventArgs e)
    {
        if (_loadingSettings) return;
        _settings.MouseSensitivity = double.Parse((string)((RadioButton)sender).Tag, CultureInfo.InvariantCulture);
        SaveSettings();
    }

    private void UpdateControlsEnabled()
    {
        bool on = _settings.KeyboardMouse;
        OptMouseCamera.IsEnabled = on;
        SensPanel.IsEnabled = on && _settings.MouseCamera;
        BindsCard.IsEnabled = on;
        BindsCard.Opacity = on ? 1.0 : 0.45;
        if (!on) EndCapture(save: false);
    }

    private void BuildBindRows()
    {
        BindGrid.Children.Clear();
        _bindButtons.Clear();
        foreach (LauncherSettings.Bind bind in LauncherSettings.Binds)
        {
            var row = new Grid { Margin = new Thickness(0, 3, 18, 3) };
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(150) });
            var label = new StackPanel { VerticalAlignment = VerticalAlignment.Center };
            label.Children.Add(new TextBlock { Text = bind.Button, FontSize = 13 });
            if (bind.Action.Length > 0)
                label.Children.Add(new TextBlock { Text = bind.Action, FontSize = 11, Foreground = Brush("Muted") });
            row.Children.Add(label);
            var button = new Button
            {
                Style = (Style)FindResource("GhostButton"),
                Padding = new Thickness(8, 5, 8, 5),
                Tag = bind,
                Focusable = false,
            };
            button.Click += OnBindClick;
            button.MouseRightButtonUp += OnBindClear;
            Grid.SetColumn(button, 1);
            row.Children.Add(button);
            BindGrid.Children.Add(row);
            _bindButtons[bind.Key] = button;
            ShowBind(bind);
        }
    }

    private void ShowBind(LauncherSettings.Bind bind)
    {
        Button button = _bindButtons[bind.Key];
        string value = _settings.BindValue(bind);
        button.Content = value.Length == 0 ? "—" : value.Replace(",", "  /  ");
        button.Foreground = Brush(_settings.KeyBinds.ContainsKey(bind.Key) ? "Parchment" : "Gold");
    }

    private void OnBindClick(object sender, RoutedEventArgs e)
    {
        var bind = (LauncherSettings.Bind)((Button)sender).Tag;
        if (_capturing == bind)
        {
            // A click on the key being set binds the left mouse button.
            SetBind(bind, "LMB");
            return;
        }
        EndCapture(save: false);
        _capturing = bind;
        _bindButtons[bind.Key].Content = "Press a key…";
        _bindButtons[bind.Key].Foreground = Brush("Parchment");
        BindHint.Text = "Press a key or mouse button. Esc cancels.";
    }

    private void OnBindClear(object sender, MouseButtonEventArgs e)
    {
        var bind = (LauncherSettings.Bind)((Button)sender).Tag;
        if (_capturing == bind)
        {
            SetBind(bind, "RMB");
        }
        else
        {
            EndCapture(save: false);
            _settings.KeyBinds[bind.Key] = "";
            ShowBind(bind);
            SaveSettings();
        }
        e.Handled = true;
    }

    private void OnBindDefaults(object sender, RoutedEventArgs e)
    {
        EndCapture(save: false);
        _settings.KeyBinds.Clear();
        foreach (LauncherSettings.Bind bind in LauncherSettings.Binds) ShowBind(bind);
        SaveSettings();
    }

    protected override void OnPreviewKeyDown(KeyEventArgs e)
    {
        if (_capturing != null)
        {
            Key key = e.Key == Key.System ? e.SystemKey : e.Key;
            e.Handled = true;
            if (key == Key.Escape)
            {
                EndCapture(save: false);
                return;
            }
            string? name = KeyName(key);
            if (name == null)
            {
                BindHint.Text = "That key can't be used. Try another one.";
                return;
            }
            if (ReservedKeys.Contains(name))
            {
                BindHint.Text = $"{name} is used by the game's menus. Try another one.";
                return;
            }
            SetBind(_capturing, name);
            return;
        }
        base.OnPreviewKeyDown(e);
    }

    protected override void OnPreviewMouseDown(MouseButtonEventArgs e)
    {
        if (_capturing != null && e.ChangedButton == MouseButton.Middle)
        {
            SetBind(_capturing, "MMB");
            e.Handled = true;
            return;
        }
        base.OnPreviewMouseDown(e);
    }

    private void SetBind(LauncherSettings.Bind bind, string value)
    {
        // A key moved here is taken off the other inputs that had it.
        foreach (LauncherSettings.Bind other in LauncherSettings.Binds)
        {
            if (other == bind) continue;
            var keys = _settings.BindValue(other).Split(',', StringSplitOptions.RemoveEmptyEntries).ToList();
            if (keys.RemoveAll(k => k.Trim() == value) > 0)
            {
                _settings.KeyBinds[other.Key] = string.Join(",", keys);
                ShowBind(other);
            }
        }
        if (value == bind.Default) _settings.KeyBinds.Remove(bind.Key);
        else _settings.KeyBinds[bind.Key] = value;
        _capturing = null;
        ShowBind(bind);
        BindHint.Text = "Click a key, then press the new key or mouse button. Right-click clears.";
        SaveSettings();
    }

    private void EndCapture(bool save)
    {
        if (_capturing == null) return;
        LauncherSettings.Bind bind = _capturing;
        _capturing = null;
        ShowBind(bind);
        BindHint.Text = "Click a key, then press the new key or mouse button. Right-click clears.";
    }

    /// <summary>WPF key to the game's key name (rex::ui::ParseVirtualKey), or null if unsupported.</summary>
    private static string? KeyName(Key key)
    {
        if (key >= Key.A && key <= Key.Z) return key.ToString();
        if (key >= Key.D0 && key <= Key.D9) return ((char)('0' + (key - Key.D0))).ToString();
        if (key >= Key.F1 && key <= Key.F24) return key.ToString();
        if (key >= Key.NumPad0 && key <= Key.NumPad9) return "Numpad" + (key - Key.NumPad0);
        return key switch
        {
            Key.OemTilde => "Backtick",
            Key.OemMinus => "Minus",
            Key.OemPlus => "Plus",
            Key.OemComma => "Comma",
            Key.OemPeriod => "Period",
            Key.OemSemicolon => "Semicolon",
            Key.OemQuestion => "Slash",
            Key.OemPipe or Key.OemBackslash => "Backslash",
            Key.OemOpenBrackets => "LBracket",
            Key.OemCloseBrackets => "RBracket",
            Key.OemQuotes => "Quote",
            Key.Return => "Return",
            Key.Space => "Space",
            Key.Tab => "Tab",
            Key.Back => "Backspace",
            Key.Delete => "Delete",
            Key.Insert => "Insert",
            Key.Home => "Home",
            Key.End => "End",
            Key.PageUp => "PageUp",
            Key.PageDown => "PageDown",
            Key.Left => "Left",
            Key.Right => "Right",
            Key.Up => "Up",
            Key.Down => "Down",
            Key.LeftShift or Key.RightShift => "Shift",
            Key.LeftCtrl or Key.RightCtrl => "Control",
            Key.LeftAlt or Key.RightAlt => "Alt",
            Key.Add => "NumpadPlus",
            Key.Subtract => "NumpadMinus",
            Key.Multiply => "NumpadStar",
            Key.Divide => "NumpadSlash",
            Key.CapsLock => "CapsLock",
            Key.Pause => "Pause",
            _ => null,
        };
    }

    private void SaveSettings()
    {
        try
        {
            _settings.Save();
            _ini.Save(_layout);
        }
        catch (Exception ex)
        {
            MessageBox.Show(this, $"Could not save the settings:\n{ex.Message}", AppName,
                            MessageBoxButton.OK, MessageBoxImage.Warning);
        }
    }
}
