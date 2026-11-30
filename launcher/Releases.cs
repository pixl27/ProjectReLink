using System.IO;
using System.Net;
using System.Net.Http;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace ReLink;

/// (relink, 0.7.9.5) The releases a player can choose from: GitHub's list (/releases), each with its tag, its date and the first
/// line of its notes. Only those the setup can install (a release with relink-setup.txt). Kept in releases.json in ReLink's
/// folder: asked again after 30 minutes at most, with the list's ETag (GitHub does not count an answer "unchanged" against its
/// limit of 60 questions an hour a PC), never before the limit's reset once GitHub said it was reached, and the kept list shown
/// without the network. And the release the player said "Later" to (version-choice.txt): not offered again until a newer one.
/// (RELINK_RELEASES=<file>: GitHub's answer read from that file, or none: no network and no kept list, for tests; nothing written)
static class Releases
{
    public sealed record Release(string Tag, DateTime Published, string Note, bool Prerelease);

    public sealed record Listing(List<Release> List, DateTime Fetched, bool Fresh, string? Problem);

    const string Api = "https://api.github.com/repos/" + Texts.Repo + "/releases?per_page=40";
    static readonly TimeSpan MaxAge = TimeSpan.FromMinutes(30);
    static string CachePath => Path.Combine(Storage.Base, "releases.json");
    static string ChoicePath => Path.Combine(Storage.Base, "version-choice.txt");
    static string? Fake => Environment.GetEnvironmentVariable("RELINK_RELEASES") is { Length: > 0 } f ? f : null;

    sealed class Cache
    {
        public DateTime Fetched { get; set; }
        public string? ETag { get; set; }
        public DateTime NotBefore { get; set; }   // (GitHub's limit reached: its reset)
        public List<Release> List { get; set; } = new();
    }

    static Cache? kept;

    static Cache Read()
    {
        if (kept != null) return kept;
        if (Fake != null) return kept = new Cache();
        try { kept = JsonSerializer.Deserialize<Cache>(File.ReadAllText(CachePath)); } catch (Exception) { }
        return kept ??= new Cache();
    }

    static void Write(Cache c)
    {
        kept = c;
        if (Fake != null) return;
        try
        {
            Directory.CreateDirectory(Storage.Base);
            File.WriteAllText(CachePath + ".new", JsonSerializer.Serialize(c));
            File.Move(CachePath + ".new", CachePath, overwrite: true);
        }
        catch (Exception) { }
    }

    /// The list: the kept one while it is young (or refresh: asked again, unless GitHub's limit is reached), else GitHub's
    public static async Task<Listing> List(bool refresh = false)
    {
        var c = Read();
        if (Fake is { } fake)
        {
            if (fake == "none") return new Listing(new List<Release>(), DateTime.MinValue, false, Texts.L("GitHub n'a pas répondu.", "GitHub did not answer."));
            try { return new Listing(Parse(File.ReadAllText(fake)), DateTime.UtcNow, true, null); }
            catch (Exception e) { return new Listing(new List<Release>(), DateTime.MinValue, false, e.Message); }
        }
        var now = DateTime.UtcNow;
        if (c.List.Count > 0 && !refresh && now - c.Fetched < MaxAge) return new Listing(c.List, c.Fetched, true, null);
        if (now < c.NotBefore)
            return new Listing(c.List, c.Fetched, false, Texts.L($"GitHub limite les questions : nouvel essai possible à {c.NotBefore.ToLocalTime():HH:mm}.",
                                                                  $"GitHub limits how often it is asked: it can be asked again at {c.NotBefore.ToLocalTime():HH:mm}."));
        try
        {
            using var http = new HttpClient { Timeout = TimeSpan.FromSeconds(12) };
            http.DefaultRequestHeaders.UserAgent.ParseAdd("ReLink");
            using var request = new HttpRequestMessage(HttpMethod.Get, Api);
            request.Headers.Accept.ParseAdd("application/vnd.github+json");
            if (c.ETag != null && c.List.Count > 0) request.Headers.TryAddWithoutValidation("If-None-Match", c.ETag);
            using var response = await http.SendAsync(request);
            if (response.StatusCode == HttpStatusCode.NotModified)
            {
                c.Fetched = now;
                Write(c);
                return new Listing(c.List, now, true, null);
            }
            if (response.IsSuccessStatusCode)
            {
                var list = Parse(await response.Content.ReadAsStringAsync());
                Write(new Cache { Fetched = now, ETag = response.Headers.ETag?.ToString(), List = list });
                return new Listing(list, now, true, null);
            }
            if ((int)response.StatusCode is 403 or 429 && Reset(response) is { } reset)
            {
                c.NotBefore = reset;
                Write(c);
                return new Listing(c.List, c.Fetched, false, Texts.L($"GitHub limite les questions : nouvel essai possible à {reset.ToLocalTime():HH:mm}.",
                                                                      $"GitHub limits how often it is asked: it can be asked again at {reset.ToLocalTime():HH:mm}."));
            }
            return new Listing(c.List, c.Fetched, false, Texts.L($"GitHub a répondu HTTP {(int)response.StatusCode}.", $"GitHub returned HTTP {(int)response.StatusCode}."));
        }
        catch (Exception)
        {
            return new Listing(c.List, c.Fetched, false, Texts.L("GitHub n'a pas répondu (pas de réseau ?).", "GitHub did not answer (no network?)."));
        }
    }

    /// When GitHub's limit is over: its X-RateLimit-Reset (seconds since 1970), or Retry-After
    static DateTime? Reset(HttpResponseMessage r)
    {
        if (r.Headers.TryGetValues("X-RateLimit-Remaining", out var left) && left.FirstOrDefault() != "0" && r.Headers.RetryAfter == null) return null;
        if (r.Headers.TryGetValues("X-RateLimit-Reset", out var v) && long.TryParse(v.FirstOrDefault(), out var s))
            return DateTimeOffset.FromUnixTimeSeconds(s).UtcDateTime;
        if (r.Headers.RetryAfter?.Delta is { } d) return DateTime.UtcNow + d;
        return DateTime.UtcNow + TimeSpan.FromMinutes(15);
    }

    /// The newest release that is not a pre-release, from the kept list when it is young enough (no question to GitHub)
    public static string? KeptLatest(TimeSpan maxAge)
    {
        var c = Read();
        if (Fake != null || c.List.Count == 0 || DateTime.UtcNow - c.Fetched > maxAge) return null;
        return c.List.FirstOrDefault(r => !r.Prerelease)?.Tag;
    }

    /// GitHub's list as the launcher keeps it: newest first, the drafts and the releases the setup cannot install left out
    static List<Release> Parse(string json)
    {
        var list = new List<Release>();
        using var doc = JsonDocument.Parse(json);
        foreach (var r in doc.RootElement.EnumerateArray())
        {
            if (r.TryGetProperty("draft", out var draft) && draft.GetBoolean()) continue;
            var tag = r.GetProperty("tag_name").GetString();
            if (tag == null || !Regex.IsMatch(tag, @"^[0-9A-Za-z._-]+$")) continue;   // (as the setup takes it: launcher/setup/setup.c wanted_tag)
            var installable = r.TryGetProperty("assets", out var assets) && assets.EnumerateArray()
                .Any(a => a.GetProperty("name").GetString() == "relink-setup.txt");
            if (!installable) continue;
            var when = r.TryGetProperty("published_at", out var p) && p.ValueKind == JsonValueKind.String && p.TryGetDateTime(out var d) ? d.ToUniversalTime() : DateTime.MinValue;
            var body = r.TryGetProperty("body", out var b) && b.ValueKind == JsonValueKind.String ? b.GetString() ?? "" : "";
            list.Add(new Release(tag, when, Note(body), r.TryGetProperty("prerelease", out var pre) && pre.GetBoolean()));
        }
        return list.OrderByDescending(r => r.Published).ToList();
    }

    /// The notes' first line that says something (no headings, list marks, links or bold), 160 characters at most
    static string Note(string body)
    {
        foreach (var raw in body.Split('\n'))
        {
            if (raw.TrimStart().StartsWith('#')) continue;   // (a heading says nothing of the release)
            var line = Regex.Replace(raw.Trim(), @"^[#>*\-\s]+", "");
            line = Regex.Replace(line, @"\[([^\]]*)\]\([^)]*\)", "$1").Replace("**", "").Replace("`", "").Trim();
            if (line.Length < 4) continue;
            return line.Length > 160 ? line[..157].TrimEnd() + "…" : line;
        }
        return "";
    }

    /// Which of two tags is newer: their numbers compared in turn (v0.7.10 after v0.7.9.4)
    public static int Compare(string a, string b)
    {
        var x = Regex.Matches(a, @"\d+").Select(m => long.Parse(m.Value)).ToList();
        var y = Regex.Matches(b, @"\d+").Select(m => long.Parse(m.Value)).ToList();
        for (var i = 0; i < Math.Max(x.Count, y.Count); i++)
        {
            var c = (i < x.Count ? x[i] : -1).CompareTo(i < y.Count ? y[i] : -1);
            if (c != 0) return c;
        }
        return string.CompareOrdinal(a, b);
    }

    /// The release the player said "Later" to: Update is not offered for it again, only for a newer one
    public static string? Later
    {
        get
        {
            try
            {
                foreach (var line in File.ReadAllLines(ChoicePath))
                    if (line.StartsWith("later=")) return line[6..].Trim() is { Length: > 0 } t ? t : null;
            }
            catch (Exception) { }
            return null;
        }
        set
        {
            try
            {
                Directory.CreateDirectory(Storage.Base);
                File.WriteAllText(ChoicePath, value == null ? "" : $"later={value}\n");
            }
            catch (Exception) { }
        }
    }

    /// The player said Later to this release, or to a newer one
    public static bool PutOff(string tag) => Later is { } later && Compare(later, tag) >= 0;
}
