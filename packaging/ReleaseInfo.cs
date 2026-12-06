using System.IO.Compression;
using System.Reflection;
using System.Security.Cryptography;

namespace MultiVoidSetup;

internal static class ReleaseInfo
{
    internal const string Name = "MultiVoid_Experimental";
    internal const string Version = "0.9.60319";
    internal const string Build = "b60319";
    internal const string Bin = "Game/VotV/Binaries/Win64";
    internal const string Shipping = "VotV/Binaries/Win64/VotV-Win64-Shipping.exe";
    internal const string Pak = "VotV/Content/Paks/VotV-WindowsNoEditor.pak";
    internal const string Mod = "Shim/mod/multivoid_experimental";
    internal const string ModDll = Mod + "/dlls/main.dll";
    internal const string ModHash = "62985A1728090AA52F6B0B48A1737D739B456DFADD918FB3DEB9A814B6C25AEB";
    internal const string GameHash = "AD478218EC5513CC4C1682937DB3214CBF2694D1DCD0583EB423447C049DD3AE";
    internal const string PakHash = "EB95DEC3F2E5BB80941A4E080C8B8E72BACD5CF8FF4D5848E64F7E4D2F6D7B1E";
    internal const string LoaderUrl = "https://thunderstore.io/package/download/Thunderstore/unreal_shimloader/1.1.7/";
    private const string LoaderHash = "8DEAF2A7246370F4E30F65AF37645CDEF481A28CB353D7285C3A62576BCBA853";

    internal static readonly Dictionary<string, string> FixedLoaderFiles = new()
    {
        [Bin + "/dwmapi.dll"] = "F43160F1BB26C24F8BA02D32F2D4B36F4551C57A2F45E0A40A93FFB16E4B1EF8",
        [Bin + "/ue4ss.dll"] = "8C4276AAB46D892207DDE5CB49C2621C67CEBFADF2C4577419B0E3D03E0910D5",
        [Bin + "/UE4SS-settings.ini"] = "C285F7D788F8176AFBD031FE9FFA9BE24E4D68CC1FF0656635CE458E3D171077"
    };

    internal static string Hash(string path)
    {
        using var stream = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(stream));
    }

    internal static Stream Resource(string name) => Assembly.GetExecutingAssembly().GetManifestResourceStream(name)
        ?? throw new InvalidDataException($"Missing installer resource {name}.");

    internal static IEnumerable<string> GameFiles()
    {
        using var input = new StreamReader(Resource("GameFiles.txt"));
        while (input.ReadLine() is { } line)
            if (line.Length > 0) yield return line;
    }

    internal static void CopyVerifiedLoader(string? archive, string target, Action<string> status)
    {
        if (archive is null)
        {
            status("Downloading unreal-shimloader 1.1.7 from Thunderstore...");
            using var client = new HttpClient { Timeout = TimeSpan.FromMinutes(2) };
            using var response = client.GetAsync(LoaderUrl, HttpCompletionOption.ResponseHeadersRead).GetAwaiter().GetResult();
            response.EnsureSuccessStatusCode();
            archive = Path.Combine(target, "loader-download.zip");
            using (var output = File.Create(archive))
            using (var input = response.Content.ReadAsStream())
                input.CopyTo(output);
        }
        if (Hash(archive) != LoaderHash)
            throw new InvalidDataException("The loader ZIP must be the official Thunderstore unreal_shimloader 1.1.7 download.");

        using var zip = ZipFile.OpenRead(archive);
        Extract(zip, "dwmapi.dll", target, Bin + "/dwmapi.dll");
        Extract(zip, "UE4SS/UE4SS.dll", target, Bin + "/ue4ss.dll");
        Extract(zip, "UE4SS/UE4SS-settings.ini", target, Bin + "/UE4SS-settings.ini");
        Extract(zip, "UE4SS/LICENSE", target, "Notices/UE4SS-LICENSE.txt");
        foreach (var (file, hash) in FixedLoaderFiles)
            if (Hash(Path.Combine(target, file)) != hash)
                throw new InvalidDataException($"Unexpected loader file: {file}.");
    }

    internal static void Extract(ZipArchive zip, string source, string root, string relative)
    {
        var entry = zip.GetEntry(source) ?? throw new InvalidDataException($"Missing package entry: {source}.");
        var file = Path.Combine(root, relative);
        Directory.CreateDirectory(Path.GetDirectoryName(file)!);
        entry.ExtractToFile(file);
    }
}
