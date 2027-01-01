//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using DiscUtils.Streams;
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Xunit;
using static Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory;

namespace Arsenal.ImageMounter.Tests;

/// <summary>The events are static, so no other tests can run at the same time as tests that subscribe to them.</summary>
[CollectionDefinition(Name, DisableParallelization = true)]
public sealed class DifferencingImageCollection
{
    public const string Name = "Differencing image events";
}

/// <summary>Existing and new differencing images in <see cref="VirtualDiskAccess.ReadWriteOverlay"/> mode.</summary>
[Collection(DifferencingImageCollection.Name)]
public sealed class DifferencingImageTests : IDisposable
{
    private const long Capacity = 16L << 20;
    private const int SectorSize = 512;

    private readonly string directory = Path.Combine(Path.GetTempPath(), Path.GetRandomFileName());
    private readonly string image;
    private readonly string differencing;
    private readonly byte[] original;
    private readonly List<string?> requests = [];
    private EventHandler<PathRequestEventArgs>? request;
    private EventHandler<PathExceptionEventArgs>? creationError;

    public DifferencingImageTests()
    {
        Directory.CreateDirectory(directory);
        image = CreateImage("image.vhd");
        differencing = Path.Combine(directory, "image_aimdiff.vhd");
        original = File.ReadAllBytes(image);
    }

    public void Dispose()
    {
        UseExistingDifferencingDiskUserRequest -= request;
        DifferencingDiskCreationError -= creationError;
        Directory.Delete(directory, recursive: true);
    }

    private void OnExisting(Action<PathRequestEventArgs> action)
        => UseExistingDifferencingDiskUserRequest += request = (_, e) =>
        {
            requests.Add(e.Path);
            action(e);
        };

    private void OnCreationError(Action<PathExceptionEventArgs> action)
        => DifferencingDiskCreationError += creationError = (_, e) => action(e);

    /// <summary>Creates an image with pattern 1 in sector 1.</summary>
    private string CreateImage(string name)
    {
        var path = Path.Combine(directory, name);
        using var stream = File.Create(path);
        using DiscUtils.VirtualDisk disk = Path.GetExtension(name) switch
        {
            ".vhd" => DiscUtils.Vhd.Disk.InitializeDynamic(stream, Ownership.None, Capacity),
            ".vhdx" => DiscUtils.Vhdx.Disk.InitializeDynamic(stream, Ownership.None, Capacity),
            _ => DiscUtils.Vdi.Disk.InitializeDynamic(stream, Ownership.None, Capacity),
        };
        disk.Content.Position = SectorSize;
        disk.Content.Write(Pattern(1), 0, SectorSize);
        return path;
    }

    private static byte[] Pattern(byte value) => [.. Enumerable.Repeat(value, SectorSize)];

    private static void Write(string path, int sector, byte value)
    {
        using var provider = GetProviderDiscUtils(path, VirtualDiskAccess.ReadWriteOverlay);
        Assert.Equal(SectorSize, provider.Write(Pattern(value), 0, SectorSize, sector * SectorSize));
    }

    /// <summary>Reopens a closed image, so that this only sees what has been stored.</summary>
    private static byte[] ReadSector(string path, int sector)
    {
        using var disk = DiscUtils.VirtualDisk.OpenDisk(path, FileAccess.Read)
            ?? throw new InvalidDataException(path);
        var data = new byte[SectorSize];
        disk.Content.Position = sector * SectorSize;
        Assert.Equal(SectorSize, disk.Content.Read(data, 0, SectorSize));
        return data;
    }

    private void AssertOriginalUnchanged() => Assert.Equal(original, File.ReadAllBytes(image));

    private byte[] CreateExisting()
    {
        Write(image, sector: 2, value: 2);
        return File.ReadAllBytes(differencing);
    }

    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    public void NewImageStoresChanges(string extension)
    {
        var path = CreateImage("new" + extension);
        var bytes = File.ReadAllBytes(path);
        OnExisting(_ => { });

        Write(path, sector: 2, value: 2);

        var created = Path.Combine(directory, "new_aimdiff" + extension);
        Assert.Equal(Pattern(1), ReadSector(created, 1));
        Assert.Equal(Pattern(2), ReadSector(created, 2));
        Assert.Equal(bytes, File.ReadAllBytes(path));
        Assert.Empty(requests);
    }

    [Fact]
    public void ExistingImageIsKeptWithoutHandler()
    {
        var existing = CreateExisting();

        var ex = Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(image, VirtualDiskAccess.ReadWriteOverlay));

        Assert.Contains(differencing, Assert.IsType<IOException>(ex.InnerException).Message);
        Assert.Equal(existing, File.ReadAllBytes(differencing));
        AssertOriginalUnchanged();
    }

    [Fact]
    public void UnrelatedFileIsKeptWithoutHandler()
    {
        File.WriteAllText(differencing, "sentinel");

        Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(image, VirtualDiskAccess.ReadWriteOverlay));

        Assert.Equal("sentinel", File.ReadAllText(differencing));
    }

    [Fact]
    public void HandlerCanReuseExistingImage()
    {
        CreateExisting();
        OnExisting(e => e.Response = true);

        Write(image, sector: 3, value: 3);

        Assert.Equal([differencing], requests);
        Assert.Equal(Pattern(1), ReadSector(differencing, 1));
        Assert.Equal(Pattern(2), ReadSector(differencing, 2));
        Assert.Equal(Pattern(3), ReadSector(differencing, 3));
        AssertOriginalUnchanged();
    }

    [Fact]
    public void HandlerCanReplaceExistingImage()
    {
        CreateExisting();
        OnExisting(e => e.Response = false);

        Write(image, sector: 3, value: 3);

        Assert.Equal([differencing], requests);
        Assert.Equal(Pattern(0), ReadSector(differencing, 2));
        Assert.Equal(Pattern(3), ReadSector(differencing, 3));
        AssertOriginalUnchanged();
    }

    [Fact]
    public void HandlerCanSelectNewPath()
    {
        var existing = CreateExisting();
        var other = Path.Combine(directory, "other.vhd");
        OnExisting(e => e.Path = other);

        Write(image, sector: 3, value: 3);

        Assert.Equal([differencing], requests);
        Assert.Equal(existing, File.ReadAllBytes(differencing));
        Assert.Equal(Pattern(3), ReadSector(other, 3));
    }

    /// <summary>A decision about one file must not delete another.</summary>
    [Fact]
    public void HandlerIsAskedAboutEachExistingPath()
    {
        var existing = CreateExisting();
        var other = Path.Combine(directory, "other.vhd");
        File.Copy(differencing, other);
        OnExisting(e =>
        {
            if (e.Path == other)
            {
                throw new OperationCanceledException();
            }

            e.Path = other;
        });

        Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(image, VirtualDiskAccess.ReadWriteOverlay));

        Assert.Equal([differencing, other], requests);
        Assert.Equal(existing, File.ReadAllBytes(differencing));
        Assert.Equal(existing, File.ReadAllBytes(other));
    }

    [Fact]
    public void HandlerCanCancel()
    {
        var existing = CreateExisting();
        var errors = 0;
        OnExisting(_ => throw new OperationCanceledException());
        OnCreationError(_ => errors++);

        var ex = Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(image, VirtualDiskAccess.ReadWriteOverlay));

        Assert.IsType<OperationCanceledException>(ex.InnerException);
        Assert.Equal(0, errors);
        Assert.Equal(existing, File.ReadAllBytes(differencing));
        AssertOriginalUnchanged();

        // Nothing holds the image after a failure.
        File.Move(image, image + ".moved");
    }

    /// <summary>VDI images have no differencing format. The failed attempt must not leave a file that blocks the next one.</summary>
    [Fact]
    public void FailedCreationLeavesNoFile()
    {
        var path = CreateImage("image.vdi");
        var bytes = File.ReadAllBytes(path);

        Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(path, VirtualDiskAccess.ReadWriteOverlay));

        Assert.False(File.Exists(Path.Combine(directory, "image_aimdiff.vdi")));
        Assert.Equal(bytes, File.ReadAllBytes(path));
    }

    /// <summary>The creation error event lets an application select another file without deleting anything.</summary>
    [Fact]
    public void CreationErrorHandlerCanSelectNewPath()
    {
        var existing = CreateExisting();
        var other = Path.Combine(directory, "other.vhd");
        Exception? error = null;
        OnCreationError(e =>
        {
            error = e.Exception;
            e.Handled = e.Path != other;
            e.Path = other;
        });

        Write(image, sector: 3, value: 3);

        Assert.IsType<IOException>(error);
        Assert.Equal(existing, File.ReadAllBytes(differencing));
        Assert.Equal(Pattern(3), ReadSector(other, 3));
    }

    /// <summary>A file that cannot be reused is kept, and the application can still select another one.</summary>
    [Fact]
    public void UnusableExistingImageIsKept()
    {
        File.WriteAllText(differencing, "sentinel");
        var other = Path.Combine(directory, "other.vhd");
        OnExisting(e => e.Response = true);
        OnCreationError(e =>
        {
            e.Handled = e.Path != other;
            e.Path = other;
        });

        Write(image, sector: 3, value: 3);

        Assert.Equal("sentinel", File.ReadAllText(differencing));
        Assert.Equal(Pattern(1), ReadSector(other, 1));
        Assert.Equal(Pattern(3), ReadSector(other, 3));
    }
}
