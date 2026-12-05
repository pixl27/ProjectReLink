using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Documents;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Animation;
using static ReLink.Texts;

namespace ReLink;

/// (relink) Storage: what the game folder and ReLink keep on the PC, a row each with its size and what letting it go costs; the
/// state of the player's copy of the game (tools/dump_repair.py's dump_state.txt); moving the game to another folder or disk;
/// uninstalling. And the report the side's report button makes.
public partial class MainWindow
{
    bool storageBusy;   // (a move, an uninstall or a check at work: the page's buttons and Play wait)

    /// The sizes the page shows, measured off the window's thread
    sealed record StorageSizes(long Copy, long Built, long Shaders, long Programs, long Saves, long Shots, long Mods, long ReLinkTotal,
                               long ReLinkFreeable, long DiskFree, long DiskTotal, string Disk);

    /// What the copy check found (mods\00-dump-repair\dump_state.txt), null when it never ran with the check that writes it
    sealed record DumpState(int Checked, int TexturesDamaged, int StandIns, int NoStandIn, int OtherDamaged, List<string> Other);

    // ---------------------------------------------------------------- the page

    void ShowStoragePage(bool preview = false)
    {
        StorageTitle.Text = L("Stockage", "Storage");
        StorageList.Children.Clear();
        var folder = s.Folder;
        if (!preview && (folder == "" || !Game.Installed(folder)))
        {
            StorageIntro.Text = L("Aucun jeu installé.", "No game installed.");
            return;
        }
        StorageIntro.Text = L("Mesure en cours…", "Measuring…");
        if (preview)
        {
            FillStorage(@"E:\Games\ReLink", new StorageSizes(21L << 30, 1200L << 20, 7L << 30, 6800L << 20, 2L << 20, 340L << 20, 0, 3L << 30,
                                                            2600L << 20, 412L << 30, 931L << 30, "E:"),
                        new DumpState(102185, 2, 2, 0, 0, new List<string>()));
            return;
        }
        _ = MeasureStorage(folder);
    }

    async Task MeasureStorage(string folder)
    {
        // (the game folder first; ReLink's own folder, whose objects are checked for hard links one by one, can take a minute:
        // its row says so until then)
        var sizes = await Task.Run(() => Measure(folder));
        if (folder != s.Folder || StorageView.Visibility != Visibility.Visible) return;
        FillStorage(folder, sizes, ReadDumpState(folder));
        var (total, freeable) = relinkMeasured ?? await Task.Run(Storage.Measure);
        relinkMeasured = (total, freeable);
        if (folder != s.Folder || StorageView.Visibility != Visibility.Visible) return;
        FillStorage(folder, sizes with { ReLinkTotal = total, ReLinkFreeable = freeable }, ReadDumpState(folder));
    }

    (long, long)? relinkMeasured;   // (ReLink's folder measured once a run; freeing it or a build measures it again)

    static StorageSizes Measure(string folder)
    {
        long Dir(string name) => DirBytes(Path.Combine(folder, name));
        long FileBytes(string name) { var f = new FileInfo(Path.Combine(folder, name)); return f.Exists ? f.Length : 0; }
        var copy = Dir("romfs") + Dir(".relink_exefs") + Dir(".relink_romfs");
        var shaders = Game.PreparedShaders(folder).Bytes;
        var programs = FileBytes("relink_programs.bin") + FileBytes("relink_programs.idx");
        var saves = Dir("user");
        long logs = 0;
        try { logs = new DirectoryInfo(folder).EnumerateFiles("relink_log*.txt").Sum(f => f.Length); } catch (Exception) { }
        var shots = Dir("screenshots") + logs;
        var mods = Dir("mods");
        var total = DirBytes(folder);
        var built = Math.Max(0, total - copy - shaders - saves - shots - mods);
        long free = -1, size = -1;
        var disk = "";
        try
        {
            var d = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(folder))!);
            free = d.AvailableFreeSpace;
            size = d.TotalSize;
            disk = d.Name.TrimEnd('\\');
        }
        catch (Exception) { }
        return new StorageSizes(copy, built, shaders, programs, saves, shots, mods, -1, 0, free, size, disk);
    }

    /// The bytes under a folder (0 when it is not there; what cannot be read is left out)
    static long DirBytes(string dir)
    {
        try
        {
            if (!Directory.Exists(dir)) return 0;
            return new DirectoryInfo(dir).EnumerateFiles("*", new EnumerationOptions { RecurseSubdirectories = true, IgnoreInaccessible = true, AttributesToSkip = 0 })
                                         .Sum(f => f.Length);
        }
        catch (Exception) { return 0; }
    }

    static DumpState? ReadDumpState(string folder)
    {
        try
        {
            var path = Path.Combine(folder, "mods", "00-dump-repair", "dump_state.txt");
            if (!File.Exists(path)) return null;
            var d = new Dictionary<string, int>();
            var other = new List<string>();
            foreach (var line in File.ReadAllLines(path))
            {
                var eq = line.IndexOf('=');
                if (eq <= 0) continue;
                var (k, v) = (line[..eq], line[(eq + 1)..]);
                if (k == "other") other.Add(v);
                else if (int.TryParse(v, out var n)) d[k] = n;
            }
            int Get(string k) => d.TryGetValue(k, out var n) ? n : 0;
            return new DumpState(Get("checked"), Get("textures_damaged"), Get("stand_ins"), Get("no_stand_in"), Get("other_damaged"), other);
        }
        catch (Exception) { return null; }
    }

    /// One kind of thing the page measures: its colour is the same in the bar and on its row
    sealed record Part(string Key, string Name, long Bytes, Brush Colour);

    readonly Dictionary<string, (Border Seg, Border Row)> storageParts = new();
    RowBusy? copyBusy, relinkBusy, manageBusy;   // (what is at work, said in its own row)

    void FillStorage(string folder, StorageSizes z, DumpState? dump)
    {
        StorageList.Children.Clear();
        storageParts.Clear();

        // the folder, short, with Open
        StorageIntro.Inlines.Clear();
        StorageIntro.Inlines.Add(new Run(L("Dossier du jeu : ", "Game folder: ")));
        StorageIntro.Inlines.Add(new Run(ShortPath(folder, 64)) { ToolTip = folder, Foreground = Res("Bone") });
        StorageIntro.Inlines.Add(new Run("   "));
        var open = new Hyperlink(new Run(L("Ouvrir", "Open"))) { Foreground = Res("Blue"), TextDecorations = null, Cursor = Cursors.Hand, FontWeight = FontWeights.Medium };
        open.Click += (_, _) => Open(folder);
        StorageIntro.Inlines.Add(open);

        var known = z.ReLinkTotal >= 0;
        var parts = new List<Part>
        {
            new("copy", L("Votre copie du jeu", "Your copy of the game"), z.Copy, Res("Blue")),
            new("built", L("Le jeu construit pour ce PC", "The game built for this PC"), z.Built, Res("BlueEdge")),
            new("shaders", L("Shaders préparés", "Prepared shaders"), z.Shaders, Res("Yellow")),
            new("relink", L("Fichiers de ReLink", "ReLink's own files"), Math.Max(0, z.ReLinkTotal), Res("YellowEdge")),
            new("saves", L("Sauvegardes", "Saves"), z.Saves, SavesColour),
            new("mods", "Mods", z.Mods, Res("Green")),
            new("shots", L("Captures d'écran et journaux", "Screenshots and logs"), z.Shots, Res("GreenEdge")),
        };
        var P = parts.ToDictionary(p => p.Key);
        var gameBytes = parts.Where(p => p.Key != "relink").Sum(p => p.Bytes);
        var total = gameBytes + P["relink"].Bytes;
        var freeable = known ? Math.Max(0, z.ReLinkFreeable) : 0;
        var canFree = freeable >= 100L << 20;
        var need = Storage.BuildFilesBytes + (2L << 30);
        var low = z.DiskFree >= 0 && z.DiskFree < need;

        // three tiles: what ReLink takes, what can go, what is left
        var tiles = new UniformGrid { Rows = 1, Columns = 3, Margin = new Thickness(0, 2, -8, 14) };
        tiles.Children.Add(Tile(L("ReLink occupe", "ReLink takes"), known ? Bytes(total) : Bytes(gameBytes) + "…",
                                known ? L($"dont {Bytes(gameBytes)} pour le jeu", $"{Bytes(gameBytes)} of it for the game") : L("mesure en cours…", "measuring…")));
        tiles.Children.Add(Tile(L("Libérable sans risque", "Safe to free"), known ? Bytes(freeable) : "…",
                                !known ? L("mesure en cours…", "measuring…") : canFree ? L("le jeu reste jouable", "the game keeps playing") : L("rien à libérer", "nothing to free"),
                                canFree ? StorageLink(L("Libérer", "Free up"), () => _ = FreeReLinkFiles()) : null));
        tiles.Children.Add(Tile(z.Disk == "" ? L("Libre", "Free") : L($"Libre sur {z.Disk}", $"Free on {z.Disk}"), z.DiskFree < 0 ? "?" : Bytes(z.DiskFree),
                                z.DiskFree < 0 ? "" : low ? L($"trop peu pour une mise à jour (≈ {Bytes(need)})", $"too little for an update (≈ {Bytes(need)})")
                                                          : L("assez pour une mise à jour", "enough for an update"),
                                valueColour: low ? Res("Warn") : null));
        StorageList.Children.Add(tiles);

        // the disk: ReLink, the rest, free (ReLink's own folder counted when it is on the same disk)
        if (z.DiskTotal > 0 && z.DiskFree >= 0)
        {
            var sameDisk = string.Equals(Path.GetPathRoot(Storage.Base)?.TrimEnd('\\'), z.Disk, StringComparison.OrdinalIgnoreCase);
            var ours = gameBytes + (sameDisk ? P["relink"].Bytes : 0);
            var rest = Math.Max(0, z.DiskTotal - z.DiskFree - ours);
            StorageList.Children.Add(BarHead(L($"Disque {z.Disk} · {Bytes(z.DiskTotal)}", $"Disk {z.Disk} · {Bytes(z.DiskTotal)}"),
                                             (Res("Blue"), "ReLink"), (Res("Groove"), L("Autres", "Other")), (Res("Field"), L("Libre", "Free"))));
            StorageList.Children.Add(Bar(10, new[] { (ours, Res("Blue"), "ReLink · " + Bytes(ours)), (rest, Res("Groove"), L("Autres · ", "Other · ") + Bytes(rest)),
                                                     (z.DiskFree, Res("Field"), L("Libre · ", "Free · ") + Bytes(z.DiskFree)) }, null));
        }

        // ReLink alone, at 100 %: on a big disk it is a sliver in the bar above
        StorageList.Children.Add(BarHead(L("Répartition de ReLink", "What ReLink holds"), (null, known ? Bytes(total) : "…")));
        var segs = new List<Border>();
        StorageList.Children.Add(Bar(20, parts.Select(p => (p.Bytes, p.Colour, $"{p.Name} · {Bytes(p.Bytes)}")).ToArray(), segs));
        for (var i = 0; i < parts.Count; i++)
        {
            var key = parts[i].Key;
            segs[i].MouseEnter += (_, _) => Highlight(key);
            segs[i].MouseLeave += (_, _) => Highlight(null);
        }
        var max = Math.Max(1, parts.Max(p => p.Bytes));

        // the game
        Group(L("Le jeu", "The game"), P["copy"].Bytes + P["built"].Bytes);
        var copy = PartRow(P["copy"], max, segs[0], DumpHint(dump), out var copyBody);
        var (chipText, chipKind) = DumpChip(dump);
        ((WrapPanel)copyBody.Children[0]).Children.Add(Chip(chipText, chipKind));
        var copyLinks = new List<Button>();
        var readme = Path.Combine(folder, "mods", "00-dump-repair", "README.txt");
        if (File.Exists(readme)) copyLinks.Add(StorageLink(L("Voir le détail", "See the details"), () => Open(readme)));
        copyLinks.Add(StorageLink(dump == null ? L("Vérifier maintenant", "Check it now") : L("Vérifier de nouveau", "Check again"), () => _ = CheckDump(folder)));
        Links(copyBody, copyLinks.ToArray());
        copyBusy = new RowBusy(copyBody);
        PartRow(P["built"], max, segs[1], L("Son programme, ses bibliothèques et ses données. Nécessaire pour jouer.", "Its program, libraries and data. Needed to play."), out _);

        // what comes back on its own
        Group(L("Préparé automatiquement · se refait seul", "Made automatically · comes back on its own"), P["shaders"].Bytes + P["relink"].Bytes);
        PartRow(P["shaders"], max, segs[2],
            (z.Programs > 0 ? L($"Dont {Bytes(z.Programs)} de programmes pour votre carte graphique, contre les saccades. ", $"{Bytes(z.Programs)} of it is programs for your graphics card, against stutter. ") : "") +
            L("Si des objets s'affichent mal (tout blancs), videz-les : le prochain lancement les prépare de nouveau (10 à 15 min).",
              "If objects look wrong (all white), empty them: the next start prepares them again (10 to 15 min)."), out var shadersBody);
        Links(shadersBody, StorageLink(L("Vider et préparer de nouveau…", "Empty and prepare again…"), () => { PrepareShadersAgain(this, new RoutedEventArgs()); ShowStoragePage(); }));
        var where = Storage.WorkChosen ? L($"{Storage.Base} et {Storage.Work}", $"{Storage.Base} and {Storage.Work}") : Storage.Base;
        PartRow(P["relink"], max, segs[3],
            !known ? L($"Le lanceur et ses outils, dans {where}. Mesure en cours…", $"The launcher and its tools, in {where}. Measuring…")
            : canFree ? L($"Le lanceur et ses outils, dans {where}. {Bytes(freeable)} ne servent qu'à accélérer la prochaine mise à jour.",
                          $"The launcher and its tools, in {where}. {Bytes(freeable)} of it only makes the next update quicker.")
            : L($"Le lanceur et ses outils, dans {where}.", $"The launcher and its tools, in {where}."), out var relinkBody, measuring: !known);
        if (canFree) Links(relinkBody, StorageLink(L($"Libérer {Bytes(freeable)}", $"Free up {Bytes(freeable)}"), () => _ = FreeReLinkFiles()));
        relinkBusy = new RowBusy(relinkBody);

        // the player's own
        Group(L("À vous · jamais supprimé", "Yours · never deleted"), P["saves"].Bytes + P["mods"].Bytes + P["shots"].Bytes);
        PartRow(P["saves"], max, segs[4],
            L("Vos parties. Exportez-les dans un .zip, ou importez celles d'un autre portage ou émulateur (Ryujinx, Eden, Hookshot, Longshot…) : elles remplacent tous vos emplacements, les vôtres étant d'abord copiées à part. La désinstallation les copie dans vos Documents.",
              "Your games. Export them to a .zip, or import those of another port or emulator (Ryujinx, Eden, Hookshot, Longshot…): they replace all your slots, yours copied aside first. Uninstalling copies them to your Documents."), out var savesBody);
        SavesRow(savesBody, folder);
        PartRow(P["mods"], max, segs[5], L("Textures, modèles, sons et patchs que vous avez ajoutés.", "Textures, models, sounds and patches you added."), out var modsBody);
        Links(modsBody, StorageLink(L("Ouvrir", "Open"), () => OpenModsFolder(this, new RoutedEventArgs())));
        PartRow(P["shots"], max, segs[6], L("Les captures prises en jeu, et les journaux des derniers lancements (joints aux rapports).", "The pictures taken in the game, and the logs of the last starts (sent with reports)."), out var shotsBody);
        Links(shotsBody, StorageLink(L("Ouvrir", "Open"), () => OpenSub(folder, "screenshots")));

        // managing the game: Uninstall apart, on the right
        Group(L("Gérer le jeu", "Manage the game"), -1);
        var manage = new StackPanel();
        var buttons = new DockPanel { LastChildFill = false };
        var uninstall = StorageLink(L("Désinstaller…", "Uninstall…"), UninstallClick, warn: true);
        uninstall.Margin = new Thickness(0);
        DockPanel.SetDock(uninstall, Dock.Right);
        buttons.Children.Add(uninstall);
        buttons.Children.Add(StorageLink(L("Déplacer le jeu…", "Move the game…"), MoveGameClick));
        buttons.Children.Add(StorageLink(L("Créer un rapport", "Make a report"), () => OpenReport(this, new RoutedEventArgs())));
        manage.Children.Add(buttons);
        manage.Children.Add(new TextBlock
        {
            Style = St("RowHint"),
            Text = L("Déplacer : vers un autre dossier ou disque ; sauvegardes, réglages, mods et shaders suivent, les raccourcis sont refaits. Désinstaller : vos sauvegardes sont d'abord copiées dans vos Documents.",
                     "Move: to another folder or disk; saves, settings, mods and shaders go with it, the shortcuts are made again. Uninstall: your saves are copied to your Documents first."),
        });
        manageBusy = new RowBusy(manage);
        StorageList.Children.Add(new Border { Style = St("Row"), Child = manage });
    }

    static readonly Brush SavesColour = Frozen(Color.FromRgb(0x2C, 0x66, 0x39));   // (the darkest green: the most precious)

    static Brush Frozen(Color c) { var b = new SolidColorBrush(c); b.Freeze(); return b; }

    /// A long path, its start and end kept: C:\Users\…\Games\ReLink
    static string ShortPath(string path, int max)
    {
        if (path.Length <= max) return path;
        var parts = path.Split('\\');
        if (parts.Length < 4) return path[..(max / 2)] + "…" + path[^(max / 2)..];
        var head = parts[0] + "\\" + parts[1];
        var tail = parts[^1];
        for (var i = parts.Length - 2; i > 1 && head.Length + tail.Length + parts[i].Length + 3 <= max; i--) tail = parts[i] + "\\" + tail;
        return head + "\\…\\" + tail;
    }

    Border Tile(string label, string value, string sub, Button? action = null, Brush? valueColour = null)
    {
        var panel = new StackPanel
        {
            Children =
            {
                new TextBlock { Text = label, FontFamily = (FontFamily)FindResource("Text"), FontSize = 12, Foreground = Res("HelpInk") },
                new TextBlock { Text = value, FontFamily = (FontFamily)FindResource("Text"), FontSize = 22, FontWeight = FontWeights.SemiBold, Foreground = valueColour ?? Res("Bone"), Margin = new Thickness(0, 2, 0, 0) },
            },
        };
        if (sub != "") panel.Children.Add(new TextBlock { Text = sub, FontFamily = (FontFamily)FindResource("Text"), FontSize = 12, Foreground = valueColour ?? Res("BoneSoft"), TextWrapping = TextWrapping.Wrap });
        if (action != null) { action.Margin = new Thickness(0, 4, 0, 0); action.HorizontalAlignment = HorizontalAlignment.Left; panel.Children.Add(action); }
        return new Border { Background = Res("Card"), CornerRadius = new CornerRadius(6), Padding = new Thickness(12, 9, 12, 10), Margin = new Thickness(0, 0, 8, 0), Child = panel };
    }

    /// Over a bar: its name on the left, a legend (colour, word) or a figure on the right
    static DockPanel BarHead(string title, params (Brush? Colour, string Text)[] legend)
    {
        var head = new DockPanel { Margin = new Thickness(2, 0, 0, 4), LastChildFill = false };
        var right = new StackPanel { Orientation = Orientation.Horizontal };
        foreach (var (colour, text) in legend)
        {
            if (colour != null)
                right.Children.Add(new Border { Width = 9, Height = 9, CornerRadius = new CornerRadius(2), Background = colour, BorderBrush = Res("Groove"), BorderThickness = new Thickness(colour == Res("Field") ? 1 : 0),
                                                Margin = new Thickness(12, 0, 5, 0), VerticalAlignment = VerticalAlignment.Center });
            right.Children.Add(new TextBlock { Text = text, FontSize = 12, Foreground = Res("HelpInk"), FontWeight = colour == null ? FontWeights.SemiBold : FontWeights.Normal });
        }
        DockPanel.SetDock(right, Dock.Right);
        head.Children.Add(right);
        head.Children.Add(new TextBlock { Text = title, FontSize = 12, Foreground = Res("HelpInk") });
        return head;
    }

    /// A bar of segments, each as wide as its bytes (a thin one stays visible), rounded at its ends
    static Border Bar(double height, (long Bytes, Brush Colour, string Tip)[] segments, List<Border>? made)
    {
        var grid = new Grid();
        foreach (var (bytes, colour, tip) in segments)
        {
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(Math.Max(bytes, 0), GridUnitType.Star), MinWidth = bytes > 0 ? 3 : 0 });
            var seg = new Border { Background = colour, ToolTip = new ToolTip { Style = St("Tip"), Content = tip }, Margin = new Thickness(0, 0, 1, 0) };
            Grid.SetColumn(seg, grid.ColumnDefinitions.Count - 1);
            grid.Children.Add(seg);
            made?.Add(seg);
        }
        var bar = new Border { Height = height, Background = Res("Field"), BorderBrush = Res("Rule"), BorderThickness = new Thickness(1), Child = grid, Margin = new Thickness(0, 0, 0, 12) };
        bar.SizeChanged += (_, e) => bar.Clip = new RectangleGeometry(new Rect(e.NewSize), 4, 4);
        return bar;
    }

    void Group(string title, long bytes)
    {
        var head = new DockPanel { LastChildFill = false };
        if (bytes >= 0)
        {
            var size = new TextBlock { Text = Bytes(bytes), Style = St("Section"), Margin = new Thickness(0, 16, 12, 4) };
            DockPanel.SetDock(size, Dock.Right);
            head.Children.Add(size);
        }
        head.Children.Add(new TextBlock { Text = title, Style = St("Section") });
        StorageList.Children.Add(head);
    }

    /// A row: its colour, what it is and what it is for (body: links and states go there), a bar beside the biggest, its size
    Border PartRow(Part p, long max, Border seg, string hint, out StackPanel body, bool measuring = false)
    {
        var grid = new Grid();
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(20) });
        grid.ColumnDefinitions.Add(new ColumnDefinition());
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(96) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(78) });
        grid.Children.Add(new Border { Width = 10, Height = 10, CornerRadius = new CornerRadius(3), Background = p.Colour, VerticalAlignment = VerticalAlignment.Top, HorizontalAlignment = HorizontalAlignment.Left, Margin = new Thickness(0, 6, 0, 0) });
        body = new StackPanel { Margin = new Thickness(0, 0, 12, 0) };
        body.Children.Add(new WrapPanel { Children = { new TextBlock { Text = p.Name, Style = St("RowLabel") } } });
        body.Children.Add(new TextBlock { Text = hint, Style = St("RowHint") });
        Grid.SetColumn(body, 1);
        grid.Children.Add(body);
        var mini = new Grid { Height = 6, VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(0, 8, 0, 0) };
        mini.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(Math.Max(p.Bytes, 0), GridUnitType.Star), MinWidth = p.Bytes > 0 ? 2 : 0 });
        mini.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(Math.Max(max - p.Bytes, 0), GridUnitType.Star) });
        var fill = new Border { Background = p.Colour };
        mini.Children.Add(fill);
        var track = new Border { Background = Res("Track"), Child = mini, VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(0, 7, 0, 0), Height = 6 };
        track.SizeChanged += (_, e) => track.Clip = new RectangleGeometry(new Rect(e.NewSize), 3, 3);
        mini.Margin = new Thickness(0);
        Grid.SetColumn(track, 2);
        grid.Children.Add(track);
        var size = new TextBlock { Text = measuring ? "…" : Bytes(p.Bytes), Style = St("RowLabel"), FontWeight = FontWeights.SemiBold, HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Top };
        Grid.SetColumn(size, 3);
        grid.Children.Add(size);
        var row = new Border { Style = St("Row"), Child = grid, Padding = new Thickness(12, 9, 12, 9) };
        row.MouseEnter += (_, _) => Highlight(p.Key);
        row.MouseLeave += (_, _) => Highlight(null);
        StorageList.Children.Add(row);
        storageParts[p.Key] = (seg, row);
        return row;
    }

    /// Pointing at a row or a segment: it stands out in both places
    void Highlight(string? key)
    {
        foreach (var (k, (seg, row)) in storageParts)
        {
            seg.Opacity = key == null || k == key ? 1 : 0.3;
            row.Background = k == key ? Res("HoverRow") : Brushes.Transparent;
        }
    }

    static void Links(StackPanel body, params Button[] links)
    {
        var panel = new WrapPanel { Margin = new Thickness(0, 6, 0, 0) };
        foreach (var l in links) panel.Children.Add(l);
        body.Children.Add(panel);
    }

    enum ChipKind { Good, Gold, Red, Grey }

    static Border Chip(string text, ChipKind kind)
    {
        var (bg, edge, ink) = kind switch
        {
            ChipKind.Good => (Res("GreenTint"), Res("GreenEdge"), Res("Green")),
            ChipKind.Gold => (Res("YellowTint"), Res("YellowEdge"), Res("Bone")),   // (the theme's own ink: the yellow is too pale for words on either ground)
            ChipKind.Red => (Res("RedTint"), Res("RedEdge"), Res("Red")),
            _ => (Res("Card"), Res("Groove"), Res("HelpInk")),
        };
        return new Border
        {
            Background = bg, BorderBrush = edge, BorderThickness = new Thickness(1), CornerRadius = new CornerRadius(4), Padding = new Thickness(7, 1, 7, 2),
            Margin = new Thickness(10, 1, 0, 0), VerticalAlignment = VerticalAlignment.Center,
            Child = new TextBlock { Text = text, FontSize = 12, FontWeight = FontWeights.SemiBold, Foreground = ink },
        };
    }

    /// The copy's state in a word or three: intact, textures replaced (the game works), files damaged (a new dump needed)
    static (string, ChipKind) DumpChip(DumpState? d)
    {
        if (d == null) return (L("Pas encore vérifiée", "Not checked yet"), ChipKind.Grey);
        if (d.TexturesDamaged == 0 && d.OtherDamaged == 0) return (L("Intacte", "Intact"), ChipKind.Good);
        var broken = d.NoStandIn + d.OtherDamaged;
        if (broken > 0) return (L($"{broken} fichier(s) abîmé(s)", $"{broken} damaged file(s)"), ChipKind.Red);
        return (L($"{d.StandIns} texture(s) remplacée(s)", $"{d.StandIns} texture(s) replaced"), ChipKind.Gold);
    }

    static string DumpHint(DumpState? d)
    {
        if (d == null)
            return L("Les fichiers du jeu que ReLink a gardés : le jeu les lit, les mises à jour repartent d'eux. Pas encore vérifiés avec cette version de ReLink.",
                     "The game files ReLink kept: the game reads them, updates build from them. Not checked yet with this version of ReLink.");
        if (d.TexturesDamaged == 0 && d.OtherDamaged == 0)
            return L($"Les fichiers du jeu que ReLink a gardés : le jeu les lit, les mises à jour repartent d'eux. {d.Checked:N0} fichiers vérifiés.",
                     $"The game files ReLink kept: the game reads them, updates build from them. {d.Checked:N0} files checked.");
        if (d.NoStandIn + d.OtherDamaged == 0)
            return L("Des textures abîmées de votre copie sont remplacées par des textures proches : le jeu marche, quelques surfaces peuvent différer.",
                     "Some damaged textures of your copy are replaced by close ones: the game works, a few surfaces can differ.");
        return L("Des fichiers de votre copie sont abîmés et rien ne peut les remplacer : le jeu peut rester bloqué (écran noir, zone qui ne charge pas). Refaites un dump de votre jeu pour retrouver les vrais fichiers.",
                 "Some files of your copy are damaged and nothing can replace them: the game can get stuck (a black screen, an area that never loads). Dump your game again to get the real files back.");
    }

    /// What a row is doing, said in it: a line, and a bar (its share, or pulsing while the share is unknown)
    sealed class RowBusy
    {
        readonly StackPanel box = new() { Margin = new Thickness(0, 6, 0, 0), Visibility = Visibility.Collapsed };
        readonly TextBlock line = new() { FontSize = 13, TextWrapping = TextWrapping.Wrap };
        readonly ColumnDefinition done = new(), rest = new();
        readonly Border fill = new() { Background = Res("Blue") };
        readonly Border track;

        public RowBusy(Panel into)
        {
            var grid = new Grid();
            grid.ColumnDefinitions.Add(done);
            grid.ColumnDefinitions.Add(rest);
            grid.Children.Add(fill);
            track = new Border { Height = 5, Background = Res("Track"), Child = grid, Margin = new Thickness(0, 4, 0, 0), MaxWidth = 360, HorizontalAlignment = HorizontalAlignment.Left, Width = 360 };
            track.SizeChanged += (_, e) => track.Clip = new RectangleGeometry(new Rect(e.NewSize), 2.5, 2.5);
            box.Children.Add(line);
            box.Children.Add(track);
            into.Children.Add(box);
        }

        /// share: 0 to 1, null while unknown (the bar pulses), NaN for the line alone; bad: the line in red
        public void Show(string text, double? share, bool bad = false)
        {
            box.Visibility = Visibility.Visible;
            line.Text = text;
            line.Foreground = bad ? Res("Warn") : Res("HelpInk");
            fill.BeginAnimation(UIElement.OpacityProperty, null);
            fill.Opacity = 1;
            if (share is double v && double.IsNaN(v)) { track.Visibility = Visibility.Collapsed; return; }
            track.Visibility = Visibility.Visible;
            if (share is double f)
            {
                done.Width = new GridLength(Math.Clamp(f, 0, 1), GridUnitType.Star);
                rest.Width = new GridLength(1 - Math.Clamp(f, 0, 1), GridUnitType.Star);
                return;
            }
            done.Width = new GridLength(1, GridUnitType.Star);
            rest.Width = new GridLength(0, GridUnitType.Star);
            fill.BeginAnimation(UIElement.OpacityProperty, new DoubleAnimation(0.25, 1, TimeSpan.FromMilliseconds(700)) { AutoReverse = true, RepeatBehavior = RepeatBehavior.Forever });
        }
    }

    Button StorageLink(string text, Action click, bool warn = false)
    {
        var b = new Button { Style = St("Link"), Content = text, Margin = new Thickness(0, 0, 22, 0) };
        if (warn) b.Foreground = Res("Warn");
        b.Click += (_, _) => { if (!storageBusy) click(); };
        return b;
    }

    static void OpenSub(string folder, string sub, string? fallback = null)
    {
        var path = Path.Combine(folder, sub);
        if (!Directory.Exists(path) && fallback != null) path = Path.Combine(folder, fallback);
        if (!Directory.Exists(path)) path = folder;
        Open(path);
    }

    async Task FreeReLinkFiles()
    {
        storageBusy = true;
        relinkBusy?.Show(L("Libération…", "Freeing…"), null);
        var left = await Task.Run(Storage.Free);
        storageBusy = false;
        relinkMeasured = null;
        ShowStoragePage();
        if (left >= 100L << 20)
            MainNote.Text = L($"{Bytes(left)} n'ont pas pu être supprimés : un fichier est utilisé. Fermez le jeu et réessayez.",
                              $"{Bytes(left)} could not be deleted: a file is in use. Close the game and try again.");
    }

    /// tools/dump_repair.py run again on the folder's copy: the stand-ins made again and dump_state.txt written
    async Task CheckDump(string folder)
    {
        var tools = Tools.Find();
        var script = tools == null ? null : Path.Combine(tools.Root, "tools", "dump_repair.py");
        if (tools == null || !File.Exists(script))
        {
            copyBusy?.Show(L("Les outils de ReLink sont introuvables : réparez ReLink.", "ReLink's tools were not found: repair ReLink."), double.NaN, bad: true);
            return;
        }
        storageBusy = true;
        copyBusy?.Show(L("Vérification de chaque fichier de votre copie… (une à deux minutes la première fois)", "Checking every file of your copy… (a minute or two the first time)"), null);
        var si = new ProcessStartInfo(tools.Python) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
        foreach (var a in tools.PythonArgs ?? Array.Empty<string>()) si.ArgumentList.Add(a);
        si.ArgumentList.Add("-I");
        si.ArgumentList.Add(script);
        si.ArgumentList.Add(Path.Combine(folder, "romfs"));
        si.ArgumentList.Add(Path.Combine(folder, "mods", "00-dump-repair"));
        var ok = await Task.Run(() =>
        {
            try
            {
                using var p = Process.Start(si)!;
                p.StandardOutput.ReadToEnd();
                p.StandardError.ReadToEnd();
                p.WaitForExit();
                return p.ExitCode == 0;
            }
            catch (Exception) { return false; }
        });
        storageBusy = false;
        if (!ok)
        {
            copyBusy?.Show(L("La vérification n'a pas abouti.", "The check did not finish."), double.NaN, bad: true);
            return;
        }
        ShowStoragePage();
    }

    // ---------------------------------------------------------------- what in a game folder is ReLink's

    /// The entries a build and the game make at the top of a game folder. Only these are moved or deleted: a folder that also
    /// holds anything else (an install chosen as D:\Games, beside other games) is never taken whole
    static readonly string[] OwnNames =
    {
        "romfs", ".relink_exefs", ".relink_romfs", ".relink_previous", "bin", "mods", "prompts", "screenshots", "teleport_pictures", "user",
        "vcrt", "wheel", "image.bin", "language.txt", "ReLink.exe", "teleport_places.bin", "LICENSE-FidelityFX.txt", "SDL2.dll", "SDL3.dll",
    };
    static readonly Regex OwnPattern = new(@"^(relink.*|amd_fidelityfx_.*\.dll|nvngx.*\.dll|teleport_.*)$", RegexOptions.IgnoreCase);

    static bool Own(string name) => OwnNames.Contains(name, StringComparer.OrdinalIgnoreCase) || OwnPattern.IsMatch(name);

    /// The folder's top entries that are not ReLink's
    static List<string> Others(string folder)
    {
        try { return Directory.EnumerateFileSystemEntries(folder).Select(Path.GetFileName).Where(n => n != null && !Own(n)).Select(n => n!).ToList(); }
        catch (Exception) { return new List<string>(); }
    }

    /// path is folder or inside it
    static bool Under(string path, string folder)
    {
        try
        {
            var p = Path.GetFullPath(path).TrimEnd('\\') + "\\";
            var f = Path.GetFullPath(folder).TrimEnd('\\') + "\\";
            return p.StartsWith(f, StringComparison.OrdinalIgnoreCase);
        }
        catch (Exception) { return false; }
    }

    bool GameRunning() => game != null || runner != null || Process.GetProcessesByName("relink-game").Length > 0;

    /// After a move or an uninstall's ShowHome: the Storage page again, measured anew (already lit, checking it shows nothing)
    void BackToStorage()
    {
        if (NavStorage.IsChecked == true) ShowStoragePage(false);
        else NavStorage.IsChecked = true;
    }

    // ---------------------------------------------------------------- moving the game

    async void MoveGameClick()
    {
        var from = s.Folder.TrimEnd('\\', '/');
        if (GameRunning())
        {
            MessageBox.Show(this, L("Fermez le jeu (et attendez la fin d'une installation) d'abord.", "Close the game (and wait for an install to end) first."), Texts.Name);
            return;
        }
        var others = Others(from);
        if (others.Count > 0)
        {
            MessageBox.Show(this, L($"Le dossier du jeu contient aussi d'autres fichiers ({string.Join(", ", others.Take(3))}{(others.Count > 3 ? "…" : "")}) : ReLink ne le déplace pas, pour ne rien emporter qui ne soit pas à lui. Installez de nouveau le jeu au nouvel emplacement.",
                                    $"The game folder also holds other files ({string.Join(", ", others.Take(3))}{(others.Count > 3 ? "…" : "")}): ReLink does not move it, so as to take nothing that is not its own. Install the game again in the new place."), Texts.Name);
            return;
        }
        var picked = PickFolder(L("Choisir où déplacer le jeu", "Choose where the game goes"));
        if (picked == null) return;
        var to = Path.Combine(picked, Path.GetFileName(from));
        string full;
        try { full = Path.GetFullPath(to).TrimEnd('\\'); } catch (Exception) { return; }
        if (string.Equals(full, from, StringComparison.OrdinalIgnoreCase) || full.StartsWith(from + "\\", StringComparison.OrdinalIgnoreCase))
        {
            MessageBox.Show(this, L("Choisissez un dossier en dehors du dossier du jeu.", "Choose a folder outside the game folder."), Texts.Name);
            return;
        }
        if (Directory.Exists(full) && Directory.EnumerateFileSystemEntries(full).Any())
        {
            MessageBox.Show(this, L($"{full} existe déjà et n'est pas vide.", $"{full} already exists and is not empty."), Texts.Name);
            return;
        }
        var sameDisk = string.Equals(Path.GetPathRoot(full), Path.GetPathRoot(from), StringComparison.OrdinalIgnoreCase);
        var bytes = await Task.Run(() => DirBytes(from));
        var free = Storage.FreeOn(picked);
        if (!sameDisk && free >= 0 && free < bytes + (1L << 30))
        {
            MessageBox.Show(this, L($"Le jeu fait {Bytes(bytes)} ; {Path.GetPathRoot(full)} n'a que {Bytes(free)} libres.", $"The game takes {Bytes(bytes)}; {Path.GetPathRoot(full)} has only {Bytes(free)} free."), Texts.Name);
            return;
        }
        if (MessageBox.Show(this, L($"Déplacer le jeu ({Bytes(bytes)}) vers {full} ?{(sameDisk ? "" : " La copie vers un autre disque prend quelques minutes ; ne fermez pas ReLink pendant ce temps.")}",
                                    $"Move the game ({Bytes(bytes)}) to {full}?{(sameDisk ? "" : " Copying to another disk takes a few minutes; do not close ReLink meanwhile.")}"),
                            Texts.Name, MessageBoxButton.YesNo) != MessageBoxResult.Yes)
            return;

        storageBusy = true;
        UpdateSide();
        MainButton.IsEnabled = HeroPlay.IsEnabled = false;
        manageBusy?.Show(L("Déplacement du jeu…", "Moving the game…"), sameDisk ? null : 0);
        var progress = new Progress<double>(f => manageBusy?.Show(L($"Déplacement du jeu : {(int)(f * 100)} %", $"Moving the game: {(int)(f * 100)} %"), f));
        string? failure = null;
        string? leftBehind = null;
        await Task.Run(() =>
        {
            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(full)!);
                if (sameDisk)
                {
                    if (Directory.Exists(full)) Directory.Delete(full);   // (empty: checked above)
                    Directory.Move(from, full);
                    return;
                }
                CopyTree(from, full, bytes, progress);
            }
            catch (Exception e)
            {
                failure = e.Message;
                if (!sameDisk) try { Directory.Delete(full, true); } catch (Exception) { }   // (the copy's start: the game stays where it was)
                return;
            }
            try { Directory.Delete(from, true); }
            catch (Exception e) { leftBehind = e.Message; }
        });
        storageBusy = false;
        if (failure != null)
        {
            MessageBox.Show(this, L($"Le jeu n'a pas été déplacé ({failure}). Il reste dans {from}.", $"The game was not moved ({failure}). It stays in {from}."), Texts.Name);
            ShowHome();
            CheckLatest();
            BackToStorage();
            return;
        }
        s.Folder = full;
        try { s.Save(); } catch (Exception) { }
        Finder.RefreshShortcuts(full);
        ShowHome();
        CheckLatest();
        BackToStorage();   // (its first line says where the game now is; the card's line is the version check's)
        if (leftBehind != null)
            MessageBox.Show(this, L($"Jeu déplacé dans {full}. L'ancien dossier n'a pas pu être supprimé en entier ({leftBehind}) : supprimez {from} vous-même.",
                                    $"Game moved to {full}. The old folder could not be deleted whole ({leftBehind}): delete {from} yourself."), Texts.Name);
    }

    /// Every file copied, sizes checked; an exception stops it
    static void CopyTree(string from, string to, long total, IProgress<double> progress)
    {
        long done = 0;
        var last = DateTime.MinValue;
        foreach (var dir in Directory.EnumerateDirectories(from, "*", SearchOption.AllDirectories))
            Directory.CreateDirectory(Path.Combine(to, Path.GetRelativePath(from, dir)));
        Directory.CreateDirectory(to);
        foreach (var file in Directory.EnumerateFiles(from, "*", SearchOption.AllDirectories))
        {
            var dest = Path.Combine(to, Path.GetRelativePath(from, file));
            File.Copy(file, dest, false);
            var len = new FileInfo(file).Length;
            if (new FileInfo(dest).Length != len) throw new IOException(L($"{dest} n'a pas été copié en entier", $"{dest} was not copied whole"));
            done += len;
            if (DateTime.Now - last > TimeSpan.FromMilliseconds(250))
            {
                last = DateTime.Now;
                progress.Report(total > 0 ? (double)done / total : 0);
            }
        }
    }

    // ---------------------------------------------------------------- uninstalling

    void UninstallClick()
    {
        var folder = s.Folder;
        if (GameRunning())
        {
            MessageBox.Show(this, L("Fermez le jeu (et attendez la fin d'une installation) d'abord.", "Close the game (and wait for an install to end) first."), Texts.Name);
            return;
        }
        var removeGame = new CheckBox { Content = L($"Le jeu installé ({folder})", $"The installed game ({folder})"), IsChecked = true, Margin = new Thickness(0, 10, 0, 0), Foreground = Res("Bone") };
        var removeTools = new CheckBox { Content = L($"ReLink lui-même et ses outils ({Storage.Base})", $"ReLink itself and its tools ({Storage.Base})"), IsChecked = true, Margin = new Thickness(0, 6, 0, 0), Foreground = Res("Bone") };
        var savesTo = SavesBackupFolder();
        var body = new StackPanel
        {
            Children =
            {
                new TextBlock { Text = L("Que faut-il retirer de ce PC ? Les raccourcis sont retirés dans tous les cas.", "What should go from this PC? The shortcuts go in any case."), Style = St("Body") },
                removeGame, removeTools,
            },
        };
        // (a game folder that also holds other things, an install chosen as D:\Games beside other games: its "bin", "mods" or
        // "user" may not be ReLink's, so nothing in it is deleted, as a move does not take it)
        var others = folder != "" && Directory.Exists(folder) ? Others(folder) : new List<string>();
        var inTools = folder != "" && (Under(folder, Storage.Base) || (Storage.WorkChosen && Under(folder, Storage.Work)));
        if (others.Count > 0 && !inTools)
        {
            removeGame.IsChecked = false;
            removeGame.IsEnabled = false;
            body.Children.Add(new TextBlock { Text = L($"Le dossier du jeu contient aussi d'autres fichiers ({string.Join(", ", others.Take(3))}{(others.Count > 3 ? "…" : "")}) : ReLink n'y supprime rien, pour ne rien effacer qui ne soit pas à lui. Supprimez vous-même ce qui est au jeu.",
                                                      $"The game folder also holds other files ({string.Join(", ", others.Take(3))}{(others.Count > 3 ? "…" : "")}): ReLink deletes nothing in it, so as to erase nothing that is not its own. Delete the game's files yourself."),
                                              Style = St("RowHint"), Foreground = Res("Warn"), Margin = new Thickness(0, 12, 0, 0) });
        }
        if (inTools)   // (the game is inside ReLink's own folder: it goes with ReLink, its saves first copied)
            removeTools.Content = L($"ReLink lui-même et ses outils ({Storage.Base}), avec le jeu qui y est installé",
                                    $"ReLink itself and its tools ({Storage.Base}), with the game installed there");
        body.Children.Add(new TextBlock { Text = L($"Vos sauvegardes sont d'abord copiées dans {savesTo}. Votre fichier .nup ou vos dossiers romfs et exefs d'origine ne sont pas touchés.",
                                                   $"Your saves are first copied to {savesTo}. Your .nup file or original romfs and exefs folders are not touched."), Style = St("RowHint"), Margin = new Thickness(0, 12, 0, 0) });
        if (!Ask(L("Désinstaller Project ReLink", "Uninstall Project ReLink"), body, L("Désinstaller", "Uninstall"), L("Annuler", "Cancel"), warn: true)) return;
        var tools = removeTools.IsChecked == true;
        var dropGame = removeGame.IsChecked == true || (tools && inTools);   // (ReLink's folder going takes the game: its saves are copied first)
        if (!dropGame && !tools) return;

        Finder.Shortcuts(folder, false, false);
        var notes = new List<string>();
        if (dropGame && Directory.Exists(folder))
        {
            var saves = Path.Combine(folder, "user", "save");
            try
            {
                if (Directory.Exists(saves) && Directory.EnumerateFileSystemEntries(saves).Any())
                {
                    CopyTree(saves, savesTo, 0, new Progress<double>());
                    notes.Add(L($"Sauvegardes copiées dans {savesTo}.", $"Saves copied to {savesTo}."));
                }
            }
            catch (Exception e)
            {
                MessageBox.Show(this, L($"Les sauvegardes n'ont pas pu être copiées ({e.Message}) : rien n'a été supprimé.", $"The saves could not be copied ({e.Message}): nothing was deleted."), Texts.Name);
                return;
            }
            var stayed = new List<string>();
            foreach (var entry in Directory.EnumerateFileSystemEntries(folder).ToList())
            {
                var name = Path.GetFileName(entry);
                if (!Own(name)) { stayed.Add(name); continue; }
                try
                {
                    if (Directory.Exists(entry)) Directory.Delete(entry, true);
                    else File.Delete(entry);
                }
                catch (Exception) { stayed.Add(name); }
            }
            try { if (!Directory.EnumerateFileSystemEntries(folder).Any()) Directory.Delete(folder); } catch (Exception) { }
            if (stayed.Count > 0)
                notes.Add(L($"Restés dans {folder} (pas à ReLink, ou utilisés) : {string.Join(", ", stayed.Take(5))}{(stayed.Count > 5 ? "…" : "")}.",
                            $"Left in {folder} (not ReLink's, or in use): {string.Join(", ", stayed.Take(5))}{(stayed.Count > 5 ? "…" : "")}."));
            s.Folder = "";
        }
        if (!tools)
        {
            try { s.Save(); } catch (Exception) { }
            MessageBox.Show(this, string.Join("\n\n", notes.Prepend(L("Le jeu est désinstallé.", "The game is uninstalled."))), Texts.Name);
            ShowInstall();
            CheckAll();
            return;
        }
        MessageBox.Show(this, string.Join("\n\n", notes.Prepend(L("ReLink va se fermer et retirer ses fichiers.", "ReLink will close and remove its files."))), Texts.Name);
        // (a build files folder the player chose: only what builds make in it goes, as Storage.MoveWork does, then the folder if
        // empty; never the whole of a path read from work.txt. This app runs from ReLink's own folder, always %LOCALAPPDATA%\ReLink:
        // a hidden command deletes it once the app has closed)
        if (Storage.WorkChosen) Storage.DropWork();
        var cmd = $"ping -n 4 127.0.0.1 >nul & rmdir /s /q \"{Storage.Base}\"";
        try { Process.Start(new ProcessStartInfo("cmd.exe", "/c " + cmd) { CreateNoWindow = true, UseShellExecute = false, WorkingDirectory = Path.GetTempPath() }); } catch (Exception) { }
        Application.Current.Shutdown();
    }

    static string SavesBackupFolder() =>
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "Project ReLink", L("Sauvegardes", "Saves") + " " + DateTime.Now.ToString("yyyy-MM-dd HH'h'mm"));

    // ---------------------------------------------------------------- the report

    /// The side's report button: a zip on the desktop with what a report needs (the logs, the settings, the copy's state, the
    /// versions, the mods), the PC's paths and user name taken out, then GitHub's new issue page
    void OpenReport(object sender, RoutedEventArgs e)
    {
        string? zip = null;
        try { zip = MakeReport(); } catch (Exception) { }
        if (zip != null)
        {
            try { Process.Start(new ProcessStartInfo("explorer.exe", $"/select,\"{zip}\"") { UseShellExecute = false }); } catch (Exception) { }
            MainNote.Text = L($"Rapport créé sur le Bureau ({Path.GetFileName(zip)}) : joignez-le à votre signalement. Les chemins de votre PC et votre nom d'utilisateur y sont masqués.",
                              $"Report made on the desktop ({Path.GetFileName(zip)}): attach it to your report. Your PC's paths and user name are hidden in it.");
        }
        Open(RepoPage + "/issues/new/choose");
    }

    string MakeReport()
    {
        var folder = s.Folder;
        var desktop = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
        var zip = Path.Combine(desktop, $"ReLink report {DateTime.Now:yyyy-MM-dd HH'h'mm}.zip");
        var text = new StringBuilder();
        text.AppendLine($"Project ReLink report, {DateTime.Now:yyyy-MM-dd HH:mm}");
        text.AppendLine($"launcher: {Tools.Find()?.Version ?? "(source)"}; game folder built by: {(folder != "" ? Game.Version(folder) ?? "(source)" : "(none)")}");
        text.AppendLine($"Windows {Environment.OSVersion.Version}, {Environment.ProcessorCount} logical processors, {$"{GC.GetGCMemoryInfo().TotalAvailableMemoryBytes >> 20} MB of RAM"}");
        var (w, h, hz) = Native.CurrentMode();
        text.AppendLine($"display: {w}x{h} at {hz} Hz; controllers: {Native.PadsConnected()}");
        if (folder != "")
        {
            text.AppendLine($"free on the game's disk: {Bytes(Storage.FreeOn(folder))}");
            var dump = ReadDumpState(folder);
            text.AppendLine("copy of the game: " + (dump == null ? "not checked" : $"{dump.Checked} files checked, {dump.TexturesDamaged} damaged textures ({dump.StandIns} stand-ins), {dump.OtherDamaged} other damaged files {string.Join(" ", dump.Other)}"));
            var mods = FindMods(folder);
            text.AppendLine("mods: " + (mods.Count == 0 ? "none" : string.Join(", ", mods.Select(m => m.Name + (m.On ? "" : " (off)")))));
        }
        if (log.Length > 0)
        {
            var lines = log.ToString().Split('\n');
            text.AppendLine().AppendLine("---- the launcher's last install or update log").AppendLine(string.Join("\n", lines.Skip(Math.Max(0, lines.Length - 300))));
        }
        using (var z = ZipFile.Open(zip, ZipArchiveMode.Create))
        {
            void Add(string name, string content)
            {
                var entry = z.CreateEntry(name, CompressionLevel.Optimal);
                using var sw = new StreamWriter(entry.Open(), new UTF8Encoding(false));
                sw.Write(Redact(content, folder));
            }
            Add("report.txt", text.ToString());
            if (folder != "")
                foreach (var name in new[] { "relink_log.txt", "relink_log.1.txt", "relink_options.ini", "language.txt", "relink_env.txt", "relink_version.txt",
                                             "relink_driver_faults.txt", "relink_exefs_mods.txt", @"mods\00-dump-repair\README.txt", @"mods\00-dump-repair\dump_state.txt" })
                {
                    var path = Path.Combine(folder, name);
                    try
                    {
                        if (!File.Exists(path) || new FileInfo(path).Length > 64L << 20) continue;
                        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);   // (the game may be writing its log)
                        using var sr = new StreamReader(fs);
                        Add(name.Replace('\\', '/'), sr.ReadToEnd());
                    }
                    catch (Exception) { }
                }
        }
        return zip;
    }

    /// The PC's own names out of a text: the game folder, the user's folder and the user name
    static string Redact(string text, string folder)
    {
        var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        foreach (var (path, stand) in new[] { (folder, "<game folder>"), (home, "<user folder>") })
        {
            if (path.Length < 4) continue;
            text = Regex.Replace(text, Regex.Escape(path.TrimEnd('\\')), stand, RegexOptions.IgnoreCase);
            text = Regex.Replace(text, Regex.Escape(path.TrimEnd('\\').Replace('\\', '/')), stand, RegexOptions.IgnoreCase);
        }
        var user = Environment.UserName;
        if (user.Length >= 3) text = Regex.Replace(text, @"(?<![A-Za-z0-9])" + Regex.Escape(user) + @"(?![A-Za-z0-9])", "<user>", RegexOptions.IgnoreCase);
        return text;
    }

    // ---------------------------------------------------------------- the space a build needs

    /// Before an update or a build again: room on each disk it writes to (the game folder: its new program and data beside the
    /// old until the end; the build files' folder: the translated code and its objects; ReLink's folder: the download). Short
    /// somewhere: said, and the player chooses; a build that fills a disk stops on the way (the game in place stays playable)
    bool EnoughSpaceForBuild(string folder, bool update)
    {
        var need = new Dictionary<string, long>(StringComparer.OrdinalIgnoreCase);
        void Add(string path, long bytes)
        {
            try
            {
                var root = Path.GetPathRoot(Path.GetFullPath(path));
                if (!string.IsNullOrEmpty(root)) need[root] = need.GetValueOrDefault(root) + bytes;
            }
            catch (Exception) { }
        }
        Add(folder, 2L << 30);
        Add(Storage.Work, Storage.BuildFilesBytes);
        if (update) Add(Storage.Base, 1L << 30);
        var shortOf = need.Select(kv => (Disk: kv.Key.TrimEnd('\\'), Need: kv.Value, Free: Storage.FreeOn(kv.Key))).Where(d => d.Free >= 0 && d.Free < d.Need).ToList();
        if (shortOf.Count == 0) return true;
        var lines = string.Join("\n", shortOf.Select(d => L($"•  {d.Disk} : il faut environ {Bytes(d.Need)} libres, il en reste {Bytes(d.Free)}.",
                                                              $"•  {d.Disk}: about {Bytes(d.Need)} free is needed, {Bytes(d.Free)} is left.")));
        var body = new StackPanel
        {
            Children =
            {
                new TextBlock { Text = lines, Style = St("Body") },
                new TextBlock { Text = L("Libérez de la place (la page Stockage montre ce que ReLink garde) avant de continuer : une construction qui remplit le disque s'arrête en cours de route. Votre jeu actuel reste jouable dans tous les cas.",
                                         "Free up some space (the Storage page shows what ReLink keeps) before going on: a build that fills the disk stops on the way. Your current game stays playable either way."),
                                 Style = St("RowHint"), Margin = new Thickness(0, 12, 0, 0) },
            },
        };
        return Ask(L("Peu d'espace disque", "Little disk space"), body, L("Continuer quand même", "Go on anyway"), L("Annuler", "Cancel"), warn: true);
    }

    // ---------------------------------------------------------------- release notes

    /// Before an update: what the new release changes, with Update and Later (no notes to be had: straight on)
    async Task<bool> ConfirmUpdate(string? tag)
    {
        if (tag == null) return true;
        var notes = await Updater.ReleaseNotes(tag);
        if (notes == null) return true;
        return Ask(L($"Nouveautés de {tag}", $"What's new in {tag}"), NotesView(notes),
                   L("Mettre à jour", "Update"), L("Plus tard", "Later"));
    }

    /// The release's notes shown in the launcher (Home's What's new card); GitHub's page when they cannot be had
    async Task ShowNotes(string version)
    {
        var notes = await Updater.ReleaseNotes(version);
        if (notes == null) { Open($"{RepoPage}/releases/tag/{version}"); }
        else
        {
            var body = NotesView(notes);
            var web = new Button { Style = St("Link"), Content = L("Lire sur GitHub", "Read on GitHub"), HorizontalAlignment = HorizontalAlignment.Left, Margin = new Thickness(0, 10, 0, 0) };
            web.Click += (_, _) => Open($"{RepoPage}/releases/tag/{version}");
            Ask(L($"Nouveautés de {version}", $"What's new in {version}"), new StackPanel { Children = { body, web } }, L("Fermer", "Close"), null);
        }
        if (s.SeenVersion != version)
        {
            s.SeenVersion = version;
            try { s.Save(); } catch (Exception) { }
            UpdateHomeCards();
        }
    }

    /// GitHub's Markdown as plain lines: headings in bold, bullets as dots, links as their text
    static UIElement NotesView(string md)
    {
        var tb = new TextBlock { TextWrapping = TextWrapping.Wrap, FontSize = 13.5, LineHeight = 20 };
        var first = true;
        foreach (var raw in md.Replace("\r", "").Split('\n'))
        {
            var line = raw.TrimEnd();
            if (line.Trim().Length == 0 && first) continue;
            if (!first) tb.Inlines.Add(new System.Windows.Documents.LineBreak());
            first = false;
            var heading = line.TrimStart().StartsWith('#');
            var text = line.Trim().TrimStart('#').Trim();
            if (Regex.IsMatch(line, @"^\s*[-*] ")) text = new string(' ', 2 * ((line.Length - line.TrimStart().Length) / 2)) + "•  " + line.TrimStart()[2..];
            text = Regex.Replace(text, @"\[([^\]]+)\]\([^)]+\)", "$1");
            text = text.Replace("**", "").Replace("__", "").Replace("`", "");
            var run = new System.Windows.Documents.Run(text);
            if (heading) { run.FontWeight = FontWeights.Bold; run.FontSize = 15; }
            tb.Inlines.Add(run);
        }
        return new ScrollViewer { Content = tb, MaxHeight = 400, VerticalScrollBarVisibility = ScrollBarVisibility.Auto, HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled };
    }

    // ---------------------------------------------------------------- a question in the launcher's own look

    /// A small window over this one: a title, what it says, and its buttons; true when ok was pressed
    bool Ask(string title, UIElement body, string ok, string? cancel, bool warn = false)
    {
        var result = false;
        var win = new Window
        {
            Owner = IsLoaded ? this : null, Title = title, WindowStartupLocation = IsLoaded ? WindowStartupLocation.CenterOwner : WindowStartupLocation.CenterScreen,
            SizeToContent = SizeToContent.Height, Width = 620, MaxHeight = 640, ResizeMode = ResizeMode.NoResize, ShowInTaskbar = false,
            Background = Res("Label"), Foreground = Res("Bone"), FontFamily = (FontFamily)FindResource("Text"), FontSize = 14.5,
        };
        var okButton = new Button { Style = St(warn ? "Link" : "GoldButton"), Content = ok, Padding = new Thickness(18, 6, 18, 6), MinWidth = 120, IsDefault = !warn };
        if (warn) okButton.Foreground = Res("Warn");
        okButton.Click += (_, _) => { result = true; win.Close(); };
        var buttons = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right, Margin = new Thickness(0, 18, 0, 0) };
        if (cancel != null)
        {
            var c = new Button { Style = St("Link"), Content = cancel, Foreground = Res("BoneSoft"), Margin = new Thickness(0, 0, 22, 0), IsCancel = true, VerticalAlignment = VerticalAlignment.Center };
            c.Click += (_, _) => win.Close();
            buttons.Children.Add(c);
        }
        buttons.Children.Add(okButton);
        win.Content = new Border
        {
            Padding = new Thickness(24, 18, 24, 18),
            Child = new StackPanel
            {
                Children =
                {
                    new TextBlock { Text = title, FontSize = 19, FontWeight = FontWeights.Bold, Margin = new Thickness(0, 0, 0, 10) },
                    body, buttons,
                },
            },
        };
        win.ShowDialog();
        return result;
    }
}
