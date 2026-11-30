using System.IO;
using System.IO.Compression;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;

namespace ReLink;

/// The game's saves, and moving them to and from other ports and emulators of the same game.
/// A save set is the folder the game mounts as save: (host/nn_fs.c, MountSaveData: <game folder>\user\save\<uid>): account.sav,
/// option.sav, and slot_00 to slot_05 each with progress.sav and caption.sav. The game's own files, as the Switch keeps them:
/// emulators hold the same files in their NAND, other ports in their own folders, so a set is known by its files, whatever
/// folders are around it.
/// Nothing here writes anywhere but in the game folder's user folder and in the zip an export makes: other programs' folders
/// are only read. (No WPF here: the tests build this file on its own, tests/launcher)
static class SaveSets
{
    /// The game's title (program id): the folder emulators name its saves after
    public const string TitleId = "0400486024DEC000";

    /// The only user the game sees (host/nn_applet.c, user_uid: its save folder is the two words in hex, high one first);
    /// Hookshot's family uses the same one
    public const string Uid = "5a3c9e1f0b7d24680000000000000001";

    static readonly Regex SlotName = new(@"^slot_\d{2}$", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);

    /// The game's files in a set: account.sav, option.sav at its top; slot_NN\*.sav. Anything else is left behind
    public static bool IsSaveFile(string relative)
    {
        var parts = relative.Replace('\\', '/').Split('/');
        if (parts.Any(p => p is "" or "." or ".." || p.Contains(':'))) return false;
        if (parts.Length == 1) return parts[0].EndsWith(".sav", StringComparison.OrdinalIgnoreCase);
        return parts.Length == 2 && SlotName.IsMatch(parts[0]) && parts[1].EndsWith(".sav", StringComparison.OrdinalIgnoreCase);
    }

    /// The sets among files given by their paths relative to one place (a folder's files, a zip's entries): the paths, '/'
    /// separated with a '/' at the end ("" for the place itself), of the folders that hold account.sav or option.sav and at
    /// least one slot_NN/progress.sav. The shallowest first
    public static List<string> FindRoots(IEnumerable<string> files)
    {
        var all = new HashSet<string>(files.Select(f => f.Replace('\\', '/').TrimStart('/')), StringComparer.OrdinalIgnoreCase);
        var roots = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var f in all)
        {
            var parts = f.Split('/');
            if (parts.Length < 2 || !parts[^1].Equals("progress.sav", StringComparison.OrdinalIgnoreCase) || !SlotName.IsMatch(parts[^2])) continue;
            var root = string.Concat(parts[..^2].Select(p => p + "/"));
            if (all.Contains(root + "account.sav") || all.Contains(root + "option.sav")) roots.Add(root);
        }
        return roots.OrderBy(r => r.Count(c => c == '/')).ThenBy(r => r, StringComparer.OrdinalIgnoreCase).ToList();
    }

    /// The slots a set holds (slot_NN folders with a progress.sav)
    public static int Slots(IEnumerable<string> files, string root) =>
        files.Select(f => f.Replace('\\', '/').TrimStart('/'))
             .Where(f => f.StartsWith(root, StringComparison.OrdinalIgnoreCase))
             .Select(f => f[root.Length..].Split('/'))
             .Count(p => p.Length == 2 && SlotName.IsMatch(p[0]) && p[1].Equals("progress.sav", StringComparison.OrdinalIgnoreCase));

    // ---------------------------------------------------------------- where other programs keep them

    /// The folders a scan looks in (given, for the tests)
    public sealed record Places(string AppData, string LocalAppData, string Downloads, string? GameFolder);

    public static Places ThisPc(string? gameFolder) => new(
        Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData),
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        Downloads(), gameFolder);

    /// Emulators of the yuzu family: their data folder in %APPDATA% (each keeps nand\user\save\0000000000000000\<profile>\<title>,
    /// newer Eden also nand\user\save\account\<profile>\<title>\0). Lichii and the Eden forks that run Switch 2 games (Frizti,
    /// Orchid, PokeDinner) use Eden's folder; Eglantine its own
    public static readonly (string Folder, string Name)[] YuzuFamily =
    {
        ("eden", "Eden"), ("lichii", "Lichii"), ("eglantine", "Eglantine"), ("yuzu", "yuzu"), ("suyu", "suyu"),
        ("citron", "Citron"), ("sudachi", "Sudachi"), ("torzu", "torzu"),
    };

    /// A set found on the PC: where it is (a folder, or a zip and the set's place in it), what kept it, its slots and when it
    /// last changed
    public sealed record Found(string Source, string Path, string? Entry, int Slots, DateTime Changed)
    {
        public bool InZip => Entry != null;
    }

    /// The sets of the other ports and emulators this PC has, and ReLink's own backups and exports; the newest first.
    /// (Reads only. A place that cannot be read is passed over)
    public static List<Found> Scan(Places p)
    {
        var found = new List<Found>();
        void Folder(string source, string dir, int depth)
        {
            try
            {
                if (Directory.Exists(dir)) found.AddRange(InFolder(source, dir, depth));
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
        }

        foreach (var (folder, name) in YuzuFamily)
        {
            var save = Path.Combine(p.AppData, folder, "nand", "user", "save");
            foreach (var title in TitleFolders(save, 3)) Folder(name, title, 2);
        }
        // Ryujinx and its forks: bis\user\save\<index>\0 (the committed copy; 1 is the one being written), the title in a
        // database of its own: the index is known by its files
        foreach (var ryu in new[] { "Ryujinx", "Ryubing" })
        {
            var save = Path.Combine(p.AppData, ryu, "bis", "user", "save");
            foreach (var index in Dirs(save)) Folder("Ryujinx", Path.Combine(index, "0"), 0);
        }
        // Hookshot's own backups, at each start and after each save (its game folder is wherever its player put it)
        foreach (var b in Dirs(Path.Combine(p.LocalAppData, "Hookshot", "save-backups")).OrderByDescending(SafeTime).Take(5))
            Folder("Hookshot", b, 3);
        Folder("Longshot", Path.Combine(p.AppData, "Longshot", "save"), 1);
        Folder("Longshot", Path.Combine(p.LocalAppData, "Longshot", "data", "save"), 1);
        // NX2navi: profile\save\<account> in its game folder, by default in its launcher's
        Folder("NX2navi", Path.Combine(p.LocalAppData, "Programs", "NX2navi", "game", "profile", "save"), 1);
        // ReLink's own backups (made before each import)
        if (p.GameFolder is { Length: > 0 } g)
            foreach (var b in Dirs(BackupsFolder(g)).OrderByDescending(SafeTime).Take(5))
                Folder(BackupSource, b, 2);
        // exported zips in Downloads: ReLink's, NX2navi's, a save editor's, any small zip that holds a set
        if (Directory.Exists(p.Downloads))
        {
            IEnumerable<FileInfo> zips;
            try
            {
                zips = new DirectoryInfo(p.Downloads).EnumerateFiles("*.zip").Where(z => z.Length < 64L << 20)
                    .OrderByDescending(z => z.LastWriteTimeUtc).Take(30).ToList();
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException) { zips = Array.Empty<FileInfo>(); }
            foreach (var z in zips)
            {
                var source = z.Name.StartsWith("NX2navi", StringComparison.OrdinalIgnoreCase) ? "NX2navi"
                           : z.Name.StartsWith(ExportPrefix, StringComparison.OrdinalIgnoreCase) ? "ReLink"
                           : z.Name;
                found.AddRange(InZip(source, z.FullName).Take(1));
            }
        }
        return found.OrderByDescending(f => f.Changed).ToList();
    }

    public const string BackupSource = "ReLink backup";

    static IEnumerable<string> Dirs(string dir)
    {
        try
        {
            return Directory.Exists(dir) ? Directory.GetDirectories(dir) : Array.Empty<string>();
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return Array.Empty<string>(); }
    }

    static DateTime SafeTime(string dir)
    {
        try { return Directory.GetLastWriteTimeUtc(dir); } catch (Exception) { return DateTime.MinValue; }
    }

    /// The folders named after the game's title below an emulator's save folder, a few levels down
    static IEnumerable<string> TitleFolders(string dir, int depth)
    {
        foreach (var d in Dirs(dir))
        {
            if (Path.GetFileName(d).Equals(TitleId, StringComparison.OrdinalIgnoreCase)) yield return d;
            else if (depth > 0)
                foreach (var deeper in TitleFolders(d, depth - 1)) yield return deeper;
        }
    }

    /// A folder's files, relative to it, up to depth levels of folders around a set (a set's own slot folders are one more)
    public static List<string> FilesOf(string dir, int depth)
    {
        var files = new List<string>();
        void Walk(string d, string rel, int left)
        {
            foreach (var f in Directory.GetFiles(d)) files.Add(rel + Path.GetFileName(f));
            if (left < 0) return;
            foreach (var sub in Directory.GetDirectories(d))
            {
                // (no junction or link followed: a folder that leads back up would never end)
                if ((File.GetAttributes(sub) & FileAttributes.ReparsePoint) != 0) continue;
                Walk(sub, rel + Path.GetFileName(sub) + "/", left - 1);
            }
        }
        Walk(dir, "", depth);
        return files;
    }

    /// The sets in a folder (picked by the player, or one of the known places)
    public static List<Found> InFolder(string source, string dir, int depth = 4)
    {
        var files = FilesOf(dir, depth);
        return FindRoots(files).Select(r =>
        {
            var at = Path.Combine(dir, r.Replace('/', Path.DirectorySeparatorChar)).TrimEnd(Path.DirectorySeparatorChar);
            var newest = files.Where(f => f.StartsWith(r, StringComparison.OrdinalIgnoreCase) && IsSaveFile(f[r.Length..]))
                              .Select(f => File.GetLastWriteTime(Path.Combine(dir, f))).DefaultIfEmpty(DateTime.MinValue).Max();
            return new Found(source, at, null, Slots(files, r), newest);
        }).ToList();
    }

    /// The sets in a zip (one ReLink exported, or another port's or editor's); none when it cannot be read
    public static List<Found> InZip(string source, string zip)
    {
        try
        {
            using var z = ZipFile.OpenRead(zip);
            var names = z.Entries.Where(e => e.Name.Length > 0).Select(e => e.FullName).ToList();
            return FindRoots(names).Select(r =>
            {
                var newest = z.Entries.Where(e => e.FullName.Replace('\\', '/').StartsWith(r, StringComparison.OrdinalIgnoreCase))
                                      .Select(e => e.LastWriteTime.LocalDateTime).DefaultIfEmpty(DateTime.MinValue).Max();
                return new Found(source, zip, r, Slots(names, r), newest);
            }).ToList();
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or InvalidDataException) { return new(); }
    }

    // ---------------------------------------------------------------- the game folder's

    public static string UserFolder(string game) => Path.Combine(game, "user");
    public static string SaveFolder(string game) => Path.Combine(game, "user", "save");
    public static string BackupsFolder(string game) => Path.Combine(game, "user", "save_backups");

    /// The game folder has saves: a set in user\save
    public static bool HasSaves(string game)
    {
        try
        {
            return Directory.Exists(SaveFolder(game)) && FindRoots(FilesOf(SaveFolder(game), 1)).Count > 0;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return false; }
    }

    public const string ExportPrefix = "ReLink-saves-";

    /// The game's saves into a zip in the folder given (Downloads): the user\save folder as it is (save\<uid>\account.sav...),
    /// so it unzips as it is into the user folder of a port of the same family, with a note saying so. Its path
    public static string Export(string game, string toFolder, DateTime now)
    {
        var save = SaveFolder(game);
        var files = FilesOf(save, 1);
        if (FindRoots(files).Count == 0) throw new IOException("no saves in " + save);
        Directory.CreateDirectory(toFolder);
        var name = $"{ExportPrefix}{now:yyyy-MM-dd_HH-mm}";
        var zip = Path.Combine(toFolder, name + ".zip");
        for (int n = 2; File.Exists(zip); n++) zip = Path.Combine(toFolder, $"{name} ({n}).zip");
        var tmp = zip + ".part";
        try
        {
            using (var z = ZipFile.Open(tmp, ZipArchiveMode.Create))
            {
                foreach (var f in files)
                {
                    var parts = f.Split('/');
                    if (parts.Length < 2 || !IsSaveFile(string.Join('/', parts[1..]))) continue;
                    z.CreateEntryFromFile(Path.Combine(save, f.Replace('/', Path.DirectorySeparatorChar)), "save/" + f, CompressionLevel.Optimal);
                }
                using var w = new StreamWriter(z.CreateEntry("README.txt").Open());
                w.Write(ZipNote);
            }
            File.Move(tmp, zip);
        }
        finally
        {
            try { File.Delete(tmp); } catch (Exception) { }
        }
        return zip;
    }

    const string ZipNote =
        "Project ReLink: the saves of The Legend of Zelda: Ocarina of Time (Nintendo Switch 2), program " + TitleId + ".\r\n" +
        "save\\<user id>\\ holds the game's own files: account.sav, option.sav, slot_NN\\progress.sav and caption.sav.\r\n" +
        "ReLink, Hookshot, Longshot: unzip into the game folder's user folder (user\\save\\<user id>\\).\r\n" +
        "An emulator: copy the files inside save\\<user id>\\ into the game's save folder there.\r\n" +
        "ReLink's launcher imports this zip as it is (Options, Game, Saves).\r\n";

    /// The game's saves copied to user\save_backups\<date>\ (all of user\save, as it is); its path, null when there is nothing
    public static string? Backup(string game, DateTime now)
    {
        var save = SaveFolder(game);
        if (!Directory.Exists(save) || !Directory.EnumerateFileSystemEntries(save).Any()) return null;
        var name = $"{now:yyyy-MM-dd_HH-mm-ss}";
        var to = Path.Combine(BackupsFolder(game), name);
        for (int n = 2; Directory.Exists(to); n++) to = Path.Combine(BackupsFolder(game), $"{name} ({n})");
        CopyTree(save, to);
        return to;
    }

    static void CopyTree(string from, string to)
    {
        Directory.CreateDirectory(to);
        foreach (var f in Directory.GetFiles(from)) File.Copy(f, Path.Combine(to, Path.GetFileName(f)));
        foreach (var d in Directory.GetDirectories(from))
            if ((File.GetAttributes(d) & FileAttributes.ReparsePoint) == 0) CopyTree(d, Path.Combine(to, Path.GetFileName(d)));
    }

    /// A set found elsewhere becomes the game's (user\save\<uid>, all its slots replaced): its game files only, written beside
    /// first and put in place once all are there. The caller backed the old ones up (Backup) and checked the game is closed
    public static void Import(Found set, string game)
    {
        var user = UserFolder(game);
        var target = Path.Combine(SaveFolder(game), Uid);
        var incoming = Path.Combine(user, "save_import.tmp");
        var outgoing = Path.Combine(user, "save_replaced.tmp");
        foreach (var d in new[] { incoming, outgoing })
            if (Directory.Exists(d)) Directory.Delete(d, true);
        Directory.CreateDirectory(incoming);
        int written = 0;
        if (set.Entry is { } root)
        {
            using var z = ZipFile.OpenRead(set.Path);
            foreach (var e in z.Entries)
            {
                var name = e.FullName.Replace('\\', '/');
                if (e.Name.Length == 0 || !name.StartsWith(root, StringComparison.OrdinalIgnoreCase)) continue;
                var rel = name[root.Length..];
                if (!IsSaveFile(rel) || e.Length > 64L << 20) continue;
                var to = Path.Combine(incoming, rel.Replace('/', Path.DirectorySeparatorChar));
                Directory.CreateDirectory(Path.GetDirectoryName(to)!);
                e.ExtractToFile(to);
                written++;
            }
        }
        else
        {
            foreach (var rel in FilesOf(set.Path, 0).Where(IsSaveFile))
            {
                var to = Path.Combine(incoming, rel.Replace('/', Path.DirectorySeparatorChar));
                Directory.CreateDirectory(Path.GetDirectoryName(to)!);
                File.Copy(Path.Combine(set.Path, rel.Replace('/', Path.DirectorySeparatorChar)), to);
                written++;
            }
        }
        if (FindRoots(FilesOf(incoming, 0)).FirstOrDefault() != "")
        {
            Directory.Delete(incoming, true);
            throw new InvalidDataException("not a save set: " + set.Path);
        }
        Directory.CreateDirectory(SaveFolder(game));
        if (Directory.Exists(target)) Directory.Move(target, outgoing);
        Directory.Move(incoming, target);
        if (Directory.Exists(outgoing)) Directory.Delete(outgoing, true);
    }

    // ---------------------------------------------------------------- Downloads

    [DllImport("shell32.dll")]
    static extern int SHGetKnownFolderPath([MarshalAs(UnmanagedType.LPStruct)] Guid id, uint flags, IntPtr token, out IntPtr path);

    /// The player's Downloads folder (where Windows says it is: it can be moved), else Downloads in their home folder
    public static string Downloads()
    {
        try
        {
            if (SHGetKnownFolderPath(new Guid("374DE290-123F-4565-9164-39C4925E467B"), 0, IntPtr.Zero, out var p) == 0)
            {
                var path = Marshal.PtrToStringUni(p);
                Marshal.FreeCoTaskMem(p);
                if (!string.IsNullOrEmpty(path)) return path;
            }
        }
        catch (Exception) { }
        return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Downloads");
    }
}
