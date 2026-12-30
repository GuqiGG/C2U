using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Threading.Tasks;
using System.Web.Script.Serialization;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using Microsoft.Win32;

namespace C2ULauncher
{
    public sealed class Project
    {
        public string Name { get; set; }
        public string Demo { get; set; }
        public string Id { get; set; }
        public DateTime Updated { get; set; }
        public string UpdatedLabel { get { return Updated.ToLocalTime().ToString("yyyy-MM-dd HH:mm"); } }
    }

    internal sealed class Launcher
    {
        private readonly string baseDir = AppDomain.CurrentDomain.BaseDirectory;
        private readonly string data;

        private Launcher(bool smokeTest)
        {
            data = smokeTest ? Path.Combine(Path.GetTempPath(), "C2U-launcher-smoke", Guid.NewGuid().ToString("N"))
                : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "C2U", "Launcher");
        }
        private readonly List<Project> projects = new List<Project>();
        private readonly JavaScriptSerializer json = new JavaScriptSerializer();
        private Window window;
        private bool busy;
        private bool dark;
        private string activeLog;
        private static readonly string[] Steps = { "检查录像和工具", "转换录像", "准备地图", "下载并校验地图 BC 资源", "准备探员", "准备武器", "压缩人物、武器与皮肤贴图", "准备音效", "准备动作", "加载回放窗口" };
        private sealed class LaunchUpdate
        {
            public int step { get; set; }
            public string kind { get; set; }
            public string detail { get; set; }
        }
        private string script;

        [STAThread]
        private static void Main(string[] args)
        {
            if (args.Length > 0 && args[0] == "--prepare-model-bc")
            {
                if (args.Length < 3) { Environment.ExitCode = 1; return; }
                using (var log = new StreamWriter(args[1], false, new System.Text.UTF8Encoding(false)) { AutoFlush = true })
                {
                    try { Environment.ExitCode = PrepareModelBc(args.Skip(2).ToArray(), log); }
                    catch (Exception error) { log.WriteLine(error.GetBaseException().Message); Environment.ExitCode = 1; }
                }
                return;
            }
            try { new Launcher(args.Contains("--smoke-test")).Run(args); }
            catch (Exception error) { Environment.ExitCode = 1; if (args.Contains("--smoke-test")) File.WriteAllText(Path.Combine(Path.GetTempPath(), "C2U-launcher-smoke-error.txt"), error.ToString()); else MessageBox.Show(error.GetBaseException().Message, "C2U 启动失败", MessageBoxButton.OK, MessageBoxImage.Error); }
        }

        private static int PrepareModelBc(string[] inputs, TextWriter log)
        {
            if (inputs.Length == 0) throw new ArgumentException("No local agent or weapon caches were found.");
            var root = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "C2U", "Launcher");
            var tool = BcDownloader.InstallAsync(root, new LogProgress(log)).GetAwaiter().GetResult();
            var info = new ProcessStartInfo(tool, string.Join(" ", inputs.Select(Quote)))
            {
                UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true,
                StandardOutputEncoding = System.Text.Encoding.UTF8, StandardErrorEncoding = System.Text.Encoding.UTF8
            };
            info.EnvironmentVariables["PYTHONUTF8"] = "1";
            info.EnvironmentVariables["PYTHONUNBUFFERED"] = "1";
            using (var process = Process.Start(info))
            {
                DataReceivedEventHandler write = (sender, e) => { if (e.Data != null) lock (log) log.WriteLine(e.Data); };
                process.OutputDataReceived += write;
                process.ErrorDataReceived += write;
                process.BeginOutputReadLine(); process.BeginErrorReadLine(); process.WaitForExit();
                return process.ExitCode;
            }
        }

        private sealed class LogProgress : IProgress<string>
        {
            private readonly TextWriter log;
            public LogProgress(TextWriter log) { this.log = log; }
            public void Report(string message) { log.WriteLine(message); }
        }

        private T Control<T>(string name) where T : FrameworkElement { return (T)window.FindName(name); }

        private void Run(string[] args)
        {
            Directory.CreateDirectory(data);
            var asm = Assembly.GetExecutingAssembly();
            using (var xaml = asm.GetManifestResourceStream("Launcher.xaml")) window = (Window)XamlReader.Load(xaml);
            script = FindScript();
            dark = File.Exists(Path.Combine(data, "dark"));
            ApplyPalette();
            var path = Path.Combine(data, "projects.json");
            string loadError = null;
            if (File.Exists(path))
            {
                try { projects.AddRange(json.Deserialize<List<Project>>(File.ReadAllText(path)).Where(IsProject)); }
                catch (Exception error) { loadError = "读取项目列表失败：" + error.Message; }
            }
            Control<Button>("Import").Click += (s, e) => Import();
            Control<Button>("Launch").Click += async (s, e) => await Launch();
            Control<Button>("Folder").Click += (s, e) => { var p = Selected(); if (p != null) Open(ProjectPath(p)); };
            Control<Button>("Log").Click += (s, e) => Open(activeLog);
            Control<Button>("Theme").Click += (s, e) => { dark = !dark; ApplyPalette(); var marker = Path.Combine(data, "dark"); if (dark) File.WriteAllText(marker, ""); else File.Delete(marker); };
            Control<Button>("Tools").Click += (s, e) => ShowTools();
            var list = Control<ListBox>("Projects");
            list.SelectionChanged += (s, e) => ShowSelection();
            list.KeyDown += async (s, e) => { if (e.Key == Key.Enter) { e.Handled = true; await Launch(); } };
            window.AllowDrop = true;
            window.PreviewDragOver += (s, e) => { e.Effects = !busy && e.Data.GetDataPresent(DataFormats.FileDrop) ? DragDropEffects.Copy : DragDropEffects.None; e.Handled = true; };
            window.Drop += (s, e) => { var files = e.Data.GetData(DataFormats.FileDrop) as string[]; if (!busy && files != null) foreach (var file in files) Add(file); };
            Refresh(null);
            using (var art = asm.GetManifestResourceStream("Cover.jpg"))
            {
                var bmp = new BitmapImage(); bmp.BeginInit(); bmp.CacheOption = BitmapCacheOption.OnLoad; bmp.DecodePixelWidth = 1280; bmp.StreamSource = art; bmp.EndInit();
                ((ImageBrush)Control<Border>("CoverFrame").Background).ImageSource = bmp;
            }
            if (loadError != null) Status(loadError);
            foreach (var file in args) if (File.Exists(file)) Add(file);
            if (args.Contains("--smoke-test")) window.ContentRendered += (s, e) =>
            {
                var capture = new RenderTargetBitmap((int)window.ActualWidth, (int)window.ActualHeight, 96, 96, PixelFormats.Pbgra32);
                capture.Render(window);
                var png = new PngBitmapEncoder(); png.Frames.Add(BitmapFrame.Create(capture));
                using (var stream = File.Create(Path.Combine(baseDir, "launcher-preview.png"))) png.Save(stream);
                window.Close();
                Directory.Delete(data, true);
            };
            new Application().Run(window);
        }

        private string FindScript()
        {
            for (var folder = new DirectoryInfo(baseDir); folder != null; folder = folder.Parent)
            {
                var path = Path.Combine(folder.FullName, "scripts", "launch-project.ps1");
                if (File.Exists(path)) return path;
            }
            return null;
        }
        private static bool IsProject(Project p) { Guid id; return p != null && Guid.TryParseExact(p.Id, "N", out id) && !string.IsNullOrWhiteSpace(p.Demo); }
        private Project Selected() { return Control<ListBox>("Projects").SelectedItem as Project; }
        private string ProjectPath(Project p) { return Path.Combine(data, "Projects", p.Id); }
        private void Refresh(Project selected)
        {
            var list = Control<ListBox>("Projects");
            list.ItemsSource = projects.OrderByDescending(p => p.Updated).ToList();
            list.SelectedItem = selected ?? list.Items.Cast<Project>().FirstOrDefault();
            ShowSelection();
        }
        private void ShowSelection()
        {
            var p = Selected();
            Control<TextBlock>("Title").Text = p == null ? "你的回放项目" : p.Name;
            Control<TextBlock>("Subtitle").Text = p == null ? "新建项目，或将 CS2 的 .dem 录像拖到窗口。" : "CS2 录像 · " + p.UpdatedLabel;
            Control<TextBlock>("Source").Text = p == null ? "" : p.Demo;
            Control<StackPanel>("Actions").Visibility = p == null ? Visibility.Collapsed : Visibility.Visible;
            Control<Button>("Launch").IsEnabled = !busy;
            Control<Button>("Import").IsEnabled = !busy;
        }
        private void Save()
        {
            var path = Path.Combine(data, "projects.json");
            File.WriteAllText(path + ".tmp", json.Serialize(projects));
            if (File.Exists(path)) File.Replace(path + ".tmp", path, null); else File.Move(path + ".tmp", path);
        }
        private void Import()
        {
            var dialog = new OpenFileDialog { Title = "选择 CS2 录像", Filter = "CS2 录像 (*.dem)|*.dem", CheckFileExists = true };
            if (dialog.ShowDialog(window) == true) Add(dialog.FileName);
        }
        private void Add(string file)
        {
            try
            {
                if (!File.Exists(file) || !string.Equals(Path.GetExtension(file), ".dem", StringComparison.OrdinalIgnoreCase)) { Status("请选择本机的 .dem 录像。"); return; }
                file = Path.GetFullPath(file);
                var p = projects.FirstOrDefault(item => string.Equals(item.Demo, file, StringComparison.OrdinalIgnoreCase));
                if (p == null) { p = new Project { Id = Guid.NewGuid().ToString("N"), Name = Path.GetFileNameWithoutExtension(file), Demo = file }; projects.Add(p); }
                p.Updated = DateTime.UtcNow;
                Directory.CreateDirectory(ProjectPath(p));
                Save(); Refresh(p); Status(null);
            }
            catch (Exception error) { Status(error.Message); }
        }
        private async Task Launch()
        {
            var p = Selected();
            if (busy || p == null) return;
            if (script == null) { Status("启动组件缺失。请重新安装 C2U，或从项目目录运行启动器。"); return; }
            if (!File.Exists(p.Demo)) { Status("录像已移动。请从新位置导入录像。"); return; }
            busy = true; ShowSelection();
            string folder = ProjectPath(p);
            var log = Path.Combine(folder, "launch-output.log");
            var elapsed = Stopwatch.StartNew();
            var stageElapsed = Stopwatch.StartNew();
            int step = 1;
            string lastError = null;
            bool ready = false;
            Status("1 / " + Steps.Length + " · " + Steps[0]);
            Control<StackPanel>("LaunchProgress").Visibility = Visibility.Visible;
            Control<ProgressBar>("StageProgress").Maximum = Steps.Length;
            Control<ProgressBar>("StageProgress").Value = 0;
            Control<TextBlock>("StageDetail").Text = Path.GetFileName(p.Demo);
            var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(250) };
            timer.Tick += (s, e) => Control<TextBlock>("Elapsed").Text = string.Format("当前步骤 {0:0} 秒 · 总耗时 {1:0} 秒", stageElapsed.Elapsed.TotalSeconds, elapsed.Elapsed.TotalSeconds);
            timer.Start();
            try
            {
                Directory.CreateDirectory(folder);
                var progress = new Progress<string>(line =>
                {
                    LaunchUpdate update;
                    try { update = json.Deserialize<LaunchUpdate>(line); }
                    catch (ArgumentException) { return; }
                    catch (InvalidOperationException) { return; }
                    if (update == null || update.step < step || update.step > Steps.Length || ready) return;
                    if (update.step != step) { step = update.step; stageElapsed.Restart(); }
                    if (update.kind == "error") lastError = update.detail;
                    ready = update.kind == "ready";
                    if (ready) timer.Stop();
                    Status(ready ? "回放已打开" : step + " / " + Steps.Length + " · " + Steps[step - 1], log);
                    Control<ProgressBar>("StageProgress").Value = ready ? Steps.Length : step - (update.kind == "result" ? 0 : 1);
                    Control<TextBlock>("StageDetail").Text = (update.kind == "warning" ? "警告 · " : "") + update.detail;
                });
                int result = await Task.Run(() => RunReplay(p.Demo, folder, log, progress));
                p.Updated = DateTime.UtcNow; Save(); Refresh(p);
                Status(result == 0 ? "回放已关闭。" : Steps[step - 1] + "失败（退出码 " + result + "）。" + (lastError == null ? "" : " " + lastError), log);
            }
            catch (Exception error) { Status(error.GetBaseException().Message, log); }
            finally { timer.Stop(); Control<StackPanel>("LaunchProgress").Visibility = Visibility.Collapsed; busy = false; ShowSelection(); }
        }
        private int RunReplay(string demo, string folder, string log, IProgress<string> progress)
        {
            var powershell = Path.Combine(Environment.SystemDirectory, "WindowsPowerShell", "v1.0", "powershell.exe");
            var arguments = "-NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + Quote(script) + " -Demo " + Quote(demo) + " -ProjectDirectory " + Quote(folder) + " -LauncherExe " + Quote(Assembly.GetExecutingAssembly().Location);
            using (var writer = new StreamWriter(log, false))
            using (var process = new Process { StartInfo = new ProcessStartInfo(powershell, arguments) { CreateNoWindow = true, UseShellExecute = false, RedirectStandardOutput = true, RedirectStandardError = true, StandardOutputEncoding = System.Text.Encoding.UTF8, StandardErrorEncoding = System.Text.Encoding.UTF8, WorkingDirectory = Path.GetDirectoryName(script) } })
            {
                DataReceivedEventHandler read = (sender, e) => { if (e.Data == null) return; lock (writer) { writer.WriteLine(e.Data); writer.Flush(); } if (e.Data.StartsWith("C2U_PROGRESS ", StringComparison.Ordinal)) progress.Report(e.Data.Substring(13)); };
                process.OutputDataReceived += read; process.ErrorDataReceived += read;
                process.Start(); process.BeginOutputReadLine(); process.BeginErrorReadLine(); process.WaitForExit();
                return process.ExitCode;
            }
        }
        private static string Quote(string path) { return "\"" + path + "\""; }
        private void Status(string message, string log = null)
        {
            activeLog = log;
            Control<TextBlock>("Status").Text = message ?? "";
            Control<Border>("StatusBox").Visibility = message == null ? Visibility.Collapsed : Visibility.Visible;
            Control<Button>("Log").Visibility = log != null && File.Exists(log) ? Visibility.Visible : Visibility.Collapsed;
        }
        private void Open(string path)
        {
            try { if (path != null && (File.Exists(path) || Directory.Exists(path))) Process.Start(new ProcessStartInfo(path) { UseShellExecute = true }); }
            catch (Exception error) { Status(error.Message); }
        }
        private void ShowTools()
        {
            var pane = new StackPanel { Margin = new Thickness(24) };
            pane.Children.Add(new TextBlock { Text = "BC 纹理压缩", FontSize = 24, FontWeight = FontWeights.SemiBold });
            var status = new TextBlock { Text = "此处下载独立压缩工具。打开回放时会自动准备对应地图的必需 BC 资源。", Margin = new Thickness(0, 12, 0, 16), TextWrapping = TextWrapping.Wrap };
            pane.Children.Add(status);
            var button = new Button { Content = "安装或更新", Height = 44, HorizontalAlignment = HorizontalAlignment.Left, Padding = new Thickness(16, 0, 16, 0) };
            pane.Children.Add(button);
            var dialog = new Window { Owner = window, Title = "工具与组件", Width = 460, SizeToContent = SizeToContent.Height, WindowStartupLocation = WindowStartupLocation.CenterOwner, Content = pane, Background = window.Background, Foreground = window.Foreground, ResizeMode = ResizeMode.NoResize };
            button.Click += async (s, e) =>
            {
                button.IsEnabled = false;
                try { var installed = await BcDownloader.InstallAsync(data, new Progress<string>(text => status.Text = text)); status.Text = "已安装 · " + installed; }
                catch (Exception error) { status.Text = error.GetBaseException().Message; }
                finally { button.IsEnabled = true; }
            };
            dialog.ShowDialog();
        }
        private void ApplyPalette()
        {
            string[] names = { "Base", "Sidebar", "Surface", "Text", "Muted", "Border", "Selected", "Accent", "Focus" };
            string[] values = dark ? new[] { "#1A2027", "#171C23", "#222A34", "#F1F5FA", "#B6C0CC", "#394653", "#253850", "#1759B4", "#78AAFA" }
                : new[] { "#F7F9FC", "#EEF2F7", "#FFFFFF", "#182434", "#4E6076", "#CED8E5", "#DEEAFB", "#1759B4", "#174B93" };
            for (int i = 0; i < names.Length; i++) window.Resources[names[i]] = new SolidColorBrush((Color)ColorConverter.ConvertFromString(values[i]));
            Control<Button>("Theme").Content = dark ? "浅色外观" : "深色外观";
        }
    }
}
