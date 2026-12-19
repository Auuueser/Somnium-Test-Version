using System;
using System.IO;
using System.Collections.Generic;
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
    Outdated,
    Updated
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

    // Only migrate builds distributed by this project. A receipt alone cannot
    // authorize replacing another mod's DLL, nor can an older build downgrade us.
    private static readonly Dictionary<string, string> PreviousBuilds = new()
    {
        ["FF869D4FD68245BE94348EFF02872434BCEF048FE0F95763973237B711CAC19F"] = "", // v1
        ["C3D08EA8BD0782EF4B4B17CAE0297BF080EB45F6CA55079DD165445C0ED42340"] =
            "903E081F3D48A65DECB2918864CD42A4A595CCBFEAC1132921FE23BA0682EED5",
        ["3295B9B4E02B048B287CF8D577D1C96DBD8D340307C65A5364CBCF30DBE0E33A"] =
            "D4B6DD7A08C6D0B5F28216A9B31CB910B2344FD603BDCC48DED950ACFC65F76E"
    };

    private static string? FileDigest(string path)
    {
        try
        {
            if ((File.GetAttributes(path) & (FileAttributes.Directory | FileAttributes.ReparsePoint)) != 0)
                return "not a regular file";
            using var stream = File.OpenRead(path);
            return Digest(stream);
        }
        catch (FileNotFoundException) { return null; }
    }

    private static bool ValidPlugin(string path) =>
        Path.IsPathFullyQualified(path) && path.IndexOfAny(new[] { '\r', '\n', '\0' }) < 0 &&
        string.Equals(Path.GetFileName(path), "Somnium.dll", StringComparison.OrdinalIgnoreCase);

    private static string[] ReadRecord(string path, string target)
    {
        if (new FileInfo(path).Length > 65536) throw new IOException("Oversized Somnium installation record.");
        var lines = File.ReadAllLines(path, new UTF8Encoding(false, true));
        if (lines.Length < 4 || !string.Equals(lines[2], target, StringComparison.OrdinalIgnoreCase) ||
            (lines[0] != "Somnium proxy v1" && (!lines[0].StartsWith(Header, StringComparison.Ordinal) ||
                lines[0].Length != Header.Length + 64)) || lines[1].Length != 64)
            throw new IOException("Invalid Somnium installation record. Files preserved.");
        for (int i = 3; i < lines.Length; ++i)
            if (!ValidPlugin(lines[i])) throw new IOException("Invalid Somnium profile in installation record.");
        return lines;
    }

    private static bool Includes(string[] lines, string plugin) =>
        Array.Exists(lines, line => line.Equals(plugin, StringComparison.OrdinalIgnoreCase));

    // Disabled profiles can share an existing installation, but must not trigger an upgrade.
    public static ProxySetup RegisterProfile(string executable, string plugin, Stream bundled)
    {
        string root = Path.GetDirectoryName(executable)!;
        string path = Path.Combine(root, RecordName);
        string target = Path.Combine(root, "d3d11.dll");
        var digest = FileDigest(target);
        if (digest == null) return ProxySetup.None;
        if (ValidPlugin(plugin) && FileDigest(path) is string recordHash && recordHash.Length == 64)
        {
            var lines = ReadRecord(path, target);
            if (lines[1] == digest && !Includes(lines, plugin))
                SaveRecord(path, recordHash, lines, plugin);
        }
        return digest == Digest(bundled) ? ProxySetup.None : ProxySetup.Outdated;
    }

    private static byte[] RecordBytes(string[] lines, string plugin)
    {
        string text = string.Join("\r\n", lines) + "\r\n";
        if (!Includes(lines, plugin)) text += plugin + "\r\n";
        var bytes = Encoding.UTF8.GetBytes(text);
        if (bytes.Length > 65536) throw new IOException("Somnium installation record is full.");
        return bytes;
    }

    private static void SaveRecord(string path, string expected, string[] lines, string plugin)
    {
        using var data = new MemoryStream(RecordBytes(lines, plugin));
        using var change = new Change(path, expected, data);
        change.Commit();
    }

    // Prepare a complete replacement on the same volume. If a later step fails,
    // restore the original only while our newly written content is still present.
    private sealed class Change : IDisposable
    {
        private readonly string _path;
        private readonly string? _backup;
        private readonly string _written;
        private bool _committed;

        public Change(string path, string? expected, Stream data, string? backup = null)
        {
            _path = path;
            string stage = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
            data.Position = 0;
            _written = Digest(data);
            data.Position = 0;
            var file = new FileStream(stage, FileMode.CreateNew, FileAccess.Write, FileShare.None);
            try
            {
                using (file) { data.CopyTo(file); file.Flush(true); }
                if (FileDigest(stage) != _written || FileDigest(path) != expected)
                    throw new IOException($"Installation file changed: {path}");
                if (expected == null) File.Move(stage, path);
                else
                {
                    _backup = backup ?? stage + ".previous";
                    if (FileDigest(_backup) != null) throw new IOException($"Existing backup preserved: {_backup}");
                    File.Replace(stage, path, _backup);
                }
            }
            finally { if (File.Exists(stage)) File.Delete(stage); }
        }

        public void Commit() => _committed = true;

        public void Dispose()
        {
            if (!_committed)
            {
                if (FileDigest(_path) != _written)
                    throw new IOException($"Rollback stopped: {_path} changed during installation. Backup: {_backup}");
                if (_backup == null) File.Delete(_path);
                else File.Replace(_backup, _path, null);
            }
            else if (_backup != null)
            {
                // A running game can keep the previous DLL mapped until exit.
                try { File.Delete(_backup); }
                catch (UnauthorizedAccessException) when (_backup.EndsWith("Somnium.d3d11.previous", StringComparison.Ordinal)) { }
                catch (IOException) when (_backup.EndsWith("Somnium.d3d11.previous", StringComparison.Ordinal)) { }
            }
        }
    }

    public static ProxySetup Install(string executable, Stream? bundled, string plugin, Stream? cleanup) =>
        Install(executable, bundled, plugin, cleanup, out _);

    public static ProxySetup Install(string executable, Stream? bundled, string plugin, Stream? cleanup, out string issue)
    {
        issue = "";
        if (bundled == null || bundled.Length == 0 || cleanup == null || cleanup.Length == 0 ||
            !Path.IsPathFullyQualified(executable) ||
            !string.Equals(Path.GetFileName(executable), "Lethal Company.exe", StringComparison.OrdinalIgnoreCase) ||
            !File.Exists(executable) || !ValidPlugin(plugin))
        {
            issue = "invalid game or plugin path, or missing bundled component";
            return ProxySetup.Failed;
        }

        string root = Path.GetDirectoryName(executable)!;
        string target = Path.Combine(root, "d3d11.dll");
        string record = Path.Combine(root, RecordName);
        string helper = Path.Combine(root, "Somnium.Uninstall.ps1");
        string previous = Path.Combine(root, "Somnium.d3d11.previous");
        string current = Digest(bundled), script = Digest(cleanup);
        var installed = FileDigest(target);
        if (installed != null && installed != current && !PreviousBuilds.ContainsKey(installed))
        {
            issue = $"unknown or linked d3d11.dll preserved (found={installed}, expected={current})";
            return ProxySetup.Conflict;
        }
        var recordHash = FileDigest(record);
        var helperHash = FileDigest(helper);
        string[] lines;
        if (recordHash != null)
        {
            if (recordHash.Length != 64) throw new IOException("Linked or invalid Somnium record.");
            lines = ReadRecord(record, target);
            string recordedHelper = lines[0] == "Somnium proxy v1" ? "" : lines[0].Substring(Header.Length);
            if ((installed != null && installed != lines[1]) ||
                (helperHash != null && helperHash != recordedHelper) ||
                (lines[1] == current ? recordedHelper != script :
                    !PreviousBuilds.TryGetValue(lines[1], out var known) || recordedHelper != known))
            {
                issue = $"installation mismatch, files preserved (d3d11.dll={installed ?? "missing"}, " +
                    $"recorded={lines[1]}, Somnium.Uninstall.ps1={helperHash ?? "missing"}, recorded={recordedHelper})";
                return ProxySetup.Conflict;
            }
            if (installed == null) issue = "d3d11.dll missing";
            if (helperHash == null && recordedHelper.Length != 0)
                issue += (issue.Length == 0 ? "" : ", ") + "Somnium.Uninstall.ps1 missing";
        }
        else
        {
            // A DLL on its own may be a developer/manual install. Reconstruct a
            // lost receipt only for an exact known DLL + cleanup script pair.
            if (installed != null && helperHash == null)
            {
                if (installed != current) issue = "older d3d11.dll without installation record, not replaced";
                return installed == current ? ProxySetup.AlreadyPresent : ProxySetup.Conflict;
            }
            if (helperHash != null && (installed == null ||
                helperHash != (installed == current ? script : PreviousBuilds[installed])))
                throw new IOException("Unrecognized Somnium cleanup file. Files preserved.");
            lines = new[] { Header + script, current, target };
            if (installed != null) issue = RecordName + " missing";
        }

        if (recordHash != null && installed == current && FileDigest(previous) is string old && PreviousBuilds.ContainsKey(old))
            File.Delete(previous);
        var writeRecord = recordHash == null || lines[1] != current || !Includes(lines, plugin);
        lines[0] = Header + script;
        lines[1] = current;
        using var data = new MemoryStream(RecordBytes(lines, plugin));
        using var tool = helperHash == script ? null : new Change(helper, helperHash, cleanup);
        using var receipt = !writeRecord ? null : new Change(record, recordHash, data);
        using var component = installed == current ? null : new Change(target, installed, bundled, previous);
        component?.Commit();
        receipt?.Commit();
        tool?.Commit();
        if (issue.Length != 0) issue += ", automatically repaired";
        return installed == current ? ProxySetup.AlreadyPresent :
            installed == null ? ProxySetup.Installed : ProxySetup.Updated;
    }
}
