using System.IO.Compression;
using System.Text.Json;

namespace MultiVoidSetup;

internal sealed record Runner(string Kind, string Executable, string Prefix, string? ProtonDirectory);
internal sealed record Receipt(Guid Transaction, string? Version, string? Source, Runner? Runner,
    Dictionary<string, string> Files, string? ShortcutHash);
internal sealed record FileChange(string Path, string? Before, string? After);
internal sealed record Journal(Guid Id, FileChange[] Changes, bool KeepBackups);

internal sealed class Installation : IDisposable
{
    private const string Mark = ".multivoid-experimental";
    private const string ReceiptName = "installation.json";
    private const string JournalName = "pending.json";
    private const string ShortcutEntry = "@shortcut";
    internal static readonly string App = OperatingSystem.IsWindows() ? "MultiVoid-Launcher.exe" : "multivoid-launcher";
    private static readonly JsonSerializerOptions JsonOptions = new() { WriteIndented = true };
    private readonly FileStream profileLock;
    private readonly Action<string> status;
    internal string Root { get; }
    internal Receipt? Current { get; private set; }

    internal Installation(string root, Action<string> showStatus)
    {
        Root = Paths.Normalize(root);
        status = showStatus;
        if (new DirectoryInfo(Root).LinkTarget is not null)
            throw new IOException("Select a profile directory that is not a symbolic link.");
        if (Directory.Exists(Root) && !File.Exists(Inside(Mark)) &&
            Directory.EnumerateFileSystemEntries(Root).Any(x => Path.GetFileName(x) != ".lock"))
            throw new IOException("This directory is already in use. Choose a new MultiVoid profile directory.");
        Directory.CreateDirectory(Root);
        profileLock = new FileStream(Inside(".lock"), FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
        try
        {
            if (!File.Exists(Inside(Mark)))
            {
                if (Directory.EnumerateFileSystemEntries(Root).Any(x => Path.GetFileName(x) != ".lock"))
                    throw new IOException("This directory is already in use. Choose a new MultiVoid profile directory.");
                File.WriteAllText(Inside(Mark), ReleaseInfo.Name);
            }
            if (File.ReadAllText(Inside(Mark)) != ReleaseInfo.Name)
                throw new IOException("This profile belongs to a different application.");
            Current = Read<Receipt>(Inside(ReceiptName));
            Recover();
        }
        catch
        {
            profileLock.Dispose();
            throw;
        }
    }

    internal string Inside(string relative) => Under(Root, relative);

    private static string Under(string root, string relative)
    {
        var path = root;
        foreach (var part in relative.Split('/'))
        {
            if (part is "." or ".." or "" || part.Contains('\\') || part.Contains(':'))
                throw new InvalidDataException($"Invalid profile path: {relative}.");
            path = Path.Combine(path, part);
            if (new FileInfo(path).LinkTarget is not null || new DirectoryInfo(path).LinkTarget is not null)
                throw new IOException($"A symbolic link occupies the managed path {path}.");
        }
        return path;
    }

    private static T? Read<T>(string file) => File.Exists(file)
        ? JsonSerializer.Deserialize<T>(File.ReadAllText(file)) ?? throw new InvalidDataException($"Invalid file: {file}.")
        : default;

    private void Save<T>(string relative, T data)
    {
        var destination = Inside(relative);
        var temporary = Inside(relative + ".new");
        using (var stream = new FileStream(temporary, FileMode.Create, FileAccess.Write))
        {
            JsonSerializer.Serialize(stream, data, JsonOptions);
            stream.Flush(flushToDisk: true);
        }
        File.Move(temporary, destination, overwrite: true);
    }

    internal void Install(string source, Runner? runner, string? loaderArchive)
    {
        source = Paths.GameRoot(source);
        if (Paths.Overlaps(Root, source))
            throw new IOException("Choose a profile directory outside the selected game folder.");
        status("Checking Voices of the Void 0.9.0n...");
        if (ReleaseInfo.Hash(Under(source, ReleaseInfo.Shipping)) != ReleaseInfo.GameHash ||
            !File.Exists(Under(source, ReleaseInfo.Pak)) ||
            ReleaseInfo.Hash(Under(source, ReleaseInfo.Pak)) != ReleaseInfo.PakHash)
            throw new InvalidDataException("The selected game must be Voices of the Void 0.9.0n (WindowsNoEditor). The game EXE or PAK differs.");

        var conflicts = Paths.DetectOtherMods(source).ToArray();
        if (conflicts.Length > 0)
            status($"Existing mod or loader detected: {string.Join(", ", conflicts)}. The fork uses its own profile.");

        var id = Guid.NewGuid();
        var staging = Inside($".stage-{id:N}");
        Directory.CreateDirectory(staging);
        var wanted = new Dictionary<string, string>();
        var changed = new List<FileChange>();
        var old = Current?.Files ?? new Dictionary<string, string>();
        try
        {
            status("Preparing the private game copy. The first install needs about 8 GiB.");
            foreach (var relative in ReleaseInfo.GameFiles())
            {
                var name = "Game/" + relative;
                var input = Under(source, relative);
                if (!File.Exists(input))
                    throw new FileNotFoundException($"The game installation is missing {relative}.");
                var inputHash = relative switch
                {
                    ReleaseInfo.Shipping => ReleaseInfo.GameHash,
                    ReleaseInfo.Pak => ReleaseInfo.PakHash,
                    _ => ReleaseInfo.Hash(input)
                };
                Plan(name, inputHash, input);
            }

            status("Preparing the loader and MultiVoid " + ReleaseInfo.Build + "...");
            var loaderFiles = ReleaseInfo.FixedLoaderFiles.Keys.Append("Notices/UE4SS-LICENSE.txt").ToArray();
            var loaderMatches = loaderArchive is null && loaderFiles.All(path => old.TryGetValue(path, out var hash) &&
                File.Exists(Inside(path)) && ReleaseInfo.Hash(Inside(path)) == hash &&
                (!ReleaseInfo.FixedLoaderFiles.TryGetValue(path, out var fixedHash) || hash == fixedHash));
            if (!loaderMatches)
                ReleaseInfo.CopyVerifiedLoader(loaderArchive, staging, status);
            foreach (var file in loaderFiles)
                if (loaderMatches) wanted.Add(file, old[file]);
                else PlanStaged(file);

            using (var payload = new ZipArchive(ReleaseInfo.Resource("Payload.zip")))
            {
                CopyPayload(payload, "mod/dlls/main.dll", ReleaseInfo.ModDll);
                CopyPayload(payload, "mod/enabled.txt", ReleaseInfo.Mod + "/enabled.txt");
                CopyPayload(payload, "LICENSE", "Notices/MultiVoid-LICENSE.txt");
                CopyPayload(payload, "THIRD-PARTY-NOTICES.md", "Notices/MultiVoid-THIRD-PARTY-NOTICES.md");
                CopyPayload(payload, "README.md", "Notices/README.md");
            }
            using (var notices = new ZipArchive(ReleaseInfo.Resource("RuntimeNotices.zip")))
                foreach (var notice in notices.Entries)
                    CopyPayload(notices, notice.FullName, "Notices/" + notice.FullName);
            if (wanted[ReleaseInfo.ModDll] != ReleaseInfo.ModHash)
                throw new InvalidDataException("The installer does not contain the pinned MultiVoid DLL.");

            using (var input = ReleaseInfo.Resource("NativeLaunch.exe"))
            using (var output = File.Create(Under(staging, "NativeLaunch.exe")))
                input.CopyTo(output);
            PlanStaged("NativeLaunch.exe");
            var app = Environment.ProcessPath ?? throw new IOException("Could not find the running installer.");
            var appStage = Under(staging, App);
            File.Copy(app, appStage);
            if (OperatingSystem.IsLinux())
                File.SetUnixFileMode(appStage, UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
            PlanStaged(App);

            foreach (var (obsolete, hash) in old.Where(x => !wanted.ContainsKey(x.Key)))
                PlanRemoval(obsolete, hash, changed);

            var shortcut = Paths.CreateShortcut(this, staging);
            Plan(ShortcutEntry, ReleaseInfo.Hash(shortcut), shortcut);
            var shortcutHash = wanted[ShortcutEntry];
            wanted.Remove(ShortcutEntry);
            Directory.CreateDirectory(Inside("UserData/VotV/Saved/SaveGames"));
            Directory.CreateDirectory(Inside("Roaming"));
            foreach (var folder in new[] { "Shim/pak", "Shim/cfg", "Shim/overlay" })
                Directory.CreateDirectory(Inside(folder));
            Commit(new Journal(id, changed.ToArray(), true), new Receipt(id, ReleaseInfo.Version, source, runner, wanted, shortcutHash));
            status("Installed MultiVoid " + ReleaseInfo.Build + ". Launch the MultiVoid Experimental shortcut.");
        }
        finally
        {
            if (!File.Exists(Inside(JournalName))) RemoveWorkTree(staging);
        }

        void CopyPayload(ZipArchive payload, string entry, string name)
        {
            ReleaseInfo.Extract(payload, entry, staging, name);
            PlanStaged(name);
        }

        void PlanStaged(string name) => Plan(name, ReleaseInfo.Hash(Under(staging, name)), Under(staging, name));

        void Plan(string name, string hash, string input)
        {
            var destination = Destination(name);
            var before = File.Exists(destination) ? ReleaseInfo.Hash(destination) : null;
            var owned = name == ShortcutEntry ? Current?.ShortcutHash is not null : old.ContainsKey(name);
            if (Directory.Exists(destination) || (before is not null && !owned))
                throw new IOException($"A file belongs to another installation: {destination}. Choose a new MultiVoid profile.");
            wanted.Add(name, hash);
            if (before == hash) return;

            var staged = Under(staging, name);
            if (!Paths.Same(input, staged))
            {
                Directory.CreateDirectory(Path.GetDirectoryName(staged)!);
                File.Copy(input, staged);
            }
            if (ReleaseInfo.Hash(staged) != hash)
                throw new InvalidDataException($"The source file changed while being copied: {input}.");
            changed.Add(new FileChange(name, before, hash));
        }
    }

    internal void Uninstall()
    {
        if (Current?.Version is null) { status("This profile is already uninstalled."); return; }
        if (OperatingSystem.IsWindows() && Paths.Same(Environment.ProcessPath!, Inside(App)))
            throw new IOException("Run the original setup.exe to uninstall this profile.");
        var changes = new List<FileChange>();
        var retained = new Dictionary<string, string>();
        foreach (var (name, hash) in Current.Files)
            if (PlanRemoval(name, hash, changes)) retained.Add(name, hash);
        var retainedShortcut = Current.ShortcutHash is not null && PlanRemoval(ShortcutEntry, Current.ShortcutHash, changes)
            ? Current.ShortcutHash : null;
        var id = Guid.NewGuid();
        Commit(new Journal(id, changes.ToArray(), false), Current with
        {
            Transaction = id, Version = null, Files = retained, ShortcutHash = retainedShortcut
        });
        status($"Uninstalled. Saves, guest inventories, settings and backups remain in {Root}.");
    }

    // Returns true for an edited file that remains available for a later repair or update.
    private bool PlanRemoval(string name, string expected, List<FileChange> changes)
    {
        var target = Destination(name);
        if (!File.Exists(target)) return false;
        var actual = ReleaseInfo.Hash(target);
        if (actual == expected)
        {
            changes.Add(new FileChange(name, actual, null));
            return false;
        }
        status($"Kept a modified file: {target}");
        return true;
    }

    private string Destination(string name) => name == ShortcutEntry ? Paths.Shortcut(this) : Inside(name);

    private void Commit(Journal transaction, Receipt receipt)
    {
        Save(JournalName, transaction);
        try
        {
            foreach (var change in transaction.Changes)
            {
                var target = Destination(change.Path);
                if (change.Before is not null)
                {
                    var backup = Backup(transaction, change.Path);
                    Directory.CreateDirectory(Path.GetDirectoryName(backup)!);
                    File.Move(target, backup);
                }
                if (change.After is not null)
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(target)!);
                    File.Move(Inside($".stage-{transaction.Id:N}/{change.Path}"), target);
                }
            }
            Save(ReceiptName, receipt);
            Current = receipt;
        }
        finally { Recover(); }
    }

    private string Backup(Journal transaction, string file) => Inside(
        transaction.KeepBackups ? $"Backups/{transaction.Id:N}/{file}" : $".remove-{transaction.Id:N}/{file}");

    private void Recover()
    {
        var journal = Read<Journal>(Inside(JournalName));
        if (journal is null) return;
        if (Current?.Transaction != journal.Id)
        {
            foreach (var change in journal.Changes.Reverse())
            {
                var target = Destination(change.Path);
                var backup = Backup(journal, change.Path);
                var hasBackup = File.Exists(backup);
                if (!hasBackup && change.Before is not null) continue;
                if (File.Exists(target))
                {
                    if (ReleaseInfo.Hash(target) != change.After)
                        throw new IOException($"Recovery found a changed file at {target}. The backup is at {backup}.");
                    File.Delete(target);
                }
                if (hasBackup) File.Move(backup, target);
            }
        }
        RemoveWorkTree(Inside($".stage-{journal.Id:N}"));
        RemoveWorkTree(Inside($".remove-{journal.Id:N}"));
        File.Delete(Inside(JournalName));
    }

    private void RemoveWorkTree(string path)
    {
        if (Path.GetDirectoryName(path) != Root ||
            !(Path.GetFileName(path).StartsWith(".stage-", StringComparison.Ordinal) ||
              Path.GetFileName(path).StartsWith(".remove-", StringComparison.Ordinal)))
            throw new IOException("Invalid installer work directory.");
        if (Directory.Exists(path)) Directory.Delete(path, recursive: true);
    }

    public void Dispose() => profileLock.Dispose();
}
