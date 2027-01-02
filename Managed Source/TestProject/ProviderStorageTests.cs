//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using Arsenal.ImageMounter.Devio.Server.Interaction;
using Arsenal.ImageMounter.Devio.Server.SpecializedProviders;
using System;
using System.IO;
using System.Linq;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class ProviderStorageTests : IDisposable
{
    private readonly string directory = Directory.CreateDirectory(Path.Combine(Path.GetTempPath(), Guid.NewGuid().ToString("N"))).FullName;

    public void Dispose() => Directory.Delete(directory, recursive: true);

    private string Create(string name)
    {
        var path = Path.Combine(directory, name);
        File.WriteAllBytes(path, new byte[4096]);
        return path;
    }

    [Fact]
    public void ObservationsFollowBorrowedHandleAfterReplacementAndRename()
    {
        var path = Create("disk");
        using var probe = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete);
        var original = Assert.Single(ProviderStorage.FromStream(probe).Files);
        File.Move(path, path + ".old");
        using var stream = File.Open(Create("disk"), FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete);
        using var provider = new DevioProviderFromStream(stream, ownsStream: false);
        using var offset = new DevioProviderWithOffset(provider, 512);
        File.Move(path, path + ".new");
        var storage = ProviderStorage.FromProvider(offset);
        Assert.True(storage.Complete);
        var current = Assert.Single(storage.Files);
        Assert.NotEqual(original.FileId, current.FileId);
        Assert.Equal(original.Volume, current.Volume);
        Assert.NotEmpty(current.Extents);
        Assert.Equal(current.FileId, Assert.Single(ProviderStorage.FromHandle(stream.SafeFileHandle).Files).FileId);
        Assert.Equal(0, stream.ReadByte());
    }

    [Fact]
    public void MultipartExpansionRequiresAnUnresolvedClaimUntilFrozen()
    {
        var first = Create("part1");
        var last = Create("part2");
        Assert.Throws<IOException>(() => new MultiPartFileStream([first, last + ".absent"], FileAccess.Read));
        using var stream = new MultiPartFileStream([first], FileAccess.Read);
        var partial = ProviderStorage.FromStream(stream);
        Assert.False(partial.Complete);
        Assert.Single(partial.Files);
        stream.AddStream(File.OpenRead(last));
        stream.SealMembers();
        var frozen = ProviderStorage.FromStream(stream);
        Assert.True(frozen.Complete);
        Assert.Equal(2, frozen.Files.Select(f => f.FileId).Distinct().Count());
        using var extra = new MemoryStream(new byte[512]);
        Assert.Throws<InvalidOperationException>(() => stream.AddStream(extra));
    }

    [Fact]
    public void LegacyProviderCannotProveIndependence()
    {
        using var legacy = new DummyProvider(4096);
        using var provider = new DevioProviderFromStream(new MemoryStream(), ownsStream: true);
        var known = ProviderStorage.FromProvider(provider);
        Assert.True(known.Complete);
        Assert.Empty(known.Files);
        Assert.False(ProviderStorage.Combine([known, ProviderStorage.FromProvider(legacy)]).Complete);
        Assert.False(ProviderStorage.Combine([]).Complete);
    }

    [Fact]
    public void RedirectorEvidenceRequiresNonLoopbackOnlineProtocol()
    {
        var id = Guid.NewGuid();
        Assert.False(ProviderStorage.Remote(1, id, 0, 0).Complete);
        Assert.False(ProviderStorage.Remote(1, id, 0x20000, 1).Complete);
        Assert.False(ProviderStorage.Remote(1, id, 0x20000, 2).Complete);
        var mapped = ProviderStorage.Remote(1, id, 0x20000, 0);
        Assert.True(mapped.Complete);
        Assert.Null(Assert.Single(mapped.Files).Volume);
    }

    [Fact]
    public void DifferencingDiskIncludesTheActualParent()
    {
        foreach (var name in new[] { "one", "two" })
        {
            var parent = Path.Combine(directory, name + ".vhd");
            var child = Path.Combine(directory, name + "-child.vhd");
            using (var stream = File.Create(parent))
            {
                DiscUtils.Vhd.Disk.InitializeDynamic(stream, DiscUtils.Streams.Ownership.None, 16L << 20).Dispose();
            }

            using (var disk = new DiscUtils.Vhd.Disk(parent, FileAccess.Read))
            {
                disk.CreateDifferencingDisk(child).Dispose();
            }

            using var opened = DevioServiceFactory.GetDiscUtilsVirtualDisk(child, FileAccess.Read, DevioServiceFactory.ProviderType.DiscUtils);
            var result = ProviderStorage.FromDisk(opened);
            Assert.True(result.Complete);
            Assert.Equal(2, result.Files.Length);
            using var handle = File.OpenRead(parent);
            var id = Assert.Single(ProviderStorage.FromStream(handle).Files).FileId;
            Assert.Contains(result.Files, f => f.FileId == id);
        }
    }
}