using System;
using System.IO;
using Xunit;

namespace Somnium.Core.Tests;

public sealed class ProxyInstallerTests : IDisposable
{
    private readonly DirectoryInfo _root = Directory.CreateTempSubdirectory("Somnium-");
    private readonly byte[] _payload = { 0x4d, 0x5a, 1, 2, 3 };
    private string Exe => Path.Combine(_root.FullName, "Lethal Company.exe");
    private string Target => Path.Combine(_root.FullName, "d3d11.dll");

    public ProxyInstallerTests() => File.WriteAllText(Exe, "game");
    public void Dispose() => _root.Delete(true);

    private ProxySetup Install()
    {
        using var source = new MemoryStream(_payload);
        return ProxyInstaller.Install(Exe, source);
    }

    [Fact]
    public void FirstLaunchInstallsOnce()
    {
        Assert.Equal(ProxySetup.Installed, Install());
        Assert.Equal(_payload, File.ReadAllBytes(Target));
        File.SetLastWriteTimeUtc(Target, new DateTime(2020, 1, 1, 0, 0, 0, DateTimeKind.Utc));
        Assert.Equal(ProxySetup.AlreadyPresent, Install());
        Assert.Equal(2020, File.GetLastWriteTimeUtc(Target).Year);
        Assert.Empty(_root.GetFiles("*.tmp"));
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
        Assert.Equal(ProxySetup.Failed, ProxyInstaller.Install(Exe, null));
        using var source = new MemoryStream(_payload);
        string other = Path.Combine(_root.FullName, "Other.exe");
        File.WriteAllText(other, "other");
        Assert.Equal(ProxySetup.Failed, ProxyInstaller.Install(other, source));
        File.Delete(Exe);
        Assert.Equal(ProxySetup.Failed, Install());
        Assert.False(File.Exists(Target));
    }

    [Fact]
    public void CheckOnlyWhenFrameGenerationNeedsSetup()
    {
        Assert.True(ProxyInstaller.Needed(true, true, SomniumStatusFlags.FfxLoaderLoaded));
        Assert.False(ProxyInstaller.Needed(false, true, 0));
        Assert.False(ProxyInstaller.Needed(true, false, 0));
        Assert.False(ProxyInstaller.Needed(true, true, SomniumStatusFlags.ProxyActive));
        Assert.False(ProxyInstaller.Needed(true, true, SomniumStatusFlags.FsrDeviceUnsupported));
    }

    [Theory]
    [InlineData(ProxySetup.Installed, CompatibilityIssue.Installed)]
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
