using System.Security.Cryptography;
using System.Text;

namespace MultiVoidSetup;

internal static class Paths
{
    private static readonly StringComparison Comparison = OperatingSystem.IsWindows()
        ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
    private static readonly string Home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
    private static readonly string UserData = OperatingSystem.IsWindows()
        ? Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData)
        : DataHome();
    internal static readonly string DefaultProfile = Path.Combine(UserData, "MultiVoid-Experimental");

    private static string DataHome()
    {
        var xdg = Environment.GetEnvironmentVariable("XDG_DATA_HOME");
        return xdg is not null && Path.IsPathFullyQualified(xdg) ? xdg : Path.Combine(Home, ".local", "share");
    }

    internal static string Normalize(string path)
    {
        if (path == "~") path = Home;
        else if (path.StartsWith("~/", StringComparison.Ordinal)) path = Path.Combine(Home, path[2..]);
        return Path.TrimEndingDirectorySeparator(Path.GetFullPath(path));
    }

    internal static bool Same(string first, string second) => Normalize(first).Equals(Normalize(second), Comparison);

    internal static bool Overlaps(string first, string second)
    {
        first = Normalize(first) + Path.DirectorySeparatorChar;
        second = Normalize(second) + Path.DirectorySeparatorChar;
        return first.StartsWith(second, Comparison) || second.StartsWith(first, Comparison);
    }

    internal static bool IsGame(string path) => File.Exists(Path.Combine(path, ReleaseInfo.Shipping));

    internal static string GameRoot(string path)
    {
        var candidate = Normalize(path);
        if (File.Exists(candidate)) candidate = Path.GetDirectoryName(candidate)!;
        if (IsGame(candidate)) return candidate;
        var conventional = Path.Combine(candidate, "WindowsNoEditor");
        if (IsGame(conventional)) return conventional;
        var parent = Directory.GetParent(candidate)?.Parent?.Parent?.FullName;
        if (parent is not null && Same(Path.Combine(parent, "VotV/Binaries/Win64"), candidate) && IsGame(parent))
            return parent;
        throw new DirectoryNotFoundException("Choose the Voices of the Void 0.9.0n folder containing VotV.exe and VotV/Binaries/Win64.");
    }

    internal static IEnumerable<string> FindGames()
    {
        var candidates = new HashSet<string>(OperatingSystem.IsWindows() ? StringComparer.OrdinalIgnoreCase : StringComparer.Ordinal);
#if WINDOWS
        var desktop = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
        if (Directory.Exists(desktop))
        {
            var shellType = Type.GetTypeFromProgID("WScript.Shell");
            if (shellType is not null)
            {
                dynamic shell = Activator.CreateInstance(shellType)!;
                foreach (var link in Directory.EnumerateFiles(desktop, "*.lnk"))
                {
                    try
                    {
                        string target = shell.CreateShortcut(link).TargetPath;
                        if (Path.GetFileName(target).StartsWith("VotV", StringComparison.OrdinalIgnoreCase))
                            candidates.Add(GameRoot(target));
                    }
                    catch (Exception error) when (error is IOException or ArgumentException or System.Runtime.InteropServices.COMException) { }
                }
            }
        }
#endif
        foreach (var top in new[] { Path.Combine(Home, "Downloads"), Path.Combine(Home, "Games") })
        {
            if (!Directory.Exists(top)) continue;
            var options = new EnumerationOptions { RecurseSubdirectories = true, MaxRecursionDepth = 4, IgnoreInaccessible = true,
                AttributesToSkip = FileAttributes.ReparsePoint | FileAttributes.System };
            foreach (var file in Directory.EnumerateFiles(top, "VotV.exe", options))
            {
                var location = Path.GetDirectoryName(file)!;
                if (IsGame(location)) candidates.Add(location);
                if (candidates.Count >= 12) break;
            }
        }
        return candidates.Order().ToArray();
    }

    internal static IEnumerable<string> DetectOtherMods(string game)
    {
        var bin = Path.Combine(game, "VotV/Binaries/Win64");
        foreach (var file in Directory.EnumerateFiles(bin))
        {
            var name = Path.GetFileName(file);
            if (name.Equals("ue4ss.dll", StringComparison.OrdinalIgnoreCase) ||
                name.Equals("dwmapi.dll", StringComparison.OrdinalIgnoreCase) ||
                (name.StartsWith("multivoid", StringComparison.OrdinalIgnoreCase) && name.EndsWith(".dll", StringComparison.OrdinalIgnoreCase)))
                yield return name;
        }
        foreach (var name in DetectForkDirectories(Path.Combine(bin, "Mods"), current: null)) yield return name;
    }

    internal static IEnumerable<string> DetectForkDirectories(string modRoot, string? current)
    {
        if (!Directory.Exists(modRoot)) yield break;
        foreach (var dir in Directory.EnumerateDirectories(modRoot))
        {
            if (current is not null && Same(dir, current)) continue;
            var name = Path.GetFileName(dir);
            if ((name.Contains("multivoid", StringComparison.OrdinalIgnoreCase) ||
                 name.Contains("watchersofthevoid", StringComparison.OrdinalIgnoreCase)) &&
                File.Exists(Path.Combine(dir, "dlls/main.dll")))
                yield return name;
        }
    }

    internal static string? FindRunner(string name)
    {
        // PATH entries without absolute locations are deliberately omitted.
        foreach (var dir in (Environment.GetEnvironmentVariable("PATH") ?? string.Empty).Split(Path.PathSeparator))
        {
            if (!Path.IsPathFullyQualified(dir)) continue;
            var candidate = Path.Combine(dir, name);
            if (File.Exists(candidate)) return candidate;
        }
        return null;
    }

    internal static string Shortcut(Installation install)
    {
        var isDefault = Same(install.Root, DefaultProfile);
        var suffix = isDefault ? string.Empty : "-" + Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(
            OperatingSystem.IsWindows() ? install.Root.ToUpperInvariant() : install.Root)))[..12].ToLowerInvariant();
        if (OperatingSystem.IsWindows())
            return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), $"MultiVoid Experimental{suffix}.lnk");
        return Path.Combine(UserData, "applications", $"multivoid-experimental{suffix}.desktop");
    }

    internal static string CreateShortcut(Installation install, string staging)
    {
        var launcher = install.Inside(Installation.App);
#if WINDOWS
        var output = Path.Combine(staging, "launch.lnk");
        var shellType = Type.GetTypeFromProgID("WScript.Shell") ?? throw new IOException("Windows shortcuts are unavailable.");
        dynamic shell = Activator.CreateInstance(shellType)!;
        dynamic link = shell.CreateShortcut(output);
        link.TargetPath = launcher;
        link.Arguments = $"--launch --profile \"{install.Root}\"";
        link.WorkingDirectory = install.Root;
        link.IconLocation = install.Inside("Game/VotV.exe") + ",0";
        link.Description = "Voices of the Void 0.9.0n with MultiVoid Experimental";
        link.Save();
        return output;
#else
        var output = Path.Combine(staging, "launch.desktop");
        File.WriteAllText(output, $"""
            [Desktop Entry]
            Type=Application
            Name=MultiVoid Experimental
            Comment=Voices of the Void 0.9.0n with MultiVoid Experimental
            Exec={DesktopArgument(launcher)} --launch --profile {DesktopArgument(install.Root)}
            Icon=applications-games
            Terminal=false
            Categories=Game;

            """);
        return output;
#endif
    }

    private static string DesktopArgument(string path)
    {
        if (path.Contains('\n') || path.Contains('\r')) throw new IOException("Desktop shortcut paths cannot contain newlines.");
        // Escape Exec quotes first, then the desktop entry's general string escapes.
        var quoted = path.Replace("\\", "\\\\").Replace("\"", "\\\"").Replace("`", "\\`").Replace("$", "\\$");
        return "\"" + quoted.Replace("\\", "\\\\").Replace("%", "%%") + "\"";
    }
}
