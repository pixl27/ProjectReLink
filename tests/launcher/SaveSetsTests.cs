using System.IO;
using System.IO.Compression;
using Xunit;

namespace ReLink.Tests;

/// SaveSets: sets known by their files whatever wraps them, the places other ports and emulators keep them, export, backup
/// and import, all in a folder of the test's own (nothing of the PC's is read or written)
public sealed class SaveSetsTests : IDisposable
{
    readonly string root = Path.Combine(Path.GetTempPath(), "relink-saves-test-" + Guid.NewGuid().ToString("N"));

    public SaveSetsTests() => Directory.CreateDirectory(root);
    public void Dispose()
    {
        try { Directory.Delete(root, true); } catch (IOException) { }
    }

    string P(params string[] parts) => Path.Combine(new[] { root }.Concat(parts).ToArray());

    /// A set as the game writes it, its slots given, each file holding its own path (to check what went where)
    static void MakeSet(string dir, int slots, string tag = "")
    {
        Directory.CreateDirectory(dir);
        File.WriteAllText(Path.Combine(dir, "account.sav"), tag + "account");
        File.WriteAllText(Path.Combine(dir, "option.sav"), tag + "option");
        for (int i = 0; i < slots; i++)
        {
            var s = Path.Combine(dir, $"slot_{i:00}");
            Directory.CreateDirectory(s);
            File.WriteAllText(Path.Combine(s, "progress.sav"), $"{tag}progress{i}");
            File.WriteAllText(Path.Combine(s, "caption.sav"), $"{tag}caption{i}");
        }
    }

    SaveSets.Places Places(string? game = null) => new(P("Roaming"), P("Local"), P("Downloads"), game);

    // ---------------------------------------------------------------- what a set is

    [Fact]
    public void FindsSetsWhateverWrapsThem()
    {
        var roots = SaveSets.FindRoots(new[]
        {
            "account.sav", "option.sav", "slot_00/progress.sav",
            "NX2navi-save/save/option.sav", "NX2navi-save/save/slot_03/progress.sav",
            @"deep\a\b\account.sav", @"deep\a\b\slot_01\progress.sav",
        });
        Assert.Equal(new[] { "", "NX2navi-save/save/", "deep/a/b/" }, roots);
    }

    [Fact]
    public void ASetNeedsASlotAndAnAccountOrOptionFile()
    {
        Assert.Empty(SaveSets.FindRoots(new[] { "account.sav", "option.sav" }));                     // no slot
        Assert.Empty(SaveSets.FindRoots(new[] { "slot_00/progress.sav", "slot_00/caption.sav" }));   // no account nor option
        Assert.Empty(SaveSets.FindRoots(new[] { "account.sav", "slot_x/progress.sav" }));             // not a slot's name
        Assert.Empty(SaveSets.FindRoots(new[] { "account.sav", "slot_000/progress.sav" }));
        Assert.Single(SaveSets.FindRoots(new[] { "OPTION.SAV", "SLOT_02/Progress.sav" }));            // names in any case
    }

    [Fact]
    public void CountsSlots()
    {
        var files = new[] { "x/account.sav", "x/slot_00/progress.sav", "x/slot_04/progress.sav", "x/slot_04/caption.sav", "x/slot_01/caption.sav" };
        Assert.Equal(2, SaveSets.Slots(files, "x/"));
    }

    [Theory]
    [InlineData("account.sav", true)]
    [InlineData("slot_05/caption.sav", true)]
    [InlineData("readme.txt", false)]
    [InlineData("slot_00/sub/progress.sav", false)]
    [InlineData("../account.sav", false)]
    [InlineData("slot_00/../../evil.sav", false)]
    [InlineData("C:/evil.sav", false)]
    [InlineData("other/progress.sav", false)]
    public void OnlyTheGamesFilesAreTaken(string path, bool taken) => Assert.Equal(taken, SaveSets.IsSaveFile(path));

    // ---------------------------------------------------------------- where they are

    [Fact]
    public void ScanFindsTheKnownPlaces()
    {
        // Eden: nand\user\save\0000000000000000\<profile>\<title>; newer Eden: nand\user\save\account\<profile>\<title>\0
        MakeSet(P("Roaming", "eden", "nand", "user", "save", "0000000000000000", "A1B2C3D4E5F60718293A4B5C6D7E8F90", SaveSets.TitleId), 3);
        MakeSet(P("Roaming", "lichii", "nand", "user", "save", "account", "0123456789ABCDEF0123456789ABCDEF", SaveSets.TitleId.ToLowerInvariant(), "0"), 1);
        // another game in the same emulator: not ours
        MakeSet(P("Roaming", "yuzu", "nand", "user", "save", "0000000000000000", "A1B2C3D4E5F60718293A4B5C6D7E8F90", "0100000000010000"), 2);
        // Ryujinx: bis\user\save\<index>\0, known by its files; 1 is the copy being written
        MakeSet(P("Roaming", "Ryujinx", "bis", "user", "save", "0000000000000004", "0"), 2);
        MakeSet(P("Roaming", "Ryujinx", "bis", "user", "save", "0000000000000004", "1"), 2);
        Directory.CreateDirectory(P("Roaming", "Ryujinx", "bis", "user", "save", "0000000000000005", "0", "other"));
        // Hookshot's backups; Longshot; NX2navi's game folder
        MakeSet(P("Local", "Hookshot", "save-backups", "2026-11-20 10-00", "save", SaveSets.Uid), 2);
        MakeSet(P("Roaming", "Longshot", "save", SaveSets.Uid), 1);
        MakeSet(P("Local", "Programs", "NX2navi", "game", "profile", "save", "0011223344556677"), 4);

        var found = SaveSets.Scan(Places());
        Assert.Equal(new[] { "Eden", "Hookshot", "Lichii", "Longshot", "NX2navi", "Ryujinx" }, found.Select(f => f.Source).OrderBy(s => s).ToArray());
        Assert.Equal(3, found.Single(f => f.Source == "Eden").Slots);
        Assert.EndsWith(Path.Combine("0000000000000004", "0"), found.Single(f => f.Source == "Ryujinx").Path);
        Assert.All(found, f => Assert.False(f.InZip));
    }

    [Fact]
    public void ScanFindsZipsInDownloadsAndReLinksBackups()
    {
        var game = P("Game");
        MakeSet(Path.Combine(SaveSets.BackupsFolder(game), "2026-11-01_12-00-00", SaveSets.Uid), 2);
        MakeSet(P("src"), 2);
        Directory.CreateDirectory(P("Downloads"));
        ZipFile.CreateFromDirectory(P("src"), P("Downloads", "NX2navi-save-2026-11-29_101010.zip"), CompressionLevel.Fastest, includeBaseDirectory: true);
        File.WriteAllText(P("Downloads", "broken.zip"), "not a zip");
        File.WriteAllText(P("Downloads", "photos.txt"), "");

        var found = SaveSets.Scan(Places(game));
        Assert.Equal(new[] { "NX2navi", SaveSets.BackupSource }, found.Select(f => f.Source).OrderBy(s => s, StringComparer.Ordinal).ToArray());
        var zip = found.Single(f => f.InZip);
        Assert.Equal("src/", zip.Entry);
        Assert.Equal(2, zip.Slots);
    }

    [Fact]
    public void ScanOfAnEmptyPcFindsNothing() => Assert.Empty(SaveSets.Scan(Places(P("NoGame"))));

    // ---------------------------------------------------------------- export, backup, import

    [Fact]
    public void ExportZipsTheSaveFolderAsItIs()
    {
        var game = P("Game");
        var set = Path.Combine(SaveSets.SaveFolder(game), SaveSets.Uid);
        MakeSet(set, 2);
        File.WriteAllText(Path.Combine(set, "notes.txt"), "not the game's");
        var zip = SaveSets.Export(game, P("Downloads"), new DateTime(2026, 11, 30, 9, 5, 0));
        Assert.Equal("ReLink-saves-2026-11-30_09-05.zip", Path.GetFileName(zip));
        using (var z = ZipFile.OpenRead(zip))
        {
            var names = z.Entries.Select(e => e.FullName).OrderBy(n => n).ToArray();
            Assert.Contains($"save/{SaveSets.Uid}/account.sav", names);
            Assert.Contains($"save/{SaveSets.Uid}/slot_01/caption.sav", names);
            Assert.Contains("README.txt", names);
            Assert.DoesNotContain(names, n => n.EndsWith("notes.txt"));
            Assert.Equal(new[] { $"save/{SaveSets.Uid}/" }, SaveSets.FindRoots(names));
        }
        // a second export the same minute does not overwrite the first
        var again = SaveSets.Export(game, P("Downloads"), new DateTime(2026, 11, 30, 9, 5, 30));
        Assert.Equal("ReLink-saves-2026-11-30_09-05 (2).zip", Path.GetFileName(again));
        Assert.False(File.Exists(zip + ".part"));
    }

    [Fact]
    public void ExportWithoutSavesFails()
    {
        Directory.CreateDirectory(SaveSets.SaveFolder(P("Game")));
        Assert.Throws<IOException>(() => SaveSets.Export(P("Game"), P("Downloads"), DateTime.Now));
        Assert.False(SaveSets.HasSaves(P("Game")));
    }

    [Fact]
    public void BackupCopiesTheWholeSaveFolder()
    {
        var game = P("Game");
        MakeSet(Path.Combine(SaveSets.SaveFolder(game), SaveSets.Uid), 1, "mine-");
        var when = new DateTime(2026, 11, 30, 21, 0, 0);
        var b = SaveSets.Backup(game, when)!;
        Assert.Equal(Path.Combine(SaveSets.BackupsFolder(game), "2026-11-30_21-00-00"), b);
        Assert.Equal("mine-progress0", File.ReadAllText(Path.Combine(b, SaveSets.Uid, "slot_00", "progress.sav")));
        Assert.EndsWith("(2)", SaveSets.Backup(game, when));
        Assert.Null(SaveSets.Backup(P("Other"), when));
    }

    [Fact]
    public void ImportFromAFolderReplacesAllSlots()
    {
        var game = P("Game");
        var mine = Path.Combine(SaveSets.SaveFolder(game), SaveSets.Uid);
        MakeSet(mine, 3, "mine-");
        var theirs = P("Roaming", "eden", "nand", "user", "save", "0000000000000000", "AB", SaveSets.TitleId);
        MakeSet(theirs, 1, "eden-");
        File.WriteAllText(Path.Combine(theirs, "unrelated.bin"), "x");

        SaveSets.Import(SaveSets.InFolder("Eden", theirs).Single(), game);

        Assert.Equal("eden-account", File.ReadAllText(Path.Combine(mine, "account.sav")));
        Assert.Equal("eden-progress0", File.ReadAllText(Path.Combine(mine, "slot_00", "progress.sav")));
        Assert.False(Directory.Exists(Path.Combine(mine, "slot_02")));
        Assert.False(File.Exists(Path.Combine(mine, "unrelated.bin")));
        Assert.True(File.Exists(Path.Combine(theirs, "unrelated.bin")));   // (theirs only read)
        Assert.Equal(new[] { "save" }, Directory.GetDirectories(SaveSets.UserFolder(game)).Select(Path.GetFileName));
    }

    [Fact]
    public void ImportFromAZipWithWrappersAndJunk()
    {
        var game = P("Game");
        var zip = P("in.zip");
        using (var z = ZipFile.Open(zip, ZipArchiveMode.Create))
        {
            void Add(string name, string text)
            {
                using var w = new StreamWriter(z.CreateEntry(name).Open());
                w.Write(text);
            }
            Add("manifest.json", "{}");
            Add("NX2navi-save/save/account.sav", "nx-account");
            Add("NX2navi-save/save/option.sav", "nx-option");
            Add("NX2navi-save/save/slot_05/progress.sav", "nx-progress5");
            Add("NX2navi-save/save/slot_05/caption.sav", "nx-caption5");
            Add("NX2navi-save/save/slot_05/../../../../escape.sav", "no");
            Add("NX2navi-save/bug-report/nx2navi.log", "log");
        }
        var found = SaveSets.InZip("NX2navi", zip).Single();
        Assert.Equal(1, found.Slots);
        SaveSets.Import(found, game);
        var mine = Path.Combine(SaveSets.SaveFolder(game), SaveSets.Uid);
        Assert.Equal("nx-progress5", File.ReadAllText(Path.Combine(mine, "slot_05", "progress.sav")));
        Assert.Equal(new[] { "account.sav", "option.sav" }, Directory.GetFiles(mine).Select(Path.GetFileName).OrderBy(n => n));
        Assert.False(File.Exists(P("escape.sav")));
        Assert.False(File.Exists(Path.Combine(game, "escape.sav")));
    }

    [Fact]
    public void ExportThenImportGivesTheSameFiles()
    {
        var a = P("A");
        MakeSet(Path.Combine(SaveSets.SaveFolder(a), SaveSets.Uid), 5, "a-");
        var zip = SaveSets.Export(a, P("Downloads"), DateTime.Now);
        var b = P("B");
        MakeSet(Path.Combine(SaveSets.SaveFolder(b), SaveSets.Uid), 1, "b-");
        SaveSets.Import(SaveSets.InZip("ReLink", zip).Single(), b);
        var from = SaveSets.FilesOf(Path.Combine(SaveSets.SaveFolder(a), SaveSets.Uid), 0).OrderBy(f => f).ToList();
        var to = SaveSets.FilesOf(Path.Combine(SaveSets.SaveFolder(b), SaveSets.Uid), 0).OrderBy(f => f).ToList();
        Assert.Equal(from, to);
        foreach (var f in from)
            Assert.Equal(File.ReadAllText(Path.Combine(SaveSets.SaveFolder(a), SaveSets.Uid, f)), File.ReadAllText(Path.Combine(SaveSets.SaveFolder(b), SaveSets.Uid, f)));
    }

    [Fact]
    public void ANonSetIsRefusedAndTheSavesStay()
    {
        var game = P("Game");
        var mine = Path.Combine(SaveSets.SaveFolder(game), SaveSets.Uid);
        MakeSet(mine, 1, "mine-");
        Directory.CreateDirectory(P("empty"));
        Assert.Throws<InvalidDataException>(() => SaveSets.Import(new SaveSets.Found("x", P("empty"), null, 0, DateTime.Now), game));
        Assert.Equal("mine-account", File.ReadAllText(Path.Combine(mine, "account.sav")));
        Assert.False(Directory.Exists(Path.Combine(SaveSets.UserFolder(game), "save_import.tmp")));
    }
}
