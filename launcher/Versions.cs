using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using static ReLink.Texts;

namespace ReLink;

/// (relink, 0.7.9.5) The versions: the player picks any release, older ones too (the game is built again for it), says Later to
/// an update and keeps playing the version installed, and goes back at once to the build kept before the last update
/// (PreviousBuild.cs). From the side's card ("Other versions…", "Later") and the Game page's Version row.
public partial class MainWindow
{
    TextBlock VersionRowText = null!;
    Button GoBackLink = null!;
    Border VersionRow = null!;

    /// Options, Game: the version installed, the one kept to go back to (and its size), and the list of the others
    void BuildVersionRow()
    {
        VersionRowText = new TextBlock { Style = St("RowHint"), Margin = new Thickness(0) };
        var choose = new Button { Style = St("Link"), Content = L("Choisir une version…", "Choose a version…"), Margin = new Thickness(0, 0, 22, 0) };
        choose.Click += VersionsClick;
        GoBackLink = new Button { Style = St("Link"), Visibility = Visibility.Collapsed };
        GoBackLink.Click += (_, _) => GoBack();
        VersionRow = new Border
        {
            Style = St("Row"),
            Child = new StackPanel
            {
                Children =
                {
                    new TextBlock { Text = L("Version", "Version"), Style = St("RowLabel") },
                    new TextBlock
                    {
                        Text = L("Une mise à jour garde la version d'avant dans le dossier du jeu : y revenir est immédiat, sans reconstruction. Une autre version se reconstruit à partir des fichiers du jeu gardés dans le dossier. Vos sauvegardes, réglages et mods sont gardés.",
                                 "An update keeps the version before it in the game folder: going back to it is instant, with no build. Any other version is built from the game files the folder keeps. Your saves, settings and mods stay."),
                        Style = St("RowHint"),
                    },
                    VersionRowText,
                    new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 8, 0, 0), Children = { choose, GoBackLink } },
                },
            },
        };
        RowsGame.Children.Add(VersionRow);
    }

    /// The Version row as the folder is now
    void ShowVersionRow()
    {
        if (VersionRowText == null) return;
        var folder = s.Folder;
        var version = folder == "" ? null : Game.Version(folder);
        var kept = folder == "" ? null : PreviousBuild.Find(folder);
        VersionRow.Visibility = version != null ? Visibility.Visible : Visibility.Collapsed;
        VersionRowText.Text = version == null ? ""
            : kept != null && kept.Tag != version
                ? L($"Installée : {version}. Gardée pour y revenir : {kept.Tag} ({Bytes(KeptBytes(kept))}).", $"Installed: {version}. Kept to go back to: {kept.Tag} ({Bytes(KeptBytes(kept))}).")
                : L($"Installée : {version}.", $"Installed: {version}.");
        GoBackLink.Visibility = kept != null && kept.Tag != version ? Visibility.Visible : Visibility.Collapsed;
        if (kept != null) GoBackLink.Content = L($"Revenir à {kept.Tag}", $"Go back to {kept.Tag}");
    }

    (string Tag, long Bytes)? keptLauncherBytes;
    bool measuringKept;

    /// What the kept build costs on the disk: its files, and its launcher's own (PreviousBuild.LauncherBytes: every file of it
    /// opened, so measured once, away from the window, and the row said again then)
    long KeptBytes(PreviousBuild.Kept kept)
    {
        if (keptLauncherBytes is { } k && k.Tag == kept.Tag) return kept.Bytes + k.Bytes;
        if (!measuringKept)
        {
            measuringKept = true;
            Task.Run(() => PreviousBuild.LauncherBytes(Storage.Base, kept.Tag)).ContinueWith(t => Dispatcher.BeginInvoke(() =>
            {
                keptLauncherBytes = (kept.Tag, t.Result);
                measuringKept = false;
                ShowVersionRow();
            }));
        }
        return kept.Bytes;
    }

    void LaterClick(object sender, RoutedEventArgs e)
    {
        var tag = view == View.Install ? latestTag : updateTarget;
        if (tag != null) Releases.Later = tag;
        if (view == View.Install) RefreshMode();
        else CheckLatest();
    }

    void VersionsClick(object sender, RoutedEventArgs e)
    {
        if (runner != null) return;
        MakePicker(view == View.Home && s.Folder != "" && Game.Installed(s.Folder) ? s.Folder : null).ShowDialog();
    }

    // ---------------------------------------------------------------- the list of releases

    Window? shownPicker;   // (the snapshot's: the picture is of it)

    /// The window with the releases: each with its date and the first line of its notes; what choosing it does, said under the
    /// list before the button does it. folder: the game installed (null: the install page, which installs the launcher only)
    Window MakePicker(string? folder, Releases.Listing? given = null)
    {
        var current = folder != null ? Game.Version(folder) : Tools.Find()?.Version;
        var kept = folder != null ? PreviousBuild.Find(folder) : null;
        var win = new Window
        {
            Title = L("Versions de ReLink", "ReLink versions"), Owner = IsLoaded ? this : null, Width = 600, Height = 640, ResizeMode = ResizeMode.NoResize,
            WindowStartupLocation = IsLoaded ? WindowStartupLocation.CenterOwner : WindowStartupLocation.CenterScreen, ShowInTaskbar = false,
            Background = Res("Label"), Foreground = Res("Bone"), FontFamily = (FontFamily)FindResource("Text"),
        };
        var status = new TextBlock { Style = St("RowHint"), Foreground = Res("BoneFaint"), Margin = new Thickness(0, 6, 0, 0) };
        var refresh = new Button { Style = St("Link"), Content = L("Actualiser", "Refresh"), FontSize = 13, Margin = new Thickness(0, 4, 0, 0), HorizontalAlignment = HorizontalAlignment.Left };
        var list = new StackPanel();
        var what = new TextBlock { Style = St("Body"), Margin = new Thickness(0, 12, 0, 0) };
        var notes = new Button { Style = St("Link"), Content = L("Lire les notes de cette version", "Read this version's notes"), FontSize = 13, Visibility = Visibility.Collapsed,
                                 HorizontalAlignment = HorizontalAlignment.Left, Margin = new Thickness(0, 6, 0, 0) };
        var go = new Button { Style = St("Play"), Height = 48, IsEnabled = false, Margin = new Thickness(0, 12, 0, 0) };
        var goText = new TextBlock { FontWeight = FontWeights.ExtraBold, FontSize = 16, Foreground = Brushes.White };
        go.Content = goText;
        var cancel = new Button { Style = St("Link"), Content = L("Fermer", "Close"), HorizontalAlignment = HorizontalAlignment.Center, Margin = new Thickness(0, 8, 0, 0) };
        cancel.Click += (_, _) => win.Close();
        var bottom = new StackPanel { Children = { what, notes, go, cancel } };
        DockPanel.SetDock(bottom, Dock.Bottom);
        var head = new StackPanel
        {
            Children =
            {
                new Border { Style = St("Strip"), Background = Res("Blue"), Child = new TextBlock { Text = L("Versions", "Versions"), Style = St("ViewTitle") } },
                new TextBlock
                {
                    Style = St("Body"), Margin = new Thickness(0, 10, 0, 0),
                    Text = current == null ? L("Choisissez la version de ReLink à installer.", "Choose the ReLink version to install.")
                         : folder != null ? L($"Votre jeu est en {current}. Choisissez-en une autre, plus récente ou plus ancienne.", $"Your game is on {current}. Choose another one, newer or older.")
                         : L($"Ce ReLink est la {current}. Choisissez celle qui installera le jeu.", $"This ReLink is {current}. Choose the one that installs the game."),
                },
                status, refresh,
            },
        };
        DockPanel.SetDock(head, Dock.Top);
        var scroll = new ScrollViewer { Content = list, VerticalScrollBarVisibility = ScrollBarVisibility.Auto, Margin = new Thickness(0, 10, 0, 0) };
        win.Content = new Border { Padding = new Thickness(22, 18, 22, 16), Background = Res("Label"), Child = new DockPanel { LastChildFill = true, Children = { head, bottom, scroll } } };

        Releases.Release? chosen = null;
        Action? act = null;
        void Choose(Releases.Release r, bool isKept)
        {
            chosen = r;
            act = null;
            notes.Visibility = r.Published > DateTime.MinValue ? Visibility.Visible : Visibility.Collapsed;
            var busy = game != null || runner != null;
            what.Foreground = Res("HelpInk");
            if (r.Tag == current && !isKept)
            {
                what.Text = folder != null ? L("C'est la version installée.", "This is the version installed.") : L("C'est ce ReLink.", "This is this ReLink.");
                goText.Text = L("Installée", "Installed");
                go.IsEnabled = false;
                return;
            }
            var older = current != null && Releases.Compare(r.Tag, current) < 0;
            if (isKept && folder != null && kept != null)
            {
                var launcher = PreviousBuild.LauncherKept(Storage.Base, r.Tag) || Tools.Find()?.Version == r.Tag;
                what.Text = L($"Immédiat : le jeu {r.Tag} gardé dans son dossier ({Bytes(KeptBytes(kept))}) est remis en place, sans reconstruction, et {current} est gardé à sa place pour y revenir de la même façon. ",
                              $"Instant: the {r.Tag} game kept in its folder ({Bytes(KeptBytes(kept))}) is put back, with no build, and {current} is kept in its place to come back to the same way. ")
                          + (launcher ? L($"ReLink {r.Tag} s'ouvre. ", $"ReLink {r.Tag} opens. ")
                                      : L($"ReLink {r.Tag} lui-même est téléchargé de nouveau (quelques minutes). ", $"ReLink {r.Tag} itself is downloaded again (a few minutes). "))
                          + L("Vos sauvegardes, réglages et mods sont gardés ; le prochain lancement peut préparer les shaders à nouveau.",
                              "Your saves, settings and mods stay; the next start may prepare the shaders again.");
                goText.Text = L($"Revenir à {r.Tag}", $"Go back to {r.Tag}");
                act = () => { win.Close(); GoBack(); };
            }
            else if (folder != null)
            {
                what.Foreground = Res("Warn");
                what.Text = L($"Le jeu est reconstruit pour {r.Tag} à partir des fichiers du jeu gardés dans son dossier : comptez 30 à 60 minutes. Le jeu actuel reste jouable jusqu'à la fin, et il est gardé pour y revenir aussitôt. Vos sauvegardes, réglages et mods sont gardés.",
                              $"The game is built again for {r.Tag} from the game files its folder keeps: allow 30 to 60 minutes. The current game stays playable until the end, and it is kept to go back to at once. Your saves, settings and mods stay.")
                          + (older ? L($" {r.Tag} est plus ancienne que {current} : les corrections faites depuis n'y sont pas.", $" {r.Tag} is older than {current}: the fixes made since are not in it.") : "")
                          + (r.Prerelease ? L(" C'est une préversion : elle peut avoir des problèmes.", " It is a pre-release: it may have problems.") : "");
                goText.Text = L($"Reconstruire le jeu en {r.Tag}", $"Build the game with {r.Tag}");
                act = () => { win.Close(); _ = InstallChosen(folder, r.Tag); };
            }
            else
            {
                what.Text = L($"ReLink {r.Tag} est installé (seules les parties qui changent sont téléchargées), puis il installe le jeu.",
                              $"ReLink {r.Tag} is installed (only the parts that change are downloaded), then it installs the game.")
                          + (older ? L($" {r.Tag} est plus ancienne que {current} : les corrections faites depuis n'y sont pas.", $" {r.Tag} is older than {current}: the fixes made since are not in it.") : "");
                goText.Text = L($"Installer ReLink {r.Tag}", $"Install ReLink {r.Tag}");
                act = () => { win.Close(); _ = InstallChosen(null, r.Tag); };
            }
            go.IsEnabled = !busy;
            if (busy) what.Text += L(" Fermez le jeu d'abord.", " Close the game first.");
        }
        go.Click += (_, _) => act?.Invoke();
        notes.Click += (_, _) => { if (chosen != null) Open($"{RepoPage}/releases/tag/{chosen.Tag}"); };

        void Fill(Releases.Listing listing)
        {
            list.Children.Clear();
            var age = listing.Fetched == DateTime.MinValue ? null : Ago(listing.Fetched);
            status.Text = listing.Fresh ? L($"Liste de GitHub, {age}.", $"GitHub's list, {age}.")
                        : listing.List.Count > 0 ? $"{listing.Problem} " + L($"La liste gardée, d'{age}.", $"The list kept from {age}.")
                        : $"{listing.Problem} " + L("Aucune liste n'est gardée : réessayez avec le réseau.", "No list is kept: try again with the network.");
            var rows = listing.List.ToList();
            if (kept != null && kept.Tag != current && rows.All(r => r.Tag != kept.Tag))
                rows.Insert(0, new Releases.Release(kept.Tag, DateTime.MinValue, "", false));   // (offline, or a release no longer listed)
            var latest = rows.FirstOrDefault(r => !r.Prerelease && r.Published > DateTime.MinValue)?.Tag;
            foreach (var r in rows)
            {
                var isKept = kept != null && kept.Tag == r.Tag && r.Tag != current;
                var chips = new List<(string Text, string Brush)>();
                if (r.Tag == current) chips.Add((folder != null ? L("Installée", "Installed") : L("Ce ReLink", "This ReLink"), "Tunic"));
                if (isKept) chips.Add((L("Gardée : immédiat", "Kept: instant"), "Tunic"));
                if (r.Tag == latest) chips.Add((L("Dernière", "Latest"), "Gold"));
                if (r.Prerelease) chips.Add((L("Préversion", "Pre-release"), "Warn"));
                var texts = new StackPanel
                {
                    Children =
                    {
                        new TextBlock { Text = r.Tag, FontSize = 15, FontWeight = FontWeights.Bold },
                        new TextBlock { Text = r.Published > DateTime.MinValue ? r.Published.ToLocalTime().ToString("d MMMM yyyy", new System.Globalization.CultureInfo(French ? "fr-FR" : "en-GB")) : L("Gardée dans le dossier du jeu", "Kept in the game folder"),
                                        FontSize = 12.5, Foreground = Res("BoneFaint"), Margin = new Thickness(0, 2, 0, 0) },
                    },
                };
                if (r.Note.Length > 0)
                    texts.Children.Add(new TextBlock { Text = r.Note, FontSize = 12.5, Foreground = Res("BoneSoft"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 3, 0, 0) });
                var chipPanel = new StackPanel { VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(14, 2, 0, 0) };
                foreach (var (text, brush) in chips)
                    chipPanel.Children.Add(new TextBlock { Text = text, FontSize = 12.5, Foreground = Res(brush), HorizontalAlignment = HorizontalAlignment.Right });
                var grid = new Grid { ColumnDefinitions = { new ColumnDefinition(), new ColumnDefinition { Width = GridLength.Auto } } };
                Grid.SetColumn(chipPanel, 1);
                grid.Children.Add(texts);
                grid.Children.Add(chipPanel);
                var row = new RadioButton { Style = St("FileRow"), GroupName = "Versions", Content = grid };
                row.Checked += (_, _) => Choose(r, isKept);
                list.Children.Add(row);
            }
            if (chosen == null) { what.Text = L("Choisissez une version dans la liste.", "Choose a version from the list."); goText.Text = L("Choisir", "Choose"); go.IsEnabled = false; }
        }

        async void Load(bool again)
        {
            refresh.IsEnabled = false;
            status.Text = L("Demande à GitHub…", "Asking GitHub…");
            Fill(given ?? await Releases.List(again));
            refresh.IsEnabled = true;
        }
        refresh.Click += (_, _) => Load(true);
        Load(false);
        return win;
    }

    static string Ago(DateTime utc)
    {
        var d = DateTime.UtcNow - utc;
        if (d.TotalMinutes < 1) return L("à l'instant", "just now");
        if (d.TotalHours < 1) return L($"il y a {(int)d.TotalMinutes} min", $"{(int)d.TotalMinutes} min ago");
        if (d.TotalDays < 1) return L($"il y a {(int)d.TotalHours} h", $"{(int)d.TotalHours} h ago");
        return L($"il y a {(int)d.TotalDays} jours", $"{(int)d.TotalDays} days ago");
    }

    // ---------------------------------------------------------------- doing it

    /// A chosen release: the setup installs its launcher (only the parts that changed), which builds the game folder for it
    async Task InstallChosen(string? folder, string tag)
    {
        if (game != null || runner != null) return;
        if (folder == null) MainNote.Text = L($"Téléchargement de ReLink {tag}…", $"Downloading ReLink {tag}…");
        try { await Updater.InstallTag(this, folder, tag); }
        catch (OperationCanceledException)
        {
            if (folder != null) DownloadFailed(L("Le téléchargement a été annulé. Votre jeu n'a pas changé.", "The download was cancelled. Your game folder is unchanged."));
        }
        catch (Exception e)
        {
            if (folder != null) DownloadFailed(e.Message + L(" Votre jeu n'a pas changé.", " Your game folder is unchanged."));
            else MessageBox.Show(this, e.Message, Texts.Name);
        }
    }

    /// The kept build put back at once and the current one kept in its place; then the launcher of that version opens (from
    /// versions\ or previous\, else the setup installs it: no build either way)
    async void GoBack()
    {
        var folder = s.Folder;
        if (folder == "" || runner != null || !Game.Installed(folder)) return;
        if (game != null || Process.GetProcessesByName("relink-game").Length > 0)
        {
            MessageBox.Show(this, L("Fermez le jeu d'abord.", "Close the game first."), Texts.Name);
            return;
        }
        var kept = PreviousBuild.Find(folder);
        var current = Game.Version(folder);
        if (kept == null || current == null) return;
        if (MessageBox.Show(this,
                L($"Revenir à {kept.Tag} ? Le jeu {kept.Tag} gardé dans le dossier est remis en place tout de suite, sans reconstruction, et {current} est gardé à sa place. Vos sauvegardes, réglages et mods sont gardés.",
                  $"Go back to {kept.Tag}? The {kept.Tag} game kept in the folder is put back right away, with no build, and {current} is kept in its place. Your saves, settings and mods stay."),
                Texts.Name, MessageBoxButton.YesNo) != MessageBoxResult.Yes)
            return;
        MainNote.Text = L($"Retour à {kept.Tag}…", $"Going back to {kept.Tag}…");
        var why = await Task.Run(() => PreviousBuild.Swap(folder));
        if (why != null)
        {
            MainNote.Text = L($"Le retour à {kept.Tag} n'a pas pu se faire ({why}). Votre jeu n'a pas changé.", $"Could not go back to {kept.Tag} ({why}). Your game is unchanged.");
            return;
        }
        // (the launcher of that version: this one when it is, else the one kept, else the setup's)
        if (Tools.Find()?.Version == kept.Tag) { ShowHome(); CheckLatest(); return; }
        var running = PreviousBuild.LauncherVersionDir();
        var exe = running == null ? null : await Task.Run(() => PreviousBuild.RestoreLauncher(Storage.Base, kept.Tag, running));
        if (exe != null)
        {
            try
            {
                var si = new ProcessStartInfo(exe) { UseShellExecute = false, WorkingDirectory = Path.GetDirectoryName(exe)! };
                si.ArgumentList.Add("--launch");
                si.ArgumentList.Add(folder);
                Process.Start(si);
                Application.Current.Shutdown();
                return;
            }
            catch (Exception) { }
        }
        if (running == null)   // (built from the sources: no launcher versions to change)
        {
            ShowHome();
            MainNote.Text = L($"Le jeu est revenu à {kept.Tag}.", $"The game is back on {kept.Tag}.");
            return;
        }
        ShowHome();
        MainNote.Text = L($"Le jeu est revenu à {kept.Tag}. Téléchargement de ReLink {kept.Tag}…", $"The game is back on {kept.Tag}. Downloading ReLink {kept.Tag}…");
        try { await Updater.InstallTag(this, null, kept.Tag); }
        catch (Exception e)
        {
            MainNote.Text = L($"Le jeu est revenu à {kept.Tag}, mais ReLink {kept.Tag} n'a pas pu être téléchargé ({e.Message}). Le jeu se lance quand même d'ici.",
                              $"The game is back on {kept.Tag}, but ReLink {kept.Tag} could not be downloaded ({e.Message}). The game still starts from here.");
            CheckLatest();
        }
    }
}
