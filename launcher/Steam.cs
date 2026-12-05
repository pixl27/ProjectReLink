using System.Diagnostics;
using System.IO;
using System.Text;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using Microsoft.Win32;
using static ReLink.Texts;

namespace ReLink;

/// The game in Steam's library, as a non-Steam game: an entry in the Steam user's shortcuts.vdf (Steam's own binary format), with
/// its pictures in the user's grid folder (the library's tile, its wide banner, the page's hero and logo, the icon). Steam reads
/// that file when it starts and writes it when it closes, so it is written while Steam is closed. The entry opens the game
/// folder's ReLink.exe with --play: the launcher's own settings (sound, frame rate, invert Y, the 60 Hz display) apply, as from Play.
static class Steam
{
    public const string AppName = "Project ReLink";

    /// Steam's folder (Steam's own value in the registry, read only), else the usual one; null when Steam is not on this PC
    public static string? Folder()
    {
        try
        {
            if (Registry.GetValue(@"HKEY_CURRENT_USER\Software\Valve\Steam", "SteamPath", null) is string p && Directory.Exists(p))
                return Path.GetFullPath(p);
        }
        catch (Exception) { }
        var usual = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86), "Steam");
        return File.Exists(Path.Combine(usual, "steam.exe")) ? usual : null;
    }

    /// The Steam user whose library gets the game: the one signed in now, else the one who used Steam last
    public static string? UserFolder(string steam)
    {
        var data = Path.Combine(steam, "userdata");
        if (!Directory.Exists(data)) return null;
        try
        {
            if (Registry.GetValue(@"HKEY_CURRENT_USER\Software\Valve\Steam\ActiveProcess", "ActiveUser", 0) is int active && active != 0 &&
                Directory.Exists(Path.Combine(data, ((uint)active).ToString())))
                return Path.Combine(data, ((uint)active).ToString());
        }
        catch (Exception) { }
        return Directory.EnumerateDirectories(data)
            .Where(d => ulong.TryParse(Path.GetFileName(d), out var id) && id != 0)
            .OrderByDescending(d =>
            {
                var cfg = Path.Combine(d, "config", "localconfig.vdf");
                return File.Exists(cfg) ? File.GetLastWriteTimeUtc(cfg) : Directory.GetLastWriteTimeUtc(d);
            })
            .FirstOrDefault();
    }

    /// RELINK_STEAM_USER=<folder>: a Steam user folder of a test's own (its config\shortcuts.vdf and grid), Steam itself left alone
    public static string? TestUser => Environment.GetEnvironmentVariable("RELINK_STEAM_USER") is { Length: > 2 } t ? t : null;

    public static bool Running => Process.GetProcessesByName("steam").Length > 0;

    /// Steam asked to close (its own steam://exit), then waited for, up to 30 s
    public static async Task<bool> Close()
    {
        try { Process.Start(new ProcessStartInfo("steam://exit") { UseShellExecute = true }); }
        catch (Exception) { return false; }
        for (var i = 0; i < 60 && Running; i++) await Task.Delay(500);
        await Task.Delay(1000);   // (its files written as it leaves)
        return !Running;
    }

    public static void Start(string steam)
    {
        try { Process.Start(new ProcessStartInfo(Path.Combine(steam, "steam.exe")) { UseShellExecute = false, WorkingDirectory = steam }); }
        catch (Exception) { }
    }

    /// Whether the user's library already has the game (an entry named Project ReLink)
    public static bool Added(string user)
    {
        try
        {
            var file = Path.Combine(user, "config", "shortcuts.vdf");
            if (!File.Exists(file)) return false;
            var root = Vdf.Read(File.ReadAllBytes(file));
            return root.Map("shortcuts")?.Children.Any(e => e.Str("AppName") == AppName || e.Str("appname") == AppName) == true;
        }
        catch (Exception) { return false; }
    }

    /// The entry made, or made again (the same one, found by its name or its program), and its pictures. The file as it was is kept
    /// beside it (shortcuts.vdf.relink-backup).
    public static void Add(string user, string gameFolder)
    {
        var stub = Path.Combine(gameFolder, "ReLink.exe");
        var self = Environment.ProcessPath ?? "";
        var (exe, options) = File.Exists(stub) ? (stub, "--play") : (self, $"--launch \"{gameFolder}\" --play");
        var quoted = $"\"{exe}\"";
        var appid = Crc32(Encoding.UTF8.GetBytes(quoted + AppName)) | 0x80000000u;

        var config = Path.Combine(user, "config");
        var grid = Path.Combine(config, "grid");
        Directory.CreateDirectory(grid);
        var icon = Path.Combine(grid, $"{appid}_icon.png");
        Art.Save(icon, 256, 256, Art.Kind.Icon);
        Art.Save(Path.Combine(grid, $"{appid}p.png"), 600, 900, Art.Kind.Tile);
        Art.Save(Path.Combine(grid, $"{appid}.png"), 920, 430, Art.Kind.Banner);
        Art.Save(Path.Combine(grid, $"{appid}_hero.png"), 1920, 620, Art.Kind.Hero);
        Art.Save(Path.Combine(grid, $"{appid}_logo.png"), 1280, 360, Art.Kind.Logo);

        var file = Path.Combine(config, "shortcuts.vdf");
        var root = File.Exists(file) ? Vdf.Read(File.ReadAllBytes(file)) : new Vdf.Node(Vdf.Map, "");
        var list = root.Map("shortcuts");
        if (list == null) root.Children.Add(list = new Vdf.Node(Vdf.Map, "shortcuts"));
        var entry = list.Children.FirstOrDefault(e =>
            e.Str("AppName") == AppName || e.Str("appname") == AppName ||
            string.Equals(e.Str("Exe")?.Trim('"'), exe, StringComparison.OrdinalIgnoreCase));
        if (entry == null)
        {
            var index = list.Children.Select(e => int.TryParse(e.Name, out var n) ? n : -1).DefaultIfEmpty(-1).Max() + 1;
            list.Children.Add(entry = new Vdf.Node(Vdf.Map, index.ToString()));
        }
        var tags = entry.Map("tags") ?? new Vdf.Node(Vdf.Map, "tags");
        var lastPlayed = entry.Children.FirstOrDefault(c => c.Name.Equals("LastPlayTime", StringComparison.OrdinalIgnoreCase))?.Int ?? 0;
        entry.Children.Clear();
        entry.Children.AddRange(new[]
        {
            Vdf.Node.I("appid", unchecked((int)appid)),
            Vdf.Node.S("AppName", AppName),
            Vdf.Node.S("Exe", quoted),
            Vdf.Node.S("StartDir", $"\"{Path.GetDirectoryName(exe)}\""),
            Vdf.Node.S("icon", icon),
            Vdf.Node.S("ShortcutPath", ""),
            Vdf.Node.S("LaunchOptions", options),
            Vdf.Node.I("IsHidden", 0),
            Vdf.Node.I("AllowDesktopConfig", 1),
            Vdf.Node.I("AllowOverlay", 1),
            Vdf.Node.I("OpenVR", 0),
            Vdf.Node.I("Devkit", 0),
            Vdf.Node.S("DevkitGameID", ""),
            Vdf.Node.I("DevkitOverrideAppID", 0),
            Vdf.Node.I("LastPlayTime", lastPlayed),
            Vdf.Node.S("FlatpakAppID", ""),
            tags,
        });
        if (File.Exists(file)) File.Copy(file, file + ".relink-backup", true);
        var bytes = Vdf.Write(root);
        File.WriteAllBytes(file + ".tmp", bytes);
        File.Move(file + ".tmp", file, true);
    }

    static uint Crc32(byte[] data)
    {
        var crc = 0xFFFFFFFFu;
        foreach (var b in data)
        {
            crc ^= b;
            for (var k = 0; k < 8; k++) crc = (crc & 1) != 0 ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
        }
        return ~crc;
    }

    /// Steam's binary key/value files: a type byte, a name ending in 0, then the value (a map ends with 8)
    public static class Vdf
    {
        public const byte Map = 0, Text = 1, Int32 = 2, Float = 3, Ptr = 4, WText = 5, Colour = 6, UInt64 = 7, End = 8, Int64 = 10;

        public sealed class Node(byte type, string name)
        {
            public byte Type = type;
            public string Name = name;
            public string? Text;
            public int Int;
            public byte[]? Raw;   // (the types Steam's shortcuts never use, kept as they were)
            public List<Node> Children { get; } = new();

            public static Node S(string name, string v) => new(Vdf.Text, name) { Text = v };
            public static Node I(string name, int v) => new(Int32, name) { Int = v };
            public Node? Map(string name) => Children.FirstOrDefault(c => c.Type == Vdf.Map && c.Name.Equals(name, StringComparison.OrdinalIgnoreCase));
            public string? Str(string name) => Children.FirstOrDefault(c => c.Type == Vdf.Text && c.Name == name)?.Text;
        }

        public static Node Read(byte[] b)
        {
            var root = new Node(Map, "");
            var at = 0;
            ReadInto(root, b, ref at);
            return root;
        }

        static void ReadInto(Node map, byte[] b, ref int at)
        {
            while (at < b.Length)
            {
                var type = b[at++];
                if (type == End) return;
                var node = new Node(type, Str(b, ref at));
                switch (type)
                {
                    case Map: ReadInto(node, b, ref at); break;
                    case Text: node.Text = Str(b, ref at); break;
                    case Int32: node.Int = BitConverter.ToInt32(b, at); at += 4; break;
                    case Float or Ptr or Colour: node.Raw = b[at..(at + 4)]; at += 4; break;
                    case UInt64 or Int64: node.Raw = b[at..(at + 8)]; at += 8; break;
                    default: throw new InvalidDataException($"shortcuts.vdf: type {type} at {at}");
                }
                map.Children.Add(node);
            }
        }

        static string Str(byte[] b, ref int at)
        {
            var end = Array.IndexOf(b, (byte)0, at);
            if (end < 0) throw new InvalidDataException("shortcuts.vdf: unfinished text");
            var s = Encoding.UTF8.GetString(b, at, end - at);
            at = end + 1;
            return s;
        }

        public static byte[] Write(Node root)
        {
            using var m = new MemoryStream();
            foreach (var c in root.Children) WriteNode(m, c);
            m.WriteByte(End);
            return m.ToArray();
        }

        static void WriteNode(MemoryStream m, Node n)
        {
            m.WriteByte(n.Type);
            WriteStr(m, n.Name);
            switch (n.Type)
            {
                case Map:
                    foreach (var c in n.Children) WriteNode(m, c);
                    m.WriteByte(End);
                    break;
                case Text: WriteStr(m, n.Text ?? ""); break;
                case Int32: m.Write(BitConverter.GetBytes(n.Int)); break;
                default: m.Write(n.Raw!); break;
            }
        }

        static void WriteStr(MemoryStream m, string s)
        {
            m.Write(Encoding.UTF8.GetBytes(s));
            m.WriteByte(0);
        }
    }

    /// The pictures, drawn here: the launcher's own sky and hills at dusk, the icon, the name in the game's typeface
    static class Art
    {
        public enum Kind { Tile, Banner, Hero, Logo, Icon }

        public static void Save(string file, int w, int h, Kind kind)
        {
            var root = new Grid { Width = w, Height = h, ClipToBounds = true };
            if (kind != Kind.Logo)
            {
                var canvas = new Canvas { Width = 1120, Height = 640, ClipToBounds = true };
                Scene.Draw(canvas, 1120, 640, 18.4);
                root.Children.Add(new Viewbox { Stretch = Stretch.UniformToFill, Child = canvas, VerticalAlignment = VerticalAlignment.Top,
                                             HorizontalAlignment = HorizontalAlignment.Center });   // (the mountain and the castle in the middle)
            }
            var icon = new System.Windows.Controls.Image
            {
                Source = Largest(),
                Width = kind switch { Kind.Icon => 0.8 * w, Kind.Tile => 0.42 * w, Kind.Logo => 0.8 * h, _ => 0.5 * h },
            };
            icon.Height = icon.Width;
            var title = new TextBlock
            {
                Text = AppName, Foreground = Brushes.White, FontWeight = FontWeights.SemiBold,
                FontFamily = (FontFamily)Application.Current.FindResource("Display"),
                FontSize = kind switch { Kind.Tile => 58, Kind.Banner => 54, Kind.Logo => 120, _ => 12 },
                Effect = new System.Windows.Media.Effects.DropShadowEffect { BlurRadius = 18, ShadowDepth = 0, Opacity = 0.75 },
            };
            switch (kind)
            {
                case Kind.Icon:
                    root.Children.Clear();
                    root.Children.Add(new Border { CornerRadius = new CornerRadius(w * 0.18), Background = new SolidColorBrush(Color.FromRgb(0x14, 0x22, 0x30)) });
                    icon.HorizontalAlignment = HorizontalAlignment.Center;
                    icon.VerticalAlignment = VerticalAlignment.Center;
                    root.Children.Add(icon);
                    break;
                case Kind.Tile:
                    root.Children.Add(new StackPanel
                    {
                        VerticalAlignment = VerticalAlignment.Bottom, Margin = new Thickness(0, 0, 0, 90),
                        Children = { icon, Centre(title, 18) },
                    });
                    break;
                case Kind.Banner:
                    root.Children.Add(new StackPanel
                    {
                        Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Center,
                        VerticalAlignment = VerticalAlignment.Bottom, Margin = new Thickness(0, 0, 0, 40),
                        Children = { icon, Centre(title, 0, 20) },
                    });
                    icon.Width = icon.Height = 120;
                    break;
                case Kind.Logo:
                    root.Children.Add(new StackPanel
                    {
                        Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center,
                        Children = { icon, Centre(title, 0, 36) },
                    });
                    icon.Width = icon.Height = 0.7 * h;
                    break;
                case Kind.Hero: break;   // (the sky alone: Steam puts the logo over it)
            }
            if (kind == Kind.Tile) icon.HorizontalAlignment = HorizontalAlignment.Center;
            root.Measure(new Size(w, h));
            root.Arrange(new Rect(0, 0, w, h));
            root.UpdateLayout();
            var bmp = new RenderTargetBitmap(w, h, 96, 96, PixelFormats.Pbgra32);
            bmp.Render(root);
            var png = new PngBitmapEncoder();
            png.Frames.Add(BitmapFrame.Create(bmp));
            using var f = File.Create(file);
            png.Save(f);
        }

        /// The icon's largest picture (a BitmapImage of the .ico takes its first, a small one)
        static BitmapSource Largest()
        {
            var stream = Application.GetResourceStream(new Uri("pack://application:,,,/app.ico")).Stream;
            var frames = new IconBitmapDecoder(stream, BitmapCreateOptions.PreservePixelFormat, BitmapCacheOption.OnLoad).Frames;
            return frames.OrderByDescending(f => f.PixelWidth).First();
        }

        static TextBlock Centre(TextBlock t, double top, double left = 0)
        {
            t.HorizontalAlignment = HorizontalAlignment.Center;
            t.VerticalAlignment = VerticalAlignment.Center;
            t.Margin = new Thickness(left, top, 0, 0);
            return t;
        }
    }
}
