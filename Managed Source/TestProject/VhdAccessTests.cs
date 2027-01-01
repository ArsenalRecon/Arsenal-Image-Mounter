//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.Services;
using DiscUtils.Streams;
using System;
using System.IO;
using System.Linq;
using Xunit;
using static Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory;

namespace Arsenal.ImageMounter.Tests;

/// <summary>VHD images where setup does not include the VhdAccess driver.</summary>
public sealed class VhdAccessTests : IDisposable
{
    private const long Capacity = 16L << 20;
    private const int SectorSize = 512;

    private readonly string directory = Path.Combine(Path.GetTempPath(), Path.GetRandomFileName());

    public VhdAccessTests() => Directory.CreateDirectory(directory);

    public void Dispose() => Directory.Delete(directory, recursive: true);

    private string CreateImage(string extension)
    {
        var path = Path.Combine(directory, "image" + extension);
        using var stream = File.Create(path);
        using DiscUtils.VirtualDisk disk = extension == ".vhdx"
            ? DiscUtils.Vhdx.Disk.InitializeDynamic(stream, Ownership.None, Capacity)
            : DiscUtils.Vhd.Disk.InitializeDynamic(stream, Ownership.None, Capacity);
        disk.Content.Position = SectorSize;
        disk.Content.Write(Pattern(1), 0, SectorSize);
        return path;
    }

    private static byte[] Pattern(byte value) => [.. Enumerable.Repeat(value, SectorSize)];

    private static byte[] ReadSector(DevioServiceBase service)
    {
        var data = new byte[SectorSize];
        Assert.Equal(SectorSize, service.DevioProvider.Read(data, 0, SectorSize, SectorSize));
        return data;
    }

    private static bool NotLoaded() => false;

    private static bool Unexpected() => throw new InvalidOperationException("The driver does not apply to this image.");

    [Theory]
    [InlineData(".vhd", VirtualDiskAccess.ReadOnly)]
    [InlineData(".vhd", VirtualDiskAccess.ReadWriteOriginal)]
    [InlineData(".vhd", VirtualDiskAccess.ReadWriteOverlay)]
    [InlineData(".avhd", VirtualDiskAccess.ReadOnly)]
    [InlineData(".VHD", VirtualDiskAccess.ReadOnly)]
    public void VhdUsesImageProviderWithoutDriver(string extension, VirtualDiskAccess access)
    {
        var path = CreateImage(extension);
        var original = File.ReadAllBytes(path);
        var writable = access != VirtualDiskAccess.ReadOnly;

        using (var service = GetService(path, access, ProviderType.DiscUtils, FakeMBR: false, NotLoaded))
        {
            Assert.IsType<DevioDrvService>(service);
            Assert.Equal(Capacity, service.DevioProvider.Length);
            Assert.Equal(Pattern(1), ReadSector(service));
            Assert.Equal(writable, service.DevioProvider.CanWrite);

            if (writable)
            {
                Assert.Equal(SectorSize, service.DevioProvider.Write(Pattern(2), 0, SectorSize, SectorSize));
                Assert.Equal(Pattern(2), ReadSector(service));
            }
        }

        Assert.Equal(access != VirtualDiskAccess.ReadWriteOriginal, original.SequenceEqual(File.ReadAllBytes(path)));
    }

    /// <summary>The None provider also opens VHD contents. It must never expose the container as a raw disk.</summary>
    [Theory]
    [InlineData(FileAccess.Read)]
    [InlineData(FileAccess.ReadWrite)]
    public void DirectVhdUsesImageProviderWithoutDriver(FileAccess access)
    {
        using var service = GetService(CreateImage(".vhd"), access, ProviderType.None, NotLoaded);

        Assert.IsType<DevioDrvService>(service);
        Assert.Equal(Capacity, service.DevioProvider.Length);
        Assert.Equal(access == FileAccess.ReadWrite, service.DevioProvider.CanWrite);
        Assert.Equal(Pattern(1), ReadSector(service));
    }

    /// <summary>The driver opens the image when the disk is mounted, so this does not need it to be installed.</summary>
    [Fact]
    public void VhdUsesDriverWhenLoaded()
    {
        var path = CreateImage(".vhd");

        using var service = GetService(path, VirtualDiskAccess.ReadWriteOriginal, ProviderType.DiscUtils, FakeMBR: false, () => true);
        using var direct = GetService(path, FileAccess.Read, ProviderType.None, () => true);

        Assert.IsType<DevioNoneService>(service);
        Assert.IsType<DevioNoneService>(direct);
        Assert.Equal($@"\\?\vhdaccess\??\{path}", service.ProxyObjectName);
        Assert.Equal($@"\\?\vhdaccess\??\{path}", direct.ProxyObjectName);
    }

    [Fact]
    public void OtherRoutesDoNotLookForDriver()
    {
        var raw = Path.Combine(directory, "image.raw");
        File.WriteAllBytes(raw, new byte[1 << 20]);

        using (var service = GetService(CreateImage(".vhdx"), VirtualDiskAccess.ReadOnly, ProviderType.DiscUtils, FakeMBR: false, Unexpected))
        {
            Assert.IsType<DevioDrvService>(service);
        }

        using (var service = GetService(raw, FileAccess.Read, ProviderType.None, Unexpected))
        {
            Assert.IsType<DevioNoneService>(service);
        }

        using (var service = GetService(CreateImage(".vhd"), FileAccess.Read, ProviderType.DiscUtils, Unexpected))
        {
            Assert.IsType<DevioDrvService>(service);
        }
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
