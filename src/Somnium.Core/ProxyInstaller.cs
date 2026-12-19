using System;
using System.IO;
using System.Security.Cryptography;

namespace Somnium.Core;

public enum ProxySetup
{
    None,
    Installed,
    AlreadyPresent,
    Conflict,
    Failed
}

public static class ProxyInstaller
{
    public static bool Needed(bool enabled, bool generation, SomniumStatusFlags flags) =>
        enabled && generation && (flags & (SomniumStatusFlags.ProxyActive |
            SomniumStatusFlags.FsrDeviceUnsupported | SomniumStatusFlags.FrameGenUnsupported)) == 0;

    // The caller supplies the resource embedded at build time, never a DLL
    // discovered in another mod, the current directory or a download.
    public static ProxySetup Install(string executable, Stream? bundled)
    {
        if (bundled == null || bundled.Length == 0 || !Path.IsPathFullyQualified(executable) ||
            !string.Equals(Path.GetFileName(executable), "Lethal Company.exe", StringComparison.OrdinalIgnoreCase) ||
            !File.Exists(executable))
            return ProxySetup.Failed;

        string root = Path.GetDirectoryName(executable)!;
        string target = Path.Combine(root, "d3d11.dll");
        if (File.Exists(target) || Directory.Exists(target))
            return Inspect(target, bundled);

        // Publish only a complete file. Move without replacement also protects
        // a file created by another installer after the existence check.
        string stage = Path.Combine(root, $".somnium-{Guid.NewGuid():N}.tmp");
        bool created = false;
        try
        {
            using (var output = new FileStream(stage, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                created = true;
                bundled.CopyTo(output);
                output.Flush(true);
                if (output.Length != bundled.Length) return ProxySetup.Failed;
            }
            File.Move(stage, target);
            created = false;
            return ProxySetup.Installed;
        }
        catch (IOException) when (File.Exists(target) || Directory.Exists(target))
        {
            return Inspect(target, bundled);
        }
        finally
        {
            if (created) File.Delete(stage);
        }
    }

    private static ProxySetup Inspect(string path, Stream bundled)
    {
        if ((File.GetAttributes(path) & (FileAttributes.Directory | FileAttributes.ReparsePoint)) != 0)
            return ProxySetup.Conflict;
        using var existing = File.OpenRead(path);
        if (existing.Length != bundled.Length) return ProxySetup.Conflict;
        bundled.Position = 0;
        using var hash = SHA256.Create();
        return hash.ComputeHash(existing).AsSpan().SequenceEqual(hash.ComputeHash(bundled))
            ? ProxySetup.AlreadyPresent : ProxySetup.Conflict;
    }
}
