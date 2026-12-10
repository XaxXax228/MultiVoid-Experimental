using System.Diagnostics;
using System.Runtime.InteropServices;

namespace MultiVoidSetup;

internal static class Program
{
    [STAThread]
    private static int Main(string[] args)
    {
#if WINDOWS
        if (args.Length == 0)
        {
            ApplicationConfiguration.Initialize();
            Application.Run(new SetupForm());
            return 0;
        }
        AttachConsole(uint.MaxValue);
#endif
        try { return Run(args); }
        catch (Exception error)
        {
            Console.Error.WriteLine(error.Message);
#if WINDOWS
            if (args.FirstOrDefault() == "--launch")
                MessageBox.Show(error.Message, "MultiVoid Experimental", MessageBoxButtons.OK, MessageBoxIcon.Error);
#endif
            return 1;
        }
    }

#if WINDOWS
    [DllImport("kernel32.dll")]
    private static extern bool AttachConsole(uint processId);
#endif

    private static int Run(string[] args)
    {
        var command = args.FirstOrDefault() ?? "--install";
        if (command is "--help" or "-h")
        {
            Console.WriteLine("""
                MultiVoid Experimental Sync b60320 for Voices of the Void 0.9.0n
                --install [--game PATH] [--profile PATH] [--loader-archive ZIP]
                Linux: [--runner wine|proton] [--runner-path PATH] [--prefix PATH] [--proton-dir PATH]
                --launch [--profile PATH]
                --uninstall [--profile PATH]
                """);
            return 0;
        }
        if (command is not ("--install" or "--launch" or "--uninstall"))
            throw new ArgumentException("Use --help for the available commands.");

        var allowed = command == "--install"
            ? new[] { "--profile", "--game", "--loader-archive", "--runner", "--runner-path", "--prefix", "--proton-dir" }
            : new[] { "--profile" };
        var options = new Dictionary<string, string>(StringComparer.Ordinal);
        for (var index = 1; index < args.Length; index += 2)
        {
            if (index + 1 >= args.Length || !allowed.Contains(args[index]) ||
                !options.TryAdd(args[index], args[index + 1]))
                throw new ArgumentException($"Unexpected option: {args[index]}.");
        }
        var profile = Paths.Normalize(options.GetValueOrDefault("--profile") ?? Paths.DefaultProfile);
        if (command != "--install" && !File.Exists(Path.Combine(profile, ".multivoid-experimental")))
        {
            if (command == "--uninstall") { Console.WriteLine("This profile is already uninstalled."); return 0; }
            throw new IOException("Install MultiVoid Experimental before launching it.");
        }

        using var installation = new Installation(profile, Console.WriteLine);
        if (command == "--uninstall") { installation.Uninstall(); return 0; }
        if (command == "--launch") return Launch(installation);

        var source = options.GetValueOrDefault("--game") ?? installation.Current?.Source;
        if (source is null)
        {
            var games = Paths.FindGames().ToArray();
            if (games.Length > 1) Console.WriteLine(string.Join(Environment.NewLine, games));
            source = Ask("Voices of the Void folder", games.Length == 1 ? games[0] : null);
        }
        Runner? runner = null;
        if (OperatingSystem.IsLinux()) runner = SelectRunner(installation, options);
        var loaderArchive = options.GetValueOrDefault("--loader-archive");
        installation.Install(source, runner, loaderArchive is null ? null : Paths.Normalize(loaderArchive));
        return 0;
    }

    private static Runner SelectRunner(Installation install, Dictionary<string, string> options)
    {
        var previous = install.Current?.Runner;
        var wine = Paths.FindRunner("wine");
        var umu = Paths.FindRunner("umu-run");
        var defaultRunner = wine is not null ? "wine" : umu is not null ? "proton" : null;
        var kind = options.GetValueOrDefault("--runner") ?? previous?.Kind;
        if (kind is null)
            kind = Ask("Runner (wine or proton)", defaultRunner);
        if (kind is not ("wine" or "proton"))
            throw new ArgumentException("Choose wine or proton. Proton is launched with umu-run.");

        var executable = options.GetValueOrDefault("--runner-path") ??
                         (previous?.Kind == kind ? previous.Executable : null) ??
                         (kind == "wine" ? wine : umu);
        if (executable is null)
            executable = Ask(kind == "wine" ? "Path to the Wine executable" : "Path to umu-run", null);
        executable = Paths.Normalize(executable);
        if (!File.Exists(executable)) throw new FileNotFoundException($"Runner does not exist: {executable}.");

        var prefix = options.GetValueOrDefault("--prefix") ?? previous?.Prefix;
        if (prefix is null) prefix = Ask("Wine prefix directory", install.Inside("WinePrefix"));
        prefix = Paths.Normalize(prefix);
        if (File.Exists(prefix)) throw new IOException("Select a directory for the Wine prefix.");
        var proton = options.GetValueOrDefault("--proton-dir") ?? (previous?.Kind == kind ? previous.ProtonDirectory : null);
        if (kind == "proton" && proton is null && Console.IsInputRedirected == false)
        {
            Console.Write("Proton installation directory [let umu-run choose]: ");
            var answer = Console.ReadLine();
            if (!string.IsNullOrWhiteSpace(answer)) proton = answer;
        }
        if (proton is not null)
        {
            proton = Paths.Normalize(proton);
            if (kind != "proton" || !File.Exists(Path.Combine(proton, "proton")))
                throw new IOException("--proton-dir must point to a Proton installation containing the proton script.");
        }
        return new Runner(kind, executable, prefix, proton);
    }

    private static string Ask(string name, string? defaultValue)
    {
        Console.Write(defaultValue is null ? $"{name}: " : $"{name} [{defaultValue}]: ");
        var input = Console.ReadLine();
        if (!string.IsNullOrWhiteSpace(input)) return input;
        return defaultValue ?? throw new ArgumentException($"A value is required for {name}.");
    }

    private static int Launch(Installation install)
    {
        var receipt = install.Current;
        if (receipt?.Version != ReleaseInfo.Version)
            throw new IOException("Run setup to install or repair this MultiVoid build.");
        var forkDll = install.Inside(ReleaseInfo.ModDll);
        if (!File.Exists(forkDll) || ReleaseInfo.Hash(forkDll) != ReleaseInfo.ModHash)
            throw new InvalidDataException("The MultiVoid DLL has changed. Run setup to repair it.");
        foreach (var (relative, hash) in ReleaseInfo.FixedLoaderFiles.Where(x => x.Key.EndsWith(".dll", StringComparison.Ordinal)))
            if (!File.Exists(install.Inside(relative)) || ReleaseInfo.Hash(install.Inside(relative)) != hash)
                throw new InvalidDataException("The loader DLL has changed. Run setup to repair it.");
        var duplicates = Paths.DetectForkDirectories(install.Inside("Shim/mod"), install.Inside(ReleaseInfo.Mod)).ToArray();
        if (duplicates.Length > 0)
            throw new IOException($"This profile contains another MultiVoid mod: {string.Join(", ", duplicates)}. Use a separate profile.");

        var helper = install.Inside("NativeLaunch.exe");
        var process = new ProcessStartInfo
        {
            WorkingDirectory = install.Root,
            UseShellExecute = false
        };
        foreach (var key in process.Environment.Keys.Where(k => k.StartsWith("VOTVCOOP_", StringComparison.OrdinalIgnoreCase)).ToArray())
            process.Environment.Remove(key);
        var paths = new[] { install.Inside("Game/" + ReleaseInfo.Shipping), install.Inside("Shim"),
            install.Inside("UserData"), install.Inside("Roaming") };
        if (OperatingSystem.IsWindows())
        {
            process.FileName = helper;
            foreach (var path in paths) process.ArgumentList.Add(path);
        }
        else
        {
            var runner = receipt.Runner ?? throw new IOException("Select Wine or Proton in the Linux installer.");
            process.FileName = runner.Executable;
            process.Environment["WINEPREFIX"] = runner.Prefix;
            process.Environment.TryGetValue("WINEDLLOVERRIDES", out var existingOverrides);
            process.Environment["WINEDLLOVERRIDES"] = WineOverrides(existingOverrides);
            var zDrive = new DirectoryInfo(Path.Combine(runner.Prefix, "dosdevices", "z:"));
            if (zDrive.LinkTarget is not null && zDrive.ResolveLinkTarget(true)?.FullName != "/")
                throw new IOException("Choose a Wine prefix whose Z: drive maps to /. The default private prefix works for new installs.");
            if (runner.Kind == "proton")
            {
                if (runner.ProtonDirectory is not null) process.Environment["PROTONPATH"] = runner.ProtonDirectory;
                process.Environment["GAMEID"] = "umu-default";
                process.Environment["PROTON_VERB"] = "waitforexitandrun";
            }
            process.ArgumentList.Add(helper);
            foreach (var path in paths) process.ArgumentList.Add(WinePath(path));
        }

        using var game = Process.Start(process) ?? throw new IOException("Could not start the game launcher.");
        game.WaitForExit();
        return game.ExitCode;
    }

    private static string WinePath(string path)
    {
        if (path.IndexOfAny(['\\', ':', '"', '<', '>', '|', '?', '*', '\n', '\r']) >= 0)
            throw new IOException($"The path contains characters unsupported by the Windows game: {path}.");
        return "Z:" + path.Replace('/', '\\');
    }

    private static string WineOverrides(string? previous)
    {
        var native = new HashSet<string>(["dwmapi", "main", "ue4ss"], StringComparer.OrdinalIgnoreCase);
        var overrides = new List<string>();
        foreach (var clause in (previous ?? string.Empty).Split(';', StringSplitOptions.RemoveEmptyEntries))
        {
            var item = clause.Split('=', 2);
            if (item.Length != 2) continue;
            var names = item[0].Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries)
                .Where(x => !native.Contains(x.EndsWith(".dll", StringComparison.OrdinalIgnoreCase) ? x[..^4] : x)).ToArray();
            if (names.Length > 0) overrides.Add(string.Join(',', names) + "=" + item[1]);
        }
        overrides.Add("dwmapi,main,ue4ss=n,b");
        return string.Join(';', overrides);
    }
}
