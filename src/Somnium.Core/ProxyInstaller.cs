using System;
using System.IO;
using System.Security.Cryptography;
using System.Text;

namespace Somnium.Core;

public enum ProxySetup
{
    None,
    Installed,
    AlreadyPresent,
    Conflict,
    Failed,
    Incomplete,
    Outdated
}

public static class ProxyInstaller
{
    public static bool Requested(bool enabled, bool generation, SomniumStatusFlags flags) =>
        enabled && generation && (flags & (SomniumStatusFlags.ProxyActive |
            SomniumStatusFlags.FsrDeviceUnsupported | SomniumStatusFlags.FrameGenUnsupported)) == 0;

    public static bool RuntimeReady(in SomniumRuntimeStatus status) =>
        status.AbiVersion == SomniumConstants.NativeAbiVersion && status.LastErrorCode == 0 &&
        ((SomniumStatusFlags)status.StatusFlags & SomniumStatusFlags.FfxLoaderLoaded) != 0;

    private const string RecordName = "Somnium.d3d11.install";
    private const string Header = "Somnium proxy v2 ";
    private static string Digest(Stream data)
    {
        using var hash = SHA256.Create();
        return BitConverter.ToString(hash.ComputeHash(data)).Replace("-", "");
    }

    public static bool VerifyRuntime(string directory, Stream? manifest) =>
        VerifyRuntime(directory, manifest, out _);

    public static bool VerifyRuntime(string directory, Stream? manifest, out string reason)
    {
        reason = "invalid or incomplete embedded runtime manifest";
        if (manifest == null) return false;
        using var reader = new StreamReader(manifest);
        var expected = new System.Collections.Generic.HashSet<string>(StringComparer.OrdinalIgnoreCase)
        {
            SomniumConstants.NativeDllName, "amd_fidelityfx_loader_dx12.dll",
            "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll"
        };
        while (reader.ReadLine() is string line)
        {
            if (line.Length < 66 || line[64] != ' ' || !expected.Remove(line.Substring(65))) return false;
            var path = Path.Combine(directory, line.Substring(65));
            if (!File.Exists(path))
            {
                reason = $"missing file: {path}";
                return false;
            }
            using var file = File.OpenRead(path);
            if (Digest(file) != line.Substring(0, 64))
            {
                reason = $"checksum mismatch: {path}";
                return false;
            }
        }
        if (expected.Count != 0) return false;
        reason = string.Empty;
        return true;
    }

    // A shared install belongs to the game, not the last profile that ran.
    // Never adopt an unrecorded file, even when its contents match our build.
    public static ProxySetup RegisterProfile(string executable, string plugin, Stream bundled)
    {
        string root = Path.GetDirectoryName(executable)!;
        string path = Path.Combine(root, RecordName);
        string target = Path.Combine(root, "d3d11.dll");
        if (!File.Exists(target) || (File.GetAttributes(target) & FileAttributes.ReparsePoint) != 0)
            return ProxySetup.None;
        using var file = File.OpenRead(target);
        string digest = Digest(file);
        if (File.Exists(path) && (File.GetAttributes(path) & FileAttributes.ReparsePoint) == 0)
        {
            string[] lines = File.ReadAllLines(path);
            if (lines.Length >= 4 && (lines[0] == "Somnium proxy v1" ||
                lines[0].StartsWith(Header, StringComparison.Ordinal) && lines[0].Length == Header.Length + 64) &&
                lines[1] == digest &&
                string.Equals(lines[2], target, StringComparison.OrdinalIgnoreCase) &&
                !Array.Exists(lines, entry => entry.Equals(plugin, StringComparison.OrdinalIgnoreCase)))
                File.AppendAllText(path, plugin + Environment.NewLine, new UTF8Encoding(false));
        }
        return digest == Digest(bundled) ? ProxySetup.None : ProxySetup.Outdated;
    }

    // The caller supplies the resource embedded at build time, never a DLL
    // discovered in another mod, the current directory or a download.
    public static ProxySetup Install(string executable, Stream? bundled, string plugin, Stream? cleanup)
    {
        if (bundled == null || bundled.Length == 0 || cleanup == null || cleanup.Length == 0 ||
            !Path.IsPathFullyQualified(executable) ||
            !string.Equals(Path.GetFileName(executable), "Lethal Company.exe", StringComparison.OrdinalIgnoreCase) ||
            !File.Exists(executable) || !Path.IsPathFullyQualified(plugin) ||
            !string.Equals(Path.GetFileName(plugin), "Somnium.dll", StringComparison.OrdinalIgnoreCase))
            return ProxySetup.Failed;

        string root = Path.GetDirectoryName(executable)!;
        string target = Path.Combine(root, "d3d11.dll");
        string record = Path.Combine(root, RecordName);
        string helper = Path.Combine(root, "Somnium.Uninstall.ps1");
        if (File.Exists(target) || Directory.Exists(target))
            return Inspect(target, bundled);

        // Publish only a complete file. Move without replacement also protects
        // a file created by another installer after the existence check.
        string stage = Path.Combine(root, $".somnium-{Guid.NewGuid():N}.tmp");
        bool created = false;
        bool recordCreated = false;
        bool helperCreated = false;
        try
        {
            using (var output = new FileStream(stage, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                created = true;
                bundled.CopyTo(output);
                output.Flush(true);
                if (output.Length != bundled.Length) return ProxySetup.Failed;
            }
            bundled.Position = 0;
            using (var stream = new FileStream(record, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                recordCreated = true;
                using var writer = new StreamWriter(stream, new UTF8Encoding(false));
                writer.WriteLine(Header + Digest(cleanup));
                cleanup.Position = 0;
                writer.WriteLine(Digest(bundled));
                writer.WriteLine(target);
                writer.WriteLine(plugin);
            }
            using (var stream = new FileStream(helper, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                helperCreated = true;
                cleanup.CopyTo(stream);
                stream.Flush(true);
                if (stream.Length != cleanup.Length) return ProxySetup.Failed;
            }
            File.Move(stage, target);
            helperCreated = false;
            created = false;
            recordCreated = false;
            return ProxySetup.Installed;
        }
        catch (IOException) when (File.Exists(target) || Directory.Exists(target))
        {
            return Inspect(target, bundled);
        }
        finally
        {
            if (helperCreated) File.Delete(helper);
            if (recordCreated) File.Delete(record);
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
