//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using DiscUtils.Setup;
using DiscUtils.Streams;
using DiscUtils.Vmdk;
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
    private EventHandler<FileOpenEventArgs>? opening;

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
        SetupHelper.OpeningFile -= opening;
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

    /// <summary>Simulates another program that does something just before DiscUtils opens or creates a file.</summary>
    private void BeforeOpen(string name, Action action)
        => SetupHelper.OpeningFile += opening = (_, e) =>
        {
            if (e.FileName == name)
            {
                action();
            }
        };

    /// <summary>Creates an image with a pattern in sector 1.</summary>
    private string CreateImage(string name, byte value = 1, DiskCreateType vmdkType = DiskCreateType.MonolithicSparse)
    {
        var path = Path.Combine(directory, name);

        if (Path.GetExtension(name) == ".vmdk")
        {
            using var vmdk = DiscUtils.Vmdk.Disk.Initialize(path, Capacity, vmdkType);
            vmdk.Content.Position = SectorSize;
            vmdk.Content.Write(Pattern(value), 0, SectorSize);
            return path;
        }

        using var stream = File.Create(path);
        using DiscUtils.VirtualDisk disk = Path.GetExtension(name) switch
        {
            ".vhd" => DiscUtils.Vhd.Disk.InitializeDynamic(stream, Ownership.None, Capacity),
            ".vhdx" => DiscUtils.Vhdx.Disk.InitializeDynamic(stream, Ownership.None, Capacity),
            _ => DiscUtils.Vdi.Disk.InitializeDynamic(stream, Ownership.None, Capacity),
        };
        disk.Content.Position = SectorSize;
        disk.Content.Write(Pattern(value), 0, SectorSize);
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

    private static string GetDifferencingPath(string path)
        => Path.Combine(Path.GetDirectoryName(path)!, $"{Path.GetFileNameWithoutExtension(path)}_aimdiff{Path.GetExtension(path)}");

    /// <summary>Creates a differencing image for the first image, and places it where the second one looks for it.</summary>
    private static void CreateMisplaced(string actualParent, string requested)
    {
        Write(actualParent, sector: 2, value: 2);
        File.Move(GetDifferencingPath(actualParent), GetDifferencingPath(requested));
    }

    /// <summary>
    /// Verifies that the existing differencing image is not accepted, and that no file in the directory is
    /// changed, added or still open afterwards.
    /// </summary>
    private Exception AssertNotReused(string path)
    {
        var before = Directory.GetFiles(directory).ToDictionary(file => file, File.ReadAllBytes);
        OnExisting(e => e.Response = true);

        var ex = Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(path, VirtualDiskAccess.ReadWriteOverlay));

        Assert.Equal([GetDifferencingPath(path)], requests);

        foreach (var file in before.Keys)
        {
            new FileStream(file, FileMode.Open, FileAccess.ReadWrite, FileShare.None).Dispose();
        }

        Assert.Equal(before, Directory.GetFiles(directory).ToDictionary(file => file, File.ReadAllBytes));
        return ex.InnerException!;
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
    [InlineData(".vmdk")]
    [InlineData(".vmdk", DiskCreateType.Vmfs)]
    public void NewImageStoresChanges(string extension, DiskCreateType vmdkType = DiskCreateType.MonolithicSparse)
    {
        var path = CreateImage("new" + extension, vmdkType: vmdkType);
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

    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    [InlineData(".vmdk", DiskCreateType.Vmfs)]
    public void HandlerCanReuseExistingImage(string extension, DiskCreateType vmdkType = DiskCreateType.MonolithicSparse)
    {
        var path = CreateImage("reused" + extension, vmdkType: vmdkType);
        var bytes = File.ReadAllBytes(path);
        var existing = GetDifferencingPath(path);
        Write(path, sector: 2, value: 2);
        OnExisting(e => e.Response = true);

        Write(path, sector: 3, value: 3);

        Assert.Equal([existing], requests);
        Assert.Equal(Pattern(1), ReadSector(existing, 1));
        Assert.Equal(Pattern(2), ReadSector(existing, 2));
        Assert.Equal(Pattern(3), ReadSector(existing, 3));
        Assert.Equal(bytes, File.ReadAllBytes(path));
    }

    /// <summary>The stored location of the parent does not need to be written in the same way as the requested one.</summary>
    [Fact]
    public void HandlerCanReuseExistingImageThroughAnotherPath()
    {
        CreateExisting();
        OnExisting(e => e.Response = true);

        Write(Path.Combine(directory, "IMAGE.VHD"), sector: 3, value: 3);

        Assert.Single(requests);
        Assert.Equal(Pattern(2), ReadSector(differencing, 2));
        Assert.Equal(Pattern(3), ReadSector(differencing, 3));
    }

    /// <summary>The requested image can be a differencing image itself.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void HandlerCanReuseNestedImage(string extension)
    {
        var path = CreateImage("base" + extension);
        var middle = GetDifferencingPath(path);
        var top = GetDifferencingPath(middle);
        Write(path, sector: 2, value: 2);
        Write(middle, sector: 3, value: 3);
        var bytes = File.ReadAllBytes(path);
        var middleBytes = File.ReadAllBytes(middle);
        OnExisting(e => e.Response = true);

        Write(middle, sector: 4, value: 4);

        Assert.Equal([top], requests);

        for (var sector = 1; sector <= 4; sector++)
        {
            Assert.Equal(Pattern((byte)sector), ReadSector(top, sector));
        }

        Assert.Equal(bytes, File.ReadAllBytes(path));
        Assert.Equal(middleBytes, File.ReadAllBytes(middle));
    }

    /// <summary>The immediate parent needs to match, and not only the base image.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void SiblingOfNestedImageIsNotReused(string extension)
    {
        var path = CreateImage("base" + extension);
        var middle = GetDifferencingPath(path);
        Write(path, sector: 2, value: 2);
        File.Move(middle, middle + ".saved");
        Write(path, sector: 2, value: 3);
        File.Move(middle, GetDifferencingPath(middle));
        File.Move(middle + ".saved", middle);

        Assert.IsType<InvalidDataException>(AssertNotReused(middle));
    }

    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void DifferencingImageForAnotherParentIsNotReused(string extension)
    {
        var requested = CreateImage("requested" + extension);
        CreateMisplaced(CreateImage("other" + extension, value: 5), requested);

        Assert.IsType<InvalidDataException>(AssertNotReused(requested));
    }

    /// <summary>A copy of an image has the same identifier, but it can have been changed after that.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void DifferencingImageForCopyOfParentIsNotReused(string extension)
    {
        var requested = CreateImage("requested" + extension);
        var copy = Path.Combine(directory, "copy" + extension);
        File.Copy(requested, copy);

        using (var disk = DiscUtils.VirtualDisk.OpenDisk(copy, FileAccess.ReadWrite)!)
        {
            disk.Content.Position = SectorSize;
            disk.Content.Write(Pattern(5), 0, SectorSize);
        }

        CreateMisplaced(copy, requested);

        Assert.IsType<InvalidDataException>(AssertNotReused(requested));
    }

    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    [InlineData(".vdi")]
    public void StandaloneImageIsNotReused(string extension)
    {
        var requested = CreateImage("requested" + extension);
        CreateImage("requested_aimdiff" + extension, value: 5);

        Assert.IsType<InvalidDataException>(AssertNotReused(requested));
    }

    /// <summary>The path still leads to the requested image, but it is not the same image anymore.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void DifferencingImageForReplacedParentIsNotReused(string extension)
    {
        var requested = CreateImage("requested" + extension);
        Write(requested, sector: 2, value: 2);
        File.Delete(requested);
        CreateImage("requested" + extension, value: 5);

        AssertNotReused(requested);
    }

    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void DifferencingImageWithoutParentIsNotReused(string extension)
    {
        var requested = CreateImage("requested" + extension);
        var other = CreateImage("other" + extension);
        CreateMisplaced(other, requested);
        File.Delete(other);

        Assert.IsType<IOException>(AssertNotReused(requested));
    }

    /// <summary>An application can select another file when the existing one belongs to another image.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void CreationErrorHandlerCanSelectNewPathForRejectedImage(string extension)
    {
        var requested = CreateImage("requested" + extension);
        var actualParent = CreateImage("other" + extension, value: 5);
        CreateMisplaced(actualParent, requested);
        var rejected = GetDifferencingPath(requested);
        var bytes = new[] { requested, actualParent, rejected }.ToDictionary(file => file, File.ReadAllBytes);
        var selected = Path.Combine(directory, "selected" + extension);
        Exception? error = null;
        OnExisting(e => e.Response = true);
        OnCreationError(e =>
        {
            error = e.Exception;
            e.Handled = e.Path != selected;
            e.Path = selected;
        });

        Write(requested, sector: 3, value: 3);

        Assert.IsType<InvalidDataException>(error);
        Assert.Equal(Pattern(1), ReadSector(selected, 1));
        Assert.Equal(Pattern(0), ReadSector(selected, 2));
        Assert.Equal(Pattern(3), ReadSector(selected, 3));
        Assert.All(bytes, file => Assert.Equal(file.Value, File.ReadAllBytes(file.Key)));
    }

    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    [InlineData(".vmdk", DiskCreateType.Vmfs)]
    public void HandlerCanReplaceExistingImage(string extension, DiskCreateType vmdkType = DiskCreateType.MonolithicSparse)
    {
        var path = CreateImage("replaced" + extension, vmdkType: vmdkType);
        var bytes = File.ReadAllBytes(path);
        var existing = GetDifferencingPath(path);
        Write(path, sector: 2, value: 2);
        OnExisting(e => e.Response = false);

        Write(path, sector: 3, value: 3);

        Assert.Equal([existing], requests);
        Assert.Equal(Pattern(1), ReadSector(existing, 1));
        Assert.Equal(Pattern(0), ReadSector(existing, 2));
        Assert.Equal(Pattern(3), ReadSector(existing, 3));
        Assert.Equal(bytes, File.ReadAllBytes(path));
    }

    /// <summary>A handler that returns without a decision does not authorize that the file is deleted.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void ExistingImageIsKeptWithoutDecision(string extension)
    {
        var path = CreateImage("undecided" + extension);
        var existing = GetDifferencingPath(path);
        Write(path, sector: 2, value: 2);
        var bytes = File.ReadAllBytes(existing);
        OnExisting(e => Assert.False(e.Response));

        var ex = Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(path, VirtualDiskAccess.ReadWriteOverlay));

        Assert.Contains(existing, Assert.IsType<IOException>(ex.InnerException).Message);
        Assert.Equal([existing], requests);
        Assert.Equal(bytes, File.ReadAllBytes(existing));
        Assert.Equal(Pattern(2), ReadSector(existing, 2));
        Assert.Equal(Pattern(1), ReadSector(path, 1));
    }

    /// <summary>A missing decision is an error that an application can handle by selecting another path.</summary>
    [Fact]
    public void CreationErrorHandlerCanSelectNewPathWithoutDecision()
    {
        var existing = CreateExisting();
        var other = Path.Combine(directory, "other.vhd");
        OnExisting(_ => { });
        OnCreationError(e =>
        {
            e.Handled = e.Path != other;
            e.Path = other;
        });

        Write(image, sector: 3, value: 3);

        Assert.Equal([differencing], requests);
        Assert.Equal(existing, File.ReadAllBytes(differencing));
        Assert.Equal(Pattern(3), ReadSector(other, 3));
    }

    /// <summary>A handler without a decision does not change one that another handler has made.</summary>
    [Theory]
    [InlineData(true, true)]
    [InlineData(true, false)]
    [InlineData(false, true)]
    [InlineData(false, false)]
    public void HandlerWithoutDecisionKeepsOtherDecision(bool response, bool decidesFirst)
    {
        CreateExisting();
        EventHandler<PathRequestEventArgs> undecided = (_, _) => { };

        try
        {
            if (!decidesFirst)
            {
                UseExistingDifferencingDiskUserRequest += undecided;
            }

            OnExisting(e => e.Response = response);

            if (decidesFirst)
            {
                UseExistingDifferencingDiskUserRequest += undecided;
            }

            Write(image, sector: 3, value: 3);
        }
        finally
        {
            UseExistingDifferencingDiskUserRequest -= undecided;
        }

        Assert.Equal(Pattern((byte)(response ? 2 : 0)), ReadSector(differencing, 2));
        Assert.Equal(Pattern(3), ReadSector(differencing, 3));
    }

    /// <summary>
    /// A handler that selects the original image can neither reuse nor replace it. DiscUtils does not keep
    /// the descriptor open when a VMDK image has separate data files.
    /// </summary>
    [Theory]
    [InlineData(".vhd", false)]
    [InlineData(".vhdx", false)]
    [InlineData(".vmdk", false)]
    [InlineData(".vmdk", false, DiskCreateType.Vmfs)]
    [InlineData(".vhd", true)]
    [InlineData(".vhdx", true)]
    [InlineData(".vmdk", true)]
    [InlineData(".vmdk", true, DiskCreateType.Vmfs)]
    public void HandlerCannotSelectOriginalImage(string extension, bool response, DiskCreateType vmdkType = DiskCreateType.MonolithicSparse)
    {
        var path = CreateImage("original" + extension, vmdkType: vmdkType);
        Write(path, sector: 2, value: 2);
        var bytes = File.ReadAllBytes(path);
        OnExisting(e =>
        {
            e.Path = path;
            e.Response = response;
        });

        Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(path, VirtualDiskAccess.ReadWriteOverlay));

        Assert.Equal(bytes, File.ReadAllBytes(path));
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

    /// <summary>A decision to replace one file must not delete another.</summary>
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void HandlerIsAskedAboutEachExistingPath(bool cancel)
    {
        var existing = CreateExisting();
        var other = Path.Combine(directory, "other.vhd");
        File.Copy(differencing, other);
        OnExisting(e =>
        {
            if (e.Path != other)
            {
                e.Path = other;
                e.Response = false;
            }
            else if (cancel)
            {
                throw new OperationCanceledException();
            }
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

    [Fact]
    public void CreationErrorHandlerCanCancel()
    {
        var existing = CreateExisting();
        OnCreationError(_ => throw new OperationCanceledException());

        var ex = Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(image, VirtualDiskAccess.ReadWriteOverlay));

        Assert.IsType<OperationCanceledException>(ex.InnerException);
        Assert.Equal(existing, File.ReadAllBytes(differencing));
        AssertOriginalUnchanged();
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

    /// <summary>Another program can create the file after it has been verified that it does not exist.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void FileCreatedByOthersIsKept(string extension)
    {
        var path = CreateImage("raced" + extension);
        var created = GetDifferencingPath(path);
        BeforeOpen(Path.GetFileName(created), () => File.WriteAllText(created, "sentinel"));

        Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(path, VirtualDiskAccess.ReadWriteOverlay));

        Assert.Equal("sentinel", File.ReadAllText(created));
    }

    /// <summary>An existing data file must neither be truncated nor deleted when the descriptor is missing.</summary>
    [Fact]
    public void ExistingDataFileIsKept()
    {
        var path = CreateImage("esx.vmdk", vmdkType: DiskCreateType.Vmfs);
        var data = Path.Combine(directory, "esx_aimdiff-delta.vmdk");
        File.WriteAllText(data, "sentinel");

        var ex = Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(path, VirtualDiskAccess.ReadWriteOverlay));

        Assert.Contains(data, Assert.IsType<IOException>(ex.InnerException).Message);
        Assert.Equal("sentinel", File.ReadAllText(data));
        Assert.False(File.Exists(GetDifferencingPath(path)));
    }

    /// <summary>A decision to replace an image does not include a file that it does not use.</summary>
    [Fact]
    public void UnusedDataFileIsKeptWhenImageIsReplaced()
    {
        var path = CreateImage("single.vmdk");
        var data = Path.Combine(directory, "single_aimdiff-delta.vmdk");
        Write(path, sector: 2, value: 2);
        File.WriteAllText(data, "sentinel");
        OnExisting(e => e.Response = false);

        Write(path, sector: 3, value: 3);

        Assert.Equal(Pattern(0), ReadSector(GetDifferencingPath(path), 2));
        Assert.Equal("sentinel", File.ReadAllText(data));
    }

    /// <summary>
    /// A failure after the first of two files has been created. Only that file is deleted, and the original error
    /// is reported also when that is not possible.
    /// </summary>
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void FailedCreationOnlyDeletesOwnFiles(bool locked)
    {
        var path = CreateImage("esx.vmdk", vmdkType: DiskCreateType.Vmfs);
        var descriptor = GetDifferencingPath(path);
        var data = Path.Combine(directory, "esx_aimdiff-delta.vmdk");
        FileStream? reader = null;
        BeforeOpen(Path.GetFileName(descriptor), () =>
        {
            File.WriteAllText(descriptor, "sentinel");
            reader = locked ? new FileStream(data, FileMode.Open, FileAccess.Read, FileShare.Read) : null;
        });

        var ex = Assert.ThrowsAny<Exception>(() => GetProviderDiscUtils(path, VirtualDiskAccess.ReadWriteOverlay));
        reader?.Dispose();

        Assert.Contains(descriptor, Assert.IsType<IOException>(ex.InnerException).Message);
        Assert.Equal("sentinel", File.ReadAllText(descriptor));
        Assert.Equal(locked, File.Exists(data));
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

    /// <summary>The rejected image is closed when the event is raised, so that the application can move it.</summary>
    [Theory]
    [InlineData(".vhd")]
    [InlineData(".vhdx")]
    [InlineData(".vmdk")]
    public void CreationErrorHandlerCanMoveRejectedImage(string extension)
    {
        var requested = CreateImage("requested" + extension);
        CreateMisplaced(CreateImage("other" + extension, value: 5), requested);
        var rejected = GetDifferencingPath(requested);
        var moved = rejected + ".moved";
        var bytes = File.ReadAllBytes(rejected);
        OnExisting(e => e.Response = true);
        OnCreationError(e =>
        {
            File.Move(e.Path!, moved);
            e.Handled = true;
        });

        Write(requested, sector: 3, value: 3);

        Assert.Equal(bytes, File.ReadAllBytes(moved));
        Assert.Equal(Pattern(1), ReadSector(rejected, 1));
        Assert.Equal(Pattern(3), ReadSector(rejected, 3));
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
