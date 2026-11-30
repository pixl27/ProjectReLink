using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace ReLink;

/// (relink, 0.7.9.5) The game as it was before an update, kept to go back to at once, without a build (players asked on Discord:
/// an update that went wrong for them meant 30 to 60 minutes of building again, or none at all to go back to).
///
/// Before an update builds the game folder again, what the build writes there is kept in .relink_previous\<its version> in that
/// folder: bin\ (the game and its libraries), image.bin, the folder's ReLink.exe, relink_version.txt and the game's data made from
/// its files (the shader list, the item wheel's, the button prompts', DLSS's runtime). Not romfs, the kept game files, the saves,
/// the settings, the mods or the prepared shaders: those are the player's and every version uses them. The files the build
/// replaces with new ones (nx2/make_game.py stages them as .new and renames them over: bin\, image.bin, ReLink.exe) are kept as a
/// second name of the same file (a hard link), so keeping them costs nothing until the update replaces them; the small ones the
/// build writes into are copied. One previous build only: keeping one drops the one before.
///
/// Going back swaps the two at once (renames on the same disk): the kept build goes in, the current one is kept in its place, so
/// the player can come forward again the same way. And the launcher of that version, which the setup deleted when it installed
/// the new one (launcher/setup/setup.c prune: only the version installed stays): kept the same way, as hard links, in
/// %LOCALAPPDATA%\ReLink\previous\<version>, where the setup does not look, and put back in versions\ to go back.
static class PreviousBuild
{
    public const string DirName = ".relink_previous";

    public sealed record Kept(string Tag, string Path, long Bytes);

    /// What a build writes in the game folder (nx2/make_game.py: BESIDE and the staged files, then game_data and the shipped lists)
    static readonly string[] BuildFiles =
    {
        "image.bin", "ReLink.exe", "relink_version.txt", "relink_exefs_mods.txt", "relink_shaders.bin",
        "relink_pipeline_states_shipped.bin", "relink_computes_shipped.bin",
        // (a folder built without the setup beside the tools, as a development build: the game beside its files, no bin\)
        "relink-game.exe", "relink-game.map", "relink_vk.dll", "SDL2.dll", "SDL3.dll", "wgpu_native.dll", "amd_fidelityfx_loader_vk.dll",
        "amd_fidelityfx_upscaler_vk.dll", "amd_fidelityfx_vk.dll", "LICENSE-FidelityFX.txt",
    };
    static readonly string[] BuildFolders = { "bin", "vcrt", "wheel", "prompts", "ngx" };

    /// The build files in a folder, relative to it
    static List<string> Members(string folder)
    {
        var list = new List<string>();
        foreach (var f in BuildFiles)
            if (File.Exists(Path.Combine(folder, f))) list.Add(f);
        foreach (var f in Directory.EnumerateFiles(folder, "*.dll"))   // (FFmpeg's, beside the game in a development build)
        {
            var n = Path.GetFileName(f);
            if ((n.StartsWith("av") || n.StartsWith("sw")) && !list.Contains(n)) list.Add(n);
        }
        foreach (var d in BuildFolders)
        {
            var dir = Path.Combine(folder, d);
            if (Directory.Exists(dir))
                list.AddRange(Directory.EnumerateFiles(dir, "*", SearchOption.AllDirectories).Select(f => Path.GetRelativePath(folder, f)));
        }
        return list;
    }

    /// Replaced by the build with a new file, never written into: kept as a hard link. The others are copied
    static bool Replaced(string rel) =>
        rel.StartsWith(@"bin\", StringComparison.OrdinalIgnoreCase) || rel.StartsWith(@"vcrt\", StringComparison.OrdinalIgnoreCase)
        || rel is "image.bin" or "ReLink.exe" || !rel.Contains('\\') && (rel.EndsWith(".exe") || rel.EndsWith(".dll") || rel.EndsWith(".map"));

    /// The previous build kept in the folder (null: none)
    public static Kept? Find(string folder)
    {
        try
        {
            var root = Path.Combine(folder, DirName);
            if (!Directory.Exists(root)) return null;
            foreach (var d in Directory.EnumerateDirectories(root))
            {
                var tag = Path.GetFileName(d);
                if (tag.Contains('.') && (tag.EndsWith(".part") || tag.EndsWith(".swap"))) continue;
                if (Game.Version(d) != tag || !File.Exists(Path.Combine(d, "image.bin"))) continue;
                var bytes = Directory.EnumerateFiles(d, "*", SearchOption.AllDirectories).Sum(f => new FileInfo(f).Length);
                return new Kept(tag, d, bytes);
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
        return null;
    }

    /// The build in the folder kept, before an update builds it again: the build kept before goes. Returns why it was not kept,
    /// or null. Not for a folder built from the sources (no version) or one without a game
    public static string? Keep(string folder)
    {
        var tag = Game.Version(folder);
        if (tag == null || !Game.Installed(folder)) return "no release built this folder";
        var root = Path.Combine(folder, DirName);
        var part = Path.Combine(root, tag + ".part");
        try
        {
            Delete(part);
            Directory.CreateDirectory(part);
            File.SetAttributes(root, File.GetAttributes(root) | FileAttributes.Hidden);
            foreach (var rel in Members(folder))
            {
                var to = Path.Combine(part, rel);
                Directory.CreateDirectory(Path.GetDirectoryName(to)!);
                if (!Replaced(rel) || !Link(Path.Combine(folder, rel), to)) File.Copy(Path.Combine(folder, rel), to);
            }
            foreach (var d in Directory.EnumerateDirectories(root))
                if (!string.Equals(d, part, StringComparison.OrdinalIgnoreCase)) Delete(d);   // (one previous build)
            Directory.Move(part, Path.Combine(root, tag));
            return null;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            Delete(part);
            return e.Message;
        }
    }

    /// The kept build put back and the current one kept in its place, at once. Returns why it could not be done (nothing then
    /// changed), or null. The game must not be running
    public static string? Swap(string folder)
    {
        var kept = Find(folder);
        var tag = Game.Version(folder);
        if (kept == null || tag == null) return "nothing is kept to go back to";
        var root = Path.Combine(folder, DirName);
        var aside = Path.Combine(root, tag + ".swap");
        var done = new List<(string From, string To)>();
        void Move(string from, string to)
        {
            Directory.CreateDirectory(Path.GetDirectoryName(to)!);
            File.Move(from, to);
            done.Add((from, to));
        }
        try
        {
            Delete(aside);
            foreach (var rel in Members(folder)) Move(Path.Combine(folder, rel), Path.Combine(aside, rel));
            foreach (var rel in Members(kept.Path)) Move(Path.Combine(kept.Path, rel), Path.Combine(folder, rel));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            for (var i = done.Count - 1; i >= 0; i--)   // (all of it back as it was)
                try { File.Move(done[i].To, done[i].From); } catch (Exception) { }
            Delete(aside);
            return e.Message;
        }
        Delete(kept.Path);
        foreach (var d in BuildFolders)   // (a folder only the newer build had, ngx\ for one, left empty)
            try
            {
                var dir = Path.Combine(folder, d);
                if (Directory.Exists(dir) && !Directory.EnumerateFileSystemEntries(dir, "*", SearchOption.AllDirectories).Any(File.Exists)) Directory.Delete(dir, true);
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
        try { Directory.Move(aside, Path.Combine(root, tag)); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return null; }   // (the game is back; only coming forward again is lost)
        return null;
    }

    // ---------------------------------------------------------------- the launcher of each version

    /// The version folder the running launcher is in (versions\<tag>, its ReLink folder below it), or null (built from the sources)
    public static string? LauncherVersionDir()
    {
        var app = new DirectoryInfo(AppContext.BaseDirectory.TrimEnd('\\'));
        var version = app.Parent;
        return version?.Parent is { Name: "versions" } && File.Exists(Path.Combine(version.FullName, "installed.txt")) ? version.FullName : null;
    }

    static string PreviousRoot(string Base) => Path.Combine(Base, "previous");

    /// A launcher version kept in previous\ (hard links: nothing more on the disk while versions\ has the same files), the one
    /// kept before it gone. Returns why not, or null
    public static string? KeepLauncher(string versionDir, string Base)
    {
        var tag = Path.GetFileName(versionDir);
        var root = PreviousRoot(Base);
        var part = Path.Combine(root, tag + ".part");
        try
        {
            Delete(part);
            foreach (var f in Directory.EnumerateFiles(versionDir, "*", SearchOption.AllDirectories))
            {
                var to = Path.Combine(part, Path.GetRelativePath(versionDir, f));
                Directory.CreateDirectory(Path.GetDirectoryName(to)!);
                if (!Link(f, to)) File.Copy(f, to);
            }
            foreach (var d in Directory.EnumerateDirectories(root))
                if (!string.Equals(d, part, StringComparison.OrdinalIgnoreCase)) Delete(d);
            Directory.Move(part, Path.Combine(root, tag));
            return null;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            Delete(part);
            return e.Message;
        }
    }

    /// The launcher of a version made the one installed again: from versions\ when it is still there, else from previous\. Its
    /// ReLink.exe, or null when neither has it (the setup then installs it: Updater.InstallTag). The running one is kept first
    public static string? RestoreLauncher(string Base, string tag, string? runningDir)
    {
        var versions = Path.Combine(Base, "versions");
        var target = Path.Combine(versions, tag);
        var exe = Path.Combine(target, "ReLink", "ReLink.exe");
        static bool Whole(string d) => File.Exists(Path.Combine(d, "installed.txt")) && File.Exists(Path.Combine(d, "ReLink", "ReLink.exe"));
        try
        {
            if (!Whole(target))
            {
                var kept = Path.Combine(PreviousRoot(Base), tag);
                if (!Whole(kept)) return null;
                Delete(target);
                Directory.Move(kept, target);
            }
            if (runningDir != null && !string.Equals(Path.GetFileName(runningDir), tag, StringComparison.OrdinalIgnoreCase))
                KeepLauncher(runningDir, Base);
            var current = Path.Combine(versions, "current.txt");
            var was = File.Exists(current) ? File.ReadAllText(current).Trim() : "";
            if (was.Length > 0 && was != tag) File.WriteAllText(Path.Combine(versions, "previous.txt"), was);
            File.WriteAllText(current, tag);   // (what the game folder's ReLink.exe opens: setup.c launch_installed)
            return exe;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return null; }
    }

    /// The bytes a kept launcher has of its own (files with no other name: those versions\ no longer has)
    public static long LauncherBytes(string Base, string tag)
    {
        var dir = Path.Combine(PreviousRoot(Base), tag);
        if (!Directory.Exists(dir)) return 0;
        long n = 0;
        try
        {
            foreach (var f in Directory.EnumerateFiles(dir, "*", SearchOption.AllDirectories))
                try
                {
                    using var h = File.OpenHandle(f, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
                    if (GetFileInformationByHandle(h, out var i) && i.Links < 2) n += new FileInfo(f).Length;
                }
                catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
        return n;
    }

    public static bool LauncherKept(string Base, string tag) =>
        File.Exists(Path.Combine(PreviousRoot(Base), tag, "ReLink", "ReLink.exe")) || File.Exists(Path.Combine(Base, "versions", tag, "ReLink", "ReLink.exe"));

    // ---------------------------------------------------------------- files

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool CreateHardLink(string newName, string existing, IntPtr security);

    [StructLayout(LayoutKind.Sequential, Pack = 4)]   // (BY_HANDLE_FILE_INFORMATION)
    struct FileInfoByHandle
    {
        public uint Attributes;
        public long Created, Accessed, Written;
        public uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle h, out FileInfoByHandle info);

    /// A second name for the file (false: the disk has no hard links, FAT for one; it is copied then)
    static bool Link(string from, string to) => CreateHardLink(to, from, IntPtr.Zero);

    static void Delete(string path)
    {
        try
        {
            if (Directory.Exists(path)) Directory.Delete(path, recursive: true);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
    }
}
