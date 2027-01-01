//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using Arsenal.ImageMounter.Devio.Server.Services;
using DiscUtils.Streams;
using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using Xunit;
using static Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory;

namespace Arsenal.ImageMounter.Tests;

/// <summary>
/// Provider selection for VHD images with and without the VhdAccess driver. Simulated driver states only show which
/// route is selected, not that the driver works.
/// </summary>
public sealed class VhdAccessTests : IDisposable
{
    private const long Capacity = 16L << 20;
    private const int SectorSize = 512;

    private readonly string directory = Path.Combine(Path.GetTempPath(), Path.GetRandomFileName());

    public VhdAccessTests() => Directory.CreateDirectory(directory);

    public void Dispose() => Directory.Delete(directory, recursive: true);

    /// <summary>Creates an image with pattern 1 in sector 1.</summary>
    private string CreateImage(string extension)
    {
        var path = Path.Combine(directory, "image" + extension);
        using var stream = File.Create(path);
        using DiscUtils.VirtualDisk disk = extension == ".vhdx"
            ? DiscUtils.Vhdx.Disk.InitializeDynamic(stream, Ownership.None, Capacity)
            : DiscUtils.Vhd.Disk.InitializeDynamic(stream, Ownership.None, Capacity);
        WriteSector(disk, 1, 1);
        return path;
    }

    private static byte[] Pattern(byte value) => [.. Enumerable.Repeat(value, SectorSize)];

    private static void WriteSector(DiscUtils.VirtualDisk disk, int sector, byte value)
    {
        disk.Content.Position = sector * SectorSize;
        disk.Content.Write(Pattern(value), 0, SectorSize);
    }

    private static void WriteSector(DevioServiceBase service, int sector, byte value)
        => Assert.Equal(SectorSize, service.DevioProvider.Write(Pattern(value), 0, SectorSize, sector * SectorSize));

    private static byte[] ReadSector(IDevioProvider provider, long offset)
    {
        var data = new byte[SectorSize];
        Assert.Equal(SectorSize, provider.Read(data, 0, SectorSize, offset));
        return data;
    }

    private static byte[] ReadSector(DevioServiceBase service, int sector)
        => ReadSector(service.DevioProvider, sector * SectorSize);

    /// <summary>Reopens a closed image, so that this only sees what has been stored.</summary>
    private static byte[] ReadStored(string path, int sector)
    {
        using var disk = new DiscUtils.Vhd.Disk(path, FileAccess.Read);
        var data = new byte[SectorSize];
        disk.Content.Position = sector * SectorSize;
        Assert.Equal(SectorSize, disk.Content.Read(data, 0, SectorSize));
        return data;
    }

    private static bool Yes() => true;

    private static bool No() => false;

    private static bool Unexpected() => throw new InvalidOperationException("This does not apply to the image.");

    private static DevioServiceBase GetDiscUtilsService(string path, VirtualDiskAccess access, Func<bool> vhdAccessLoaded, bool fakeMbr = false)
        => GetService(path, access, ProviderType.DiscUtils, fakeMbr, vhdAccessLoaded, No);

    /// <summary>These are standalone images. <see cref="DifferencingImageUsesParentWithoutDriver"/> covers real .avhd contents.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".avhd")]
    [InlineData(".VHD")]
    [InlineData(".AvHd")]
    public void ReadOnlyUsesLibraryWithoutDriver(string extension)
    {
        var path = CreateImage(extension);
        var original = File.ReadAllBytes(path);

        using (var service = GetDiscUtilsService(path, VirtualDiskAccess.ReadOnly, No))
        {
            Assert.IsType<DevioDrvService>(service);
            Assert.Equal(Capacity, service.DevioProvider.Length);
            Assert.Equal(Pattern(1), ReadSector(service, 1));
            Assert.False(service.DevioProvider.CanWrite);
            Assert.ThrowsAny<Exception>(() => service.DevioProvider.Write(Pattern(2), 0, SectorSize, SectorSize));
        }

        Assert.Equal(original, File.ReadAllBytes(path));
    }

    [Theory]
    [InlineData(".vhd")]
    [InlineData(".avhd")]
    [InlineData(".VHD")]
    public void WriteOriginalUsesLibraryWithoutDriver(string extension)
    {
        var path = CreateImage(extension);

        using (var service = GetDiscUtilsService(path, VirtualDiskAccess.ReadWriteOriginal, No))
        {
            Assert.IsType<DevioDrvService>(service);
            Assert.Equal(Capacity, service.DevioProvider.Length);
            WriteSector(service, 2, 2);
        }

        Assert.Equal(Pattern(1), ReadStored(path, 1));
        Assert.Equal(Pattern(2), ReadStored(path, 2));
    }

    /// <summary>The driver has no overlay mode, so its state does not matter.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".avhd")]
    [InlineData(".VHD")]
    public void WriteOverlayAlwaysUsesLibrary(string extension)
    {
        var path = CreateImage(extension);
        var original = File.ReadAllBytes(path);

        using (var service = GetService(path, VirtualDiskAccess.ReadWriteOverlay, ProviderType.DiscUtils, FakeMBR: false, Unexpected, No))
        {
            Assert.IsType<DevioDrvService>(service);
            Assert.Equal(Capacity, service.DevioProvider.Length);
            WriteSector(service, 2, 2);
        }

        var differencing = Path.Combine(directory, "image_aimdiff" + extension);
        Assert.Equal(original, File.ReadAllBytes(path));
        Assert.Equal(Pattern(1), ReadStored(differencing, 1));
        Assert.Equal(Pattern(2), ReadStored(differencing, 2));
    }

    /// <summary>Write-overlay mode works in the same way on all systems, but leaves a warning on those with a known risk.</summary>
    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void WriteOverlayWarnsAboutDeadlockRisk(bool risk)
    {
        var path = CreateImage(".vhd");
        using var output = new StringWriter();
        using var listener = new TextWriterTraceListener(output);
        Trace.Listeners.Add(listener);

        try
        {
            using var service = GetService(path, VirtualDiskAccess.ReadWriteOverlay, ProviderType.DiscUtils, FakeMBR: false, Unexpected, () => risk);
            WriteSector(service, 2, 2);
        }
        finally
        {
            Trace.Listeners.Remove(listener);
        }

        // Tests that run at the same time can write to the same listener.
        Assert.Equal(risk, output.ToString().Contains($"Warning: Changes to '{path}'"));
        Assert.Equal(Pattern(2), ReadStored(Path.Combine(directory, "image_aimdiff.vhd"), 2));
    }

    /// <summary>
    /// The warning is about differencing images from DiscUtils. These providers do not support write-overlay mode, but
    /// they reject it after the place where the risk would be checked, and before any native library is needed.
    /// </summary>
    [Theory]
    [InlineData(ProviderType.MultiPartRaw)]
    [InlineData(ProviderType.LibAFF4)]
    public void WriteOverlayDoesNotCheckDeadlockRiskForOtherProviders(ProviderType provider)
    {
        var path = Path.Combine(directory, "image.001");
        var risk = false;

        Assert.ThrowsAny<Exception>(() => GetService(path, VirtualDiskAccess.ReadWriteOverlay, provider, FakeMBR: false, Unexpected, () => risk = true));

        Assert.False(risk);
    }

    [Theory]
    [InlineData(".vhd", VirtualDiskAccess.ReadOnly)]
    [InlineData(".vhd", VirtualDiskAccess.ReadWriteOriginal)]
    [InlineData(".avhd", VirtualDiskAccess.ReadOnly)]
    [InlineData(".VHD", VirtualDiskAccess.ReadWriteOriginal)]
    public void DriverIsSelectedWhenLoaded(string extension, VirtualDiskAccess access)
    {
        var path = CreateImage(extension);

        using var service = GetService(path, access, ProviderType.DiscUtils, FakeMBR: false, Yes, Unexpected);

        Assert.Equal($@"\\?\vhdaccess\??\{path}", service.ProxyObjectName);
        Assert.Equal(access == VirtualDiskAccess.ReadOnly, service.ProxyModeFlags.HasFlag(DeviceFlags.ReadOnly));
        Assert.Equal(access == VirtualDiskAccess.ReadWriteOriginal, Assert.IsType<DevioNoneService>(service).DiskAccess.HasFlag(FileAccess.Write));
    }

    /// <summary>A bad image, a missing parent or a driver that has stopped since the check must not select the library.</summary>
    [Theory]
    [InlineData(VirtualDiskAccess.ReadOnly)]
    [InlineData(VirtualDiskAccess.ReadWriteOriginal)]
    public void DriverErrorsDoNotSelectLibrary(VirtualDiskAccess access)
    {
        var path = Path.Combine(directory, "invalid.vhd");
        File.WriteAllText(path, "not an image");

        using var service = GetDiscUtilsService(path, access, Yes);

        Assert.IsType<DevioNoneService>(service);
    }

    [Theory]
    [InlineData(VirtualDiskAccess.ReadOnly)]
    [InlineData(VirtualDiskAccess.ReadWriteOriginal)]
    public void UnknownDriverStateDoesNotSelectLibrary(VirtualDiskAccess access)
    {
        var error = new IOException();

        Assert.Same(error, Assert.Throws<IOException>(() => GetDiscUtilsService(CreateImage(".vhd"), access, () => throw error)));
    }

    [Fact]
    public void WriteOriginalIsNotRedirectedWithDeadlockRisk()
    {
        var path = CreateImage(".vhd");
        var original = File.ReadAllBytes(path);

        var ex = Assert.Throws<NotSupportedException>(() => GetService(path, VirtualDiskAccess.ReadWriteOriginal, ProviderType.DiscUtils, FakeMBR: false, No, Yes));

        Assert.Contains("VhdAccess", ex.Message);
        Assert.Equal(original, File.ReadAllBytes(path));

        using var service = GetService(path, VirtualDiskAccess.ReadOnly, ProviderType.DiscUtils, FakeMBR: false, No, Yes);
        Assert.Equal(Pattern(1), ReadSector(service, 1));
    }

    /// <summary>The <see cref="FileAccess"/> overload selects the library explicitly, on all systems.</summary>
    [Theory]
    [InlineData(".vhd", FileAccess.Read)]
    [InlineData(".vhd", FileAccess.ReadWrite)]
    [InlineData(".avhd", FileAccess.ReadWrite)]
    [InlineData(".VHD", FileAccess.Read)]
    public void FileAccessSelectsLibrary(string extension, FileAccess access)
    {
        var path = CreateImage(extension);

        using (var service = GetService(path, access, ProviderType.DiscUtils))
        {
            Assert.IsType<DevioDrvService>(service);
            Assert.Equal(Capacity, service.DevioProvider.Length);
            Assert.Equal(Pattern(1), ReadSector(service, 1));
            Assert.Equal(access == FileAccess.ReadWrite, service.DevioProvider.CanWrite);

            if (service.DevioProvider.CanWrite)
            {
                WriteSector(service, 2, 2);
            }
        }

        Assert.Equal(Pattern((byte)(access == FileAccess.ReadWrite ? 2 : 0)), ReadStored(path, 2));
    }

    /// <summary>The file is never interpreted, so the driver state does not matter.</summary>
    [Theory]
    [InlineData(".vhd", false)]
    [InlineData(".vhd", true)]
    [InlineData(".avhd", false)]
    [InlineData(".AvHd", true)]
    [InlineData(".vhdx", false)]
    public void NoneGivesRawContainer(string extension, bool writable)
    {
        var path = CreateImage(extension);
        var container = File.ReadAllBytes(path);
        var fileAccess = writable ? FileAccess.ReadWrite : FileAccess.Read;
        var diskAccess = writable ? VirtualDiskAccess.ReadWriteOriginal : VirtualDiskAccess.ReadOnly;

        using var service = GetService(path, diskAccess, ProviderType.None, FakeMBR: false, Unexpected, Unexpected);
        using var fileService = GetService(path, fileAccess, ProviderType.None);

        foreach (var raw in new[] { service, fileService })
        {
            Assert.IsType<DevioNoneService>(raw);
            Assert.Equal(path, raw.ProxyObjectName);
            Assert.Equal(container.Length, raw.DevioProvider.Length);
            Assert.Equal(writable, !raw.ProxyModeFlags.HasFlag(DeviceFlags.ReadOnly));
        }

        using (var provider = GetProvider(path, diskAccess, ProviderType.None))
        {
            Assert.Equal(container.Take(SectorSize), ReadSector(provider, 0));
        }

        using (var provider = GetProvider(path, fileAccess, ProviderType.None))
        {
            Assert.Equal(container.Take(SectorSize), ReadSector(provider, 0));
        }
    }

    /// <summary>The prefix is added in user mode, so this cannot use the driver.</summary>
    [Fact]
    public void FakeMbrKeepsSelectedProvider()
    {
        var path = CreateImage(".vhd");
        var container = File.ReadAllBytes(path);

        using (var contents = GetDiscUtilsService(path, VirtualDiskAccess.ReadOnly, Unexpected, fakeMbr: true))
        {
            Assert.IsType<DevioDrvService>(contents);
            Assert.Equal(Pattern(1), ReadSector(contents.DevioProvider, DevioProviderWithFakeMBR.PrefixLength + SectorSize));
        }

        using var raw = GetService(path, VirtualDiskAccess.ReadOnly, ProviderType.None, FakeMBR: true, Unexpected, Unexpected);
        Assert.IsType<DevioDrvService>(raw);
        Assert.Equal(container.Skip(SectorSize).Take(SectorSize), ReadSector(raw.DevioProvider, DevioProviderWithFakeMBR.PrefixLength + SectorSize));
    }

    [Theory]
    [InlineData(VirtualDiskAccess.ReadOnly)]
    [InlineData(VirtualDiskAccess.ReadWriteOriginal)]
    public void OtherFormatsDoNotLookForDriver(VirtualDiskAccess access)
    {
        using var service = GetService(CreateImage(".vhdx"), access, ProviderType.DiscUtils, FakeMBR: false, Unexpected, Unexpected);

        Assert.IsType<DevioDrvService>(service);
        Assert.Equal(Capacity, service.DevioProvider.Length);
        Assert.Equal(Pattern(1), ReadSector(service, 1));
    }

    [Theory]
    [InlineData(VirtualDiskAccess.ReadOnly)]
    [InlineData(VirtualDiskAccess.ReadWriteOriginal)]
    public void DifferencingImageUsesParentWithoutDriver(VirtualDiskAccess access)
    {
        var parent = CreateImage(".vhd");
        var child = Path.Combine(directory, "child.avhd");

        using (var parentDisk = new DiscUtils.Vhd.Disk(parent, FileAccess.Read))
        using (var childDisk = parentDisk.CreateDifferencingDisk(child))
        {
            WriteSector(childDisk, 2, 2);
        }

        var original = File.ReadAllBytes(parent);

        using (var service = GetDiscUtilsService(child, access, No))
        {
            Assert.Equal(Capacity, service.DevioProvider.Length);
            Assert.Equal(Pattern(1), ReadSector(service, 1));
            Assert.Equal(Pattern(2), ReadSector(service, 2));

            if (access == VirtualDiskAccess.ReadWriteOriginal)
            {
                WriteSector(service, 1, 3);
                Assert.Equal(Pattern(3), ReadSector(service, 1));
            }
        }

        Assert.Equal(Pattern((byte)(access == VirtualDiskAccess.ReadWriteOriginal ? 3 : 1)), ReadStored(child, 1));
        Assert.Equal(original, File.ReadAllBytes(parent));
    }

    [Fact]
    public void RamDiskFromTemplateReportsMissingDriver()
    {
        var missing = Path.Combine(directory, "missing.vhd");

        if (IsVhdAccessLoaded())
        {
            Assert.ThrowsAny<IOException>(() => new RAMDiskService(missing));
        }
        else
        {
            Assert.Contains("VhdAccess", Assert.Throws<NotSupportedException>(() => new RAMDiskService(missing)).Message);
        }
    }
}
