using System.Diagnostics;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using Microsoft.Win32;
using static ReLink.Texts;

namespace ReLink;

/// Storage, Saves: the game's saves exported to a zip in Downloads, and saves of another port or emulator of the same
/// game imported (from a zip or a folder the player picks, or one found on the PC), the game's own copied aside first.
/// (SaveSets.cs does the work; it only reads other programs' folders)
public partial class MainWindow
{
    TextBlock SavesNote = null!;
    ComboBox SavesFound = null!;
    StackPanel SavesFoundLine = null!;
    bool savesBusy, savesScanning;

    sealed record FoundItem(SaveSets.Found Set)
    {
        public override string ToString() =>
            $"{Set.Source} · {L($"{Set.Slots} emplacement(s)", $"{Set.Slots} slot(s)")} · {Set.Changed:g}";
    }

    /// The Storage page's Saves row: Export, Import a zip or a folder, Open; then what this PC holds of other ports' and
    /// emulators' saves, with Import this one (the PC looked at again each time the page is made: an emulator may have saved since)
    void SavesRow(StackPanel body, string folder)
    {
        SavesNote = new TextBlock { FontSize = 13, Foreground = Res("BoneSoft"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 4, 0, 0) };
        SavesFound = new ComboBox { Style = St("List"), Width = 340, Margin = new Thickness(0, 0, 16, 0) };
        var importFound = StorageLink(L("Importer celle-ci…", "Import this one…"), () =>
        {
            if (SavesFound.SelectedItem is FoundItem f) _ = ImportSaves(f.Set);
        });
        importFound.VerticalAlignment = VerticalAlignment.Center;
        SavesFoundLine = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 6, 0, 0), Visibility = Visibility.Collapsed, Children = { SavesFound, importFound } };
        Links(body,
              StorageLink(L("Exporter…", "Export…"), () => _ = ExportSaves()),
              StorageLink(L("Importer un .zip…", "Import a .zip…"), () => _ = ImportPicked(zip: true)),
              StorageLink(L("Importer un dossier…", "Import a folder…"), () => _ = ImportPicked(zip: false)),
              StorageLink(L("Ouvrir", "Open"), () => OpenSub(folder, Path.Combine("user", "save"), "user")));
        body.Children.Add(SavesNote);
        body.Children.Add(SavesFoundLine);
        _ = ScanSaves();
    }

    /// The game must be closed (and no install at work) for its saves to be read or replaced: null, or what to say
    string? SavesBlocked()
    {
        if (s.Folder == "" || !Game.Installed(s.Folder)) return L("Le jeu n'est pas encore installé.", "The game is not installed yet.");
        if (GameRunning()) return L("Fermez le jeu d'abord.", "Close the game first.");
        if (runner != null) return L("Attendez la fin de l'installation.", "Wait for the install to finish.");
        return null;
    }

    /// The other ports' and emulators' saves on this PC, in the list
    async Task ScanSaves()
    {
        if (savesScanning) return;
        savesScanning = true;
        try
        {
            var folder = s.Folder;
            var has = folder != "" && SaveSets.HasSaves(folder);
            // (a snapshot shows made-up ones: it reads nothing of the PC's)
            var found = snapshot
                ? new List<SaveSets.Found>
                {
                    new("Eden", @"C:\Users\player\AppData\Roaming\eden\nand\user\save\0000000000000000\0123\" + SaveSets.TitleId, null, 3, DateTime.Now.AddDays(-2)),
                    new("NX2navi", @"C:\Users\player\Downloads\NX2navi-save-2026-11-20_101010.zip", "save/", 2, DateTime.Now.AddDays(-10)),
                }
                : await Task.Run(() => SaveSets.Scan(SaveSets.ThisPc(folder == "" ? null : folder)));
            SavesFound.ItemsSource = found.Select(f => new FoundItem(f)).ToList();
            SavesFound.SelectedIndex = found.Count > 0 ? 0 : -1;
            SavesFoundLine.Visibility = found.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
            var mine = has ? L("Ce jeu a des sauvegardes.", "This game has saves.") : L("Ce jeu n'a pas encore de sauvegarde.", "This game has no saves yet.");
            SavesNote.Text = mine + " " + (found.Count > 0
                ? L($"Trouvées sur ce PC : {found.Count}.", $"Found on this PC: {found.Count}.")
                : L("Aucune sauvegarde d'un autre portage ou émulateur trouvée sur ce PC.", "No saves of another port or emulator found on this PC."));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
        finally { savesScanning = false; }
    }

    async Task ExportSaves()
    {
        if (savesBusy) return;
        if (SavesBlocked() is { } why) { MessageBox.Show(this, why, Texts.Name); return; }
        var folder = s.Folder;
        if (!SaveSets.HasSaves(folder))
        {
            MessageBox.Show(this, L("Ce jeu n'a pas encore de sauvegarde à exporter.", "This game has no saves to export yet."), Texts.Name);
            return;
        }
        savesBusy = true;
        try
        {
            var zip = await Task.Run(() => SaveSets.Export(folder, SaveSets.Downloads(), DateTime.Now));
            if (MessageBox.Show(this,
                    L($"Vos sauvegardes sont dans {zip}.\n\nOuvrir le dossier ?", $"Your saves are in {zip}.\n\nOpen the folder?"),
                    Texts.Name, MessageBoxButton.YesNo) == MessageBoxResult.Yes)
                try { Process.Start("explorer.exe", $"/select,\"{zip}\""); } catch (Exception) { }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            MessageBox.Show(this, L("Les sauvegardes n'ont pas pu être exportées : ", "The saves could not be exported: ") + e.Message, Texts.Name);
        }
        finally { savesBusy = false; }
    }

    /// A zip or a folder the player picks: the newest set in it
    async Task ImportPicked(bool zip)
    {
        if (savesBusy) return;
        if (SavesBlocked() is { } why) { MessageBox.Show(this, why, Texts.Name); return; }
        string? picked;
        if (zip)
        {
            var d = new OpenFileDialog { Filter = L("Sauvegardes (*.zip)|*.zip", "Saves (*.zip)|*.zip"), Title = L("Choisir des sauvegardes", "Choose saves"), InitialDirectory = SaveSets.Downloads() };
            picked = d.ShowDialog(this) == true ? d.FileName : null;
        }
        else
        {
            var d = new OpenFolderDialog { Title = L("Choisir le dossier des sauvegardes", "Choose the saves' folder") };
            picked = d.ShowDialog(this) == true ? d.FolderName : null;
        }
        if (picked == null) return;
        savesBusy = true;
        List<SaveSets.Found> sets;
        try
        {
            var name = Path.GetFileName(picked.TrimEnd('\\', '/'));
            sets = await Task.Run(() => zip ? SaveSets.InZip(name, picked) : SaveSets.InFolder(name, picked, 5));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { sets = new(); }
        finally { savesBusy = false; }
        if (sets.Count == 0)
        {
            MessageBox.Show(this,
                L("Aucune sauvegarde de ce jeu ici : il faut account.sav ou option.sav, et un dossier slot_00 (ou slot_01…) avec progress.sav.",
                  "No saves of this game in there: they are account.sav or option.sav, and a slot_00 (or slot_01…) folder with progress.sav."),
                Texts.Name);
            return;
        }
        await ImportSaves(sets.OrderByDescending(f => f.Changed).First());
    }

    async Task ImportSaves(SaveSets.Found set)
    {
        if (savesBusy) return;
        if (SavesBlocked() is { } why) { MessageBox.Show(this, why, Texts.Name); return; }
        var folder = s.Folder;
        var where = set.InZip ? $"{set.Path} ({set.Entry!.TrimEnd('/')})" : set.Path;
        if (MessageBox.Show(this,
                L($"Importer les sauvegardes de {set.Source} ({set.Slots} emplacement(s), {set.Changed:g}) ?\n{where}\n\nElles remplacent tous les emplacements de ce jeu. Vos sauvegardes actuelles sont d'abord copiées dans {SaveSets.BackupsFolder(folder)}.",
                  $"Import the saves of {set.Source} ({set.Slots} slot(s), {set.Changed:g})?\n{where}\n\nThey replace all of this game's slots. Your current saves are first copied to {SaveSets.BackupsFolder(folder)}."),
                Texts.Name, MessageBoxButton.YesNo) != MessageBoxResult.Yes)
            return;
        if (SavesBlocked() is { } still) { MessageBox.Show(this, still, Texts.Name); return; }
        savesBusy = true;
        string? backup = null;
        try
        {
            await Task.Run(() =>
            {
                backup = SaveSets.Backup(folder, DateTime.Now);
                SaveSets.Import(set, folder);
            });
            MessageBox.Show(this,
                backup != null
                    ? L($"Sauvegardes importées. Les précédentes sont copiées dans {backup}.", $"Saves imported. The previous ones are copied in {backup}.")
                    : L("Sauvegardes importées (ce jeu n'en avait pas encore).", "Saves imported (this game had none yet)."),
                Texts.Name);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or InvalidDataException)
        {
            MessageBox.Show(this,
                L("Les sauvegardes n'ont pas pu être importées : ", "The saves could not be imported: ") + e.Message +
                (backup != null ? L($"\n\nLes vôtres sont copiées dans {backup}.", $"\n\nYours are copied in {backup}.") : ""),
                Texts.Name);
        }
        finally { savesBusy = false; }
        ShowStoragePage();
    }
}
