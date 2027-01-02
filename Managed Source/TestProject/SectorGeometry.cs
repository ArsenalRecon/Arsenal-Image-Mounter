using Arsenal.ImageMounter.Devio.Client;
using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using Arsenal.ImageMounter.Devio.Server.Interaction;
using Arsenal.ImageMounter.Devio.Server.Services;
using Arsenal.ImageMounter.IO.Native;
using DiscUtils;
using DiscUtils.Raw;
using DiscUtils.Streams;
using System;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using Xunit;
using ProviderType = Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory.ProviderType;

namespace Arsenal.ImageMounter.Tests;

public static class SectorGeometry
{
    private const int Capacity = 64 << 20;
    private const int SectorSize = 4096;

    [Theory]
    [InlineData(Ownership.None)]
    [InlineData(Ownership.Dispose)]
    public static void VerifiedHandleGeometryFallback(Ownership ownership)
    {
        var path = Path.GetTempFileName();
        try
        {
            using (var file = File.Create(path))
            {
                file.SetLength(Capacity);
            }

            using var device = new IO.Devices.DiskDevice(path, FileAccess.Read);
            var handle = device.SafeFileHandle;
            Assert.Throws<IOException>(() => device.OpenPhysicalDiskAsDiscUtilsDisk(Ownership.None));
            using (var disk = device.OpenPhysicalDiskAsDiscUtilsDisk(ownership, allowDetection: true))
            {
                // A regular file lacks disk length IOCTLs. Exercise the same
                // stream geometry detection used by the native path factory.
                Assert.NotNull(disk.Geometry);
                Assert.False(handle.IsClosed);
            }

            Assert.Equal(ownership == Ownership.Dispose, handle.IsClosed);
        }
        finally
        {
            File.Delete(path);
        }
    }

    [Theory]
    [InlineData(".BIN", 2048)]
    [InlineData(".iso", 2048)]
    [InlineData(".nrg", 2048)]
    [InlineData(".dd", 512)]
    [InlineData(".raw", 512)]
    public static void RawDefaultsAndExplicitGeometry(string extension, int expected)
    {
        var path = Path.Combine(Path.GetTempPath(), Path.GetRandomFileName() + extension);
        try
        {
            using (var file = File.Create(path))
            {
                file.SetLength(Capacity);
            }

            using var provider = DevioServiceFactory.GetProvider(path, FileAccess.Read);
            using var service = new DevioNoneService(path, FileAccess.Read);
            Assert.Equal((uint)expected, provider.SectorSize);
            Assert.Equal(provider.SectorSize, service.SectorSize);

            var direct = DevioServiceFactory.GetDirectFileProvider(path, sectorSize: SectorSize);
            using var explicitService = new DevioNoneService(path, direct, FileAccess.Read);
            Assert.Equal((uint)SectorSize, explicitService.SectorSize);

            var geometry = new Geometry(64, 8, 32, SectorSize);
            using var disk = DevioServiceFactory.GetDiscUtilsVirtualDisk(path, FileAccess.Read, ProviderType.None, geometry);
            Assert.Equal(geometry, disk.Geometry);
            Assert.Equal(Capacity, disk.Capacity);
            Assert.False(disk.Content.CanWrite);
        }
        finally
        {
            File.Delete(path);
        }
    }

    [Fact]
    public static void MultipartRawUsesOneSectorSizeAcrossSegments()
    {
        var path = Path.Combine(Path.GetTempPath(), Path.GetRandomFileName());
        var first = path + ".001";
        var second = path + ".002";
        try
        {
            var bytes = new byte[SectorSize];
            File.WriteAllBytes(first, bytes);
            bytes[0] = 0xA5;
            File.WriteAllBytes(second, bytes);

            var type = DevioServiceFactory.GetProviderTypeFromFileName(first);
            Assert.Equal(ProviderType.MultiPartRaw, type);
            using var provider = DevioServiceFactory.GetProvider(first, FileAccess.Read, type, SectorSize);
            Assert.Equal((uint)SectorSize, provider.SectorSize);
            Assert.Equal(2 * SectorSize, provider.Length);
            Assert.Equal(2, provider.Read(bytes, 0, 2, SectorSize - 1));
            Assert.Equal(0, bytes[0]);
            Assert.Equal(0xA5, bytes[1]);
        }
        finally
        {
            File.Delete(first);
            File.Delete(second);
        }
    }

    [Theory]
    [InlineData(0)]
    [InlineData(256)]
    [InlineData(1536)]
    [InlineData(131072)]
    public static void InvalidOverrideFailsBeforeOpeningFile(int size)
        => Assert.Throws<ArgumentOutOfRangeException>(() =>
            DevioServiceFactory.GetProvider("missing.dd", FileAccess.Read, ProviderType.None, (uint)size));

    [Theory]
    [InlineData("dynamic", 512, 4096)]
    [InlineData("dynamic", 4096, 512)]
    [InlineData("fixed", 4096, 512)]
    public static void VhdxCreationPersistsGeometryAndOpenOverrideIsTemporary(string variant, int stored, int selected)
    {
        var path = Path.Combine(Path.GetTempPath(), Path.GetRandomFileName() + ".vhdx");
        try
        {
            Assert.Equal(0, ConsoleApp.Main("--create", $"--filename={path}", $"--disksize={Capacity}",
                $"--variant={variant}", $"--sectorsize={stored}"));

            using (var provider = DevioServiceFactory.GetProvider(path, FileAccess.Read, ProviderType.DiscUtils, (uint)selected))
            {
                Assert.Equal((uint)selected, provider.SectorSize);
                Assert.Equal(Capacity, provider.Length);
                Assert.False(provider.CanWrite);

                // The override changes the request size without rescaling offsets or rewriting the MBR or NTFS.
                var sector = new byte[selected];
                Assert.Equal(selected, provider.Read(sector, 0, selected, 0));
                var volumeOffset = (long)BitConverter.ToUInt32(sector, 0x1BE + 8) * stored;
                Assert.Equal(selected, provider.Read(sector, 0, selected, volumeOffset));
                Assert.Equal(stored, BitConverter.ToUInt16(sector, 11));
            }

            using var disk = DevioServiceFactory.GetDiscUtilsVirtualDisk(path, FileAccess.Read);
            Assert.Equal(stored, disk.SectorSize);
        }
        finally
        {
            File.Delete(path);
        }
    }

    [Theory]
    [InlineData(".vhdx", 2048, Capacity)]
    [InlineData(".vhdx", 4096, Capacity - 1)]
    [InlineData(".vhd", 4096, Capacity)]
    [InlineData(".vdi", 4096, Capacity)]
    [InlineData(".vmdk", 4096, Capacity)]
    [InlineData(".raw", 8192, Capacity)]
    public static void UnsupportedCreationGeometryDoesNotLeaveAFile(string extension, int size, int capacity)
    {
        var path = Path.Combine(Path.GetTempPath(), Path.GetRandomFileName() + extension);
        try
        {
            Assert.NotEqual(0, ConsoleApp.Main("--create", $"--filename={path}", $"--disksize={capacity}",
                $"--sectorsize={size}"));
            Assert.False(File.Exists(path));
        }
        finally
        {
            File.Delete(path);
        }
    }

    [Fact]
    public static void SectorOverridePreservesAff4ReadOnlyRestriction()
        => Assert.Throws<IOException>(() =>
            DevioServiceFactory.GetProvider("missing.aff4", FileAccess.ReadWrite, ProviderType.LibAFF4, SectorSize));

    [Fact]
    public static void DeviceOverridesAreRejectedBeforeOpening()
    {
        const string path = "/dev/nonexistent";
        Assert.Throws<ArgumentException>(() => DevioServiceFactory.GetDirectFileProvider(path, sectorSize: SectorSize));
        Assert.Throws<ArgumentException>(() => DevioServiceFactory.GetProvider(path, FileAccess.Read, ProviderType.None, SectorSize));
    }

    [Fact]
    public static void ProviderStreamRetainsSectorSizeThroughFakeMbr()
    {
        using var source = new SparseMemoryStream();
        source.SetLength(Capacity);
        using var provider = new DevioProviderFromStream(source, ownsStream: false) { CustomSectorSize = SectorSize };
        using var stream = new DevioDirectStream(provider, ownsProvider: false);
        using var wrapped = new DevioProviderFromStream(stream, ownsStream: false);
        Assert.Equal(provider.SectorSize, wrapped.SectorSize);

        using var partitioned = new DevioProviderWithFakeMBR(wrapped, source.Length);
        var mbr = new byte[512];
        Assert.Equal(mbr.Length, partitioned.Read(mbr, 0, mbr.Length, 0));
        Assert.Equal(DevioProviderWithFakeMBR.PrefixLength / SectorSize, BitConverter.ToInt32(mbr, 0x1BE + 8));
        Assert.Equal(Capacity / SectorSize, BitConverter.ToInt32(mbr, 0x1BE + 12));
    }

    [Fact]
    public static async Task MismatchedSectorSizeFailsBeforeWriting()
    {
        using var source = new SparseMemoryStream();
        source.SetLength(Capacity);
        using var disk = new Disk(source, Ownership.None, Geometry.FromCapacity(Capacity, SectorSize));
        var wrong = Geometry.FromCapacity(Capacity, 512);

        Assert.Throws<ArgumentException>(() => DiscUtilsInteraction.InitializeVirtualDisk(
            disk, wrong, PARTITION_STYLE.RAW, InitializeFileSystem.None, null));
        await Assert.ThrowsAsync<ArgumentException>(() => DiscUtilsInteraction.InitializeVirtualDiskAsync(
            disk, wrong, PARTITION_STYLE.RAW, InitializeFileSystem.None, null, default));

        Assert.Empty(source.Extents);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public static async Task FormatRawUsesLogicalSectorCount(bool useAsync)
    {
        using var source = new SparseMemoryStream();
        source.SetLength(Capacity);
        var geometry = Geometry.FromCapacity(Capacity, SectorSize);
        using var disk = new Disk(source, Ownership.None, geometry);
        if (useAsync)
        {
            await DiscUtilsInteraction.InitializeVirtualDiskAsync(
                disk, geometry, PARTITION_STYLE.RAW, InitializeFileSystem.FAT, null, default);
        }
        else
        {
            DiscUtilsInteraction.InitializeVirtualDisk(disk, geometry, PARTITION_STYLE.RAW, InitializeFileSystem.FAT, null);
        }

        source.Position = 0;
        var bpb = new byte[512];
        Assert.Equal(bpb.Length, source.Read(bpb, 0, bpb.Length));
        Assert.Equal(SectorSize, BitConverter.ToUInt16(bpb, 11));
        Assert.Equal(Capacity / SectorSize, BitConverter.ToUInt16(bpb, 19));
    }

    [Fact]
    public static async Task ShortAsyncReadsPreserveTheRestOfTheBootSector()
    {
        using var source = new ShortReadStream();
        source.SetLength(64 << 10);
        var tail = source.GetBuffer().AsMemory(512, SectorSize - 512);
        tail.Span.Fill(0x5A);
        var geometry = Geometry.FromCapacity(source.Length, SectorSize);
        using var disk = new Disk(source, Ownership.None, geometry);

        await DiscUtilsInteraction.InitializeVirtualDiskAsync(
            disk, geometry, PARTITION_STYLE.RAW, InitializeFileSystem.None, null, default);

        Assert.True(source.ReadPastFirst512Bytes);
        Assert.All(tail.ToArray(), value => Assert.Equal(0x5A, value));
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public static async Task InterruptedAsyncReadSkipsBootSectorWrite(bool cancel)
    {
        using var cts = new CancellationTokenSource();
        using var source = new ShortReadStream(stop: true, cancellation: cancel ? cts : null);
        source.SetLength(64 << 10);
        var geometry = Geometry.FromCapacity(source.Length, SectorSize);
        using var disk = new Disk(source, Ownership.None, geometry);

        Task Initialize() => DiscUtilsInteraction.InitializeVirtualDiskAsync(
            disk, geometry, PARTITION_STYLE.RAW, InitializeFileSystem.None, null, cts.Token);

        if (cancel)
        {
            await Assert.ThrowsAnyAsync<OperationCanceledException>(Initialize);
        }
        else
        {
            await Assert.ThrowsAsync<EndOfStreamException>(Initialize);
        }

        // The earlier MBR write is allowed. Only a completed VBR update adds this signature.
        Assert.Equal(0, source.GetBuffer()[510]);
        Assert.Equal(0, source.GetBuffer()[511]);
    }

    private sealed class ShortReadStream(bool stop = false, CancellationTokenSource? cancellation = null) : MemoryStream
    {
        public bool ReadPastFirst512Bytes { get; private set; }

        private int Limit(int count)
        {
            if (Position >= 512)
            {
                ReadPastFirst512Bytes = true;
                cancellation?.Cancel();
                if (stop)
                {
                    return 0;
                }
            }

            return Math.Min(count, 512);
        }

        public override Task<int> ReadAsync(byte[] buffer, int offset, int count, CancellationToken cancellationToken)
            => base.ReadAsync(buffer, offset, Limit(count), cancellationToken);

#if NETCOREAPP
        public override ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken cancellationToken = default)
            => base.ReadAsync(buffer[..Limit(buffer.Length)], cancellationToken);
#endif
    }
}
