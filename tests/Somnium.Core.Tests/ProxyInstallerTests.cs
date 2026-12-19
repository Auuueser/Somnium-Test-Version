using System;
using System.IO;
using Xunit;

namespace Somnium.Core.Tests;

public sealed class ProxyInstallerTests : IDisposable
{
    private readonly DirectoryInfo _root = Directory.CreateTempSubdirectory("Somnium-");
    private readonly byte[] _payload = { 0x4d, 0x5a, 1, 2, 3 };
    private string Exe => Path.Combine(_root.FullName, "Lethal Company.exe");
    private string Plugin => Path.Combine(_root.FullName, "profile", "Somnium.dll");
    private string Record => Path.Combine(_root.FullName, "Somnium.d3d11.install");
    private string Target => Path.Combine(_root.FullName, "d3d11.dll");
    private string Helper => Path.Combine(_root.FullName, "Somnium.Uninstall.ps1");

    public ProxyInstallerTests() => File.WriteAllText(Exe, "game");
    public void Dispose() => _root.Delete(true);

    private ProxySetup Install()
    {
        using var source = new MemoryStream(_payload);
        using var cleanup = new MemoryStream(new byte[] { 10, 20 });
        return ProxyInstaller.Install(Exe, source, Plugin, cleanup);
    }

    [Fact]
    public void FirstLaunchInstallsOnce()
    {
        Assert.Equal(ProxySetup.Installed, Install());
        Assert.Equal(_payload, File.ReadAllBytes(Target));
        Assert.Equal(new byte[] { 10, 20 }, File.ReadAllBytes(Path.Combine(_root.FullName, "Somnium.Uninstall.ps1")));
        File.SetLastWriteTimeUtc(Target, new DateTime(2020, 1, 1, 0, 0, 0, DateTimeKind.Utc));
        Assert.Equal(ProxySetup.AlreadyPresent, Install());
        Assert.Equal(2020, File.GetLastWriteTimeUtc(Target).Year);
        Assert.Empty(_root.GetFiles("*.tmp"));
    }

    [Fact]
    public void ReportOnlyConflictsAndRepairs()
    {
        ProxySetup Run(out string issue) => ProxyInstaller.Install(Exe, new MemoryStream(_payload),
            Plugin, new MemoryStream(new byte[] { 10, 20 }), out issue);
        Assert.Equal(ProxySetup.Installed, Run(out var message));
        Assert.Empty(message);
        Assert.Equal(ProxySetup.AlreadyPresent, Run(out message));
        Assert.Empty(message);
        File.Delete(Helper);
        Assert.Equal(ProxySetup.AlreadyPresent, Run(out message));
        Assert.Contains("Somnium.Uninstall.ps1 missing", message);
        File.Delete(Record);
        Run(out message);
        Assert.Contains("Somnium.d3d11.install missing", message);
        File.Delete(Target);
        Assert.Equal(ProxySetup.Installed, Run(out message));
        Assert.Contains("d3d11.dll missing", message);
        Assert.Contains("automatically repaired", message);
        File.WriteAllText(Target, "foreign");
        Assert.Equal(ProxySetup.Conflict, Run(out message));
        Assert.Contains("preserved", message);
    }

    [Fact]
    public void MissingComponentCanBeReinstalledWithoutDroppingAnotherProfile()
    {
        Assert.Equal(ProxySetup.Installed, Install());
        using var source = new MemoryStream(_payload);
        var other = Path.Combine(_root.FullName, "other", "Somnium.dll");
        ProxyInstaller.RegisterProfile(Exe, other, source);
        File.Delete(Target);
        Assert.Equal(ProxySetup.Installed, Install());
        Assert.Contains(other, File.ReadAllLines(Record));
        Assert.Equal(_payload, File.ReadAllBytes(Target));
        File.Delete(Helper);
        Assert.Equal(ProxySetup.AlreadyPresent, Install());
        Assert.Equal(new byte[] { 10, 20 }, File.ReadAllBytes(Helper));
        Assert.Contains(other, File.ReadAllLines(Record));
    }

    [Fact]
    public void RebuildRecordOnlyForMatchingPair()
    {
        File.WriteAllBytes(Target, _payload);
        Assert.Equal(ProxySetup.AlreadyPresent, Install());
        Assert.False(File.Exists(Record));
        File.WriteAllBytes(Helper, new byte[] { 10, 20 });
        Assert.Equal(ProxySetup.AlreadyPresent, Install());
        Assert.Contains(Plugin, File.ReadAllLines(Record));
    }

    [Fact]
    public void ChangedFilesOrMismatchedLocationPreventRepair()
    {
        Install();
        string snapshot = File.ReadAllText(Record);
        File.WriteAllText(Helper, "third party");
        File.Delete(Target);
        Assert.Equal(ProxySetup.Conflict, Install());
        Assert.Equal("third party", File.ReadAllText(Helper));
        Assert.False(File.Exists(Target));
        Assert.Equal(snapshot, File.ReadAllText(Record));
        File.Delete(Helper);
        File.WriteAllText(Record, snapshot.Replace(Target, Target + ".other"));
        Assert.Throws<IOException>(() => Install());
        Assert.False(File.Exists(Target));
        Assert.False(File.Exists(Helper));
    }

    [Fact]
    public void UpgradeNoticeAlsoAppearsWhenPreviousProxyIsStillLoaded()
    {
        var status = new SomniumRuntimeStatus { StatusFlags = (uint)SomniumStatusFlags.ProxyActive };
        var notice = new CompatibilityNotice();
        for (int i = 0; i < 2; i++) notice.Observe(true, false, true, default, true, status, ProxySetup.Updated);
        Assert.Equal(CompatibilityIssue.Updated, notice.Visible);
    }

    [Fact]
    public void NeverOverwriteAnExistingCleanupFile()
    {
        string helper = Path.Combine(_root.FullName, "Somnium.Uninstall.ps1");
        File.WriteAllText(helper, "foreign");
        Assert.Throws<IOException>(() => Install());
        Assert.Equal("foreign", File.ReadAllText(helper));
        Assert.False(File.Exists(Target));
        Assert.False(File.Exists(Record));
        Assert.Empty(_root.GetFiles("*.tmp"));
    }

    [Fact]
    public void ProfilesShareOneRecordWithoutAdoptingUnknownFiles()
    {
        Assert.Equal(ProxySetup.Installed, Install());
        string second = Path.Combine(_root.FullName, "other", "Somnium.dll");
        for (int i = 0; i < 2; ++i)
        {
            using var bundled = new MemoryStream(_payload);
            Assert.Equal(ProxySetup.None, ProxyInstaller.RegisterProfile(Exe, second, bundled));
        }
        var lines = File.ReadAllLines(Record);
        Assert.Equal(5, lines.Length);
        Assert.Equal(Target, lines[2]);
        Assert.Equal(Plugin, lines[3]);
        Assert.Equal(second, lines[4]);
        File.Delete(Record);
        using var newer = new MemoryStream(new byte[] { 4, 5, 6 });
        Assert.Equal(ProxySetup.Outdated, ProxyInstaller.RegisterProfile(Exe, second, newer));
        Assert.False(File.Exists(Record));
        Assert.Equal(_payload, File.ReadAllBytes(Target));
    }

    [Fact]
    public void FailedRecordCreationLeavesNoComponentOrTemporaryFile()
    {
        File.WriteAllText(Record, "foreign");
        Assert.Throws<IOException>(() => Install());
        Assert.False(File.Exists(Target));
        Assert.Equal("foreign", File.ReadAllText(Record));
        Assert.Empty(_root.GetFiles("*.tmp"));
    }

    [Fact]
    public void AbsentLoaderWrongAbiAndNativeFailuresBlockInstallation()
    {
        var status = new SomniumRuntimeStatus();
        Assert.False(ProxyInstaller.RuntimeReady(status));
        status.AbiVersion = SomniumConstants.NativeAbiVersion;
        Assert.False(ProxyInstaller.RuntimeReady(status));
        status.StatusFlags = (uint)SomniumStatusFlags.FfxLoaderLoaded;
        Assert.True(ProxyInstaller.RuntimeReady(status));
        status.LastErrorCode = -6;
        Assert.False(ProxyInstaller.RuntimeReady(status));
        status.LastErrorCode = 0;
        ++status.AbiVersion;
        Assert.False(ProxyInstaller.RuntimeReady(status));
    }

    [Fact]
    public void ManifestRejectsMissingAndCorruptComponents()
    {
        var text = new System.Text.StringBuilder();
        foreach (string name in new[] { "Somnium.Native.dll", "amd_fidelityfx_loader_dx12.dll",
            "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll" })
        {
            File.WriteAllBytes(Path.Combine(_root.FullName, name), _payload);
            text.AppendLine(Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(_payload)) + " " + name);
        }
        bool Valid(out string detail) => ProxyInstaller.VerifyRuntime(_root.FullName,
            new MemoryStream(System.Text.Encoding.UTF8.GetBytes(text.ToString())), out detail);
        Assert.True(Valid(out var detail));
        Assert.Empty(detail);
        var path = Path.Combine(_root.FullName, "amd_fidelityfx_upscaler_dx12.dll");
        File.WriteAllBytes(path, new byte[] { 1, 2, 3 });
        Assert.False(Valid(out detail));
        Assert.Equal($"checksum mismatch: {path}", detail);
        File.Delete(path);
        Assert.False(Valid(out detail));
        Assert.Equal($"missing file: {path}", detail);
    }

    [Fact]
    public void SameLengthForeignDllIsUntouched()
    {
        byte[] original = { 0x4d, 0x5a, 3, 2, 1 };
        File.WriteAllBytes(Target, original);
        Assert.Equal(ProxySetup.Conflict, Install());
        Assert.Equal(original, File.ReadAllBytes(Target));
    }

    [Fact]
    public void DirectoryAtDestinationIsNotReplaced()
    {
        Directory.CreateDirectory(Target);
        Assert.Equal(ProxySetup.Conflict, Install());
        Assert.True(Directory.Exists(Target));
    }

    [Fact]
    public void InvalidPackageOrHostWritesNothing()
    {
        using var source = new MemoryStream(_payload);
        Assert.Equal(ProxySetup.Failed, ProxyInstaller.Install(Exe, null, Plugin, source));
        Assert.Equal(ProxySetup.Failed, ProxyInstaller.Install(Exe, source, Plugin, null));
        string other = Path.Combine(_root.FullName, "Other.exe");
        File.WriteAllText(other, "other");
        Assert.Equal(ProxySetup.Failed, ProxyInstaller.Install(other, source, Plugin, source));
        File.Delete(Exe);
        Assert.Equal(ProxySetup.Failed, Install());
        Assert.False(File.Exists(Target));
    }

    [Fact]
    public void CheckOnlyWhenFrameGenerationNeedsSetup()
    {
        Assert.True(ProxyInstaller.Requested(true, true, SomniumStatusFlags.FfxLoaderLoaded));
        Assert.False(ProxyInstaller.Requested(false, true, 0));
        Assert.False(ProxyInstaller.Requested(true, false, 0));
        Assert.False(ProxyInstaller.Requested(true, true, SomniumStatusFlags.ProxyActive));
        Assert.False(ProxyInstaller.Requested(true, true, SomniumStatusFlags.FsrDeviceUnsupported));
    }

    [Theory]
    [InlineData(ProxySetup.Incomplete, CompatibilityIssue.Incomplete)]
    [InlineData(ProxySetup.Outdated, CompatibilityIssue.Outdated)]
    [InlineData(ProxySetup.Installed, CompatibilityIssue.Installed)]
    [InlineData(ProxySetup.Updated, CompatibilityIssue.Updated)]
    [InlineData(ProxySetup.Conflict, CompatibilityIssue.ProxyConflict)]
    [InlineData(ProxySetup.Failed, CompatibilityIssue.InstallFailed)]
    [InlineData(ProxySetup.AlreadyPresent, CompatibilityIssue.ProxyInactive)]
    public void SetupNoticeWorksAtMenuAndDismissesOnce(ProxySetup setup, CompatibilityIssue issue)
    {
        var notice = new CompatibilityNotice();
        void Poll() => notice.Observe(true, false, false, default, true, default, setup);
        Poll();
        Poll();
        Assert.Equal(issue, notice.Visible);
        Assert.NotEmpty(notice.Message(true, default).Title);
        Assert.NotEmpty(notice.Message(false, default).Detail);
        notice.Dismiss();
        Poll();
        Poll();
        Assert.Equal(CompatibilityIssue.None, notice.Visible);
    }
}
