//  
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
// 
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/
// 

using Arsenal.ImageMounter.Devio.Server.Interaction;
using Arsenal.ImageMounter.Extensions;
using Arsenal.ImageMounter.IO.Devices;
using Arsenal.ImageMounter.IO.Native;
using DiscUtils;
using DiscUtils.Core.WindowsSecurity.AccessControl;
using DiscUtils.Partitions;
using DiscUtils.Streams;
using DiscUtils.Streams.Compatibility;
using System;
using System.Buffers;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;

#pragma warning disable IDE0079 // Remove unnecessary suppression
// #pragma warning disable IDE0057 // Use range operator
#pragma warning disable CS9191 // The 'ref' modifier for an argument corresponding to 'in' parameter is equivalent to 'in'. Consider using 'in' instead.

namespace Arsenal.ImageMounter;

public enum InitializeFileSystem
{
    None,
    NTFS,
    FAT
}

public static class DiscUtilsInteraction
{
    public static int PartitionOffsetMBR { get; set; } = 65536;

    public static int PartitionOffsetGPT { get; set; } = 1 << 20;

    public static bool DiscUtilsInitialized { get; } = DevioServiceFactory.DiscUtilsInitialized;

    // Older DiscUtils versions report 512 through Raw.Disk.SectorSize even with explicit geometry.
    private static int GetFormatSectorSize(VirtualDisk disk, Geometry geometry)
    {
        var sectorSize = disk is DiscUtils.Raw.Disk && disk.Geometry is { } rawGeometry
            ? rawGeometry.BytesPerSector
            : disk.SectorSize;
        if (sectorSize < 512 || sectorSize != geometry.BytesPerSector)
        {
            throw new ArgumentException("Formatting requires matching logical sectors of at least 512 bytes.", nameof(geometry));
        }

        return sectorSize;
    }

    /// <summary>Initializes a disk using a geometry with the same logical sector size as the disk.</summary>
    public static void InitializeVirtualDisk(VirtualDisk disk,
                                             Geometry discutils_geometry,
                                             PARTITION_STYLE partition_style,
                                             InitializeFileSystem file_system,
                                             string? label)
    {
        var sectorSize = GetFormatSectorSize(disk, discutils_geometry);
        Span<byte> mbr = stackalloc byte[512];
        disk.GetMasterBootRecord(mbr);
        NativeConstants.DefaultBootCode.Span.CopyTo(mbr);
        var signature = NativeCalls.GenerateDiskSignature();
        MemoryMarshal.Write(mbr[0x1B8..], ref signature);
        disk.SetMasterBootRecord(mbr);

        Stream volume;
        long first_sector;
        long sector_count;

        switch (partition_style)
        {
            case PARTITION_STYLE.MBR:
                {
                    var partition_table = BiosPartitionTable.Initialize(disk);
                    var partition_number = partition_table.CreateAligned(WellKnownPartitionType.WindowsNtfs, active: true, alignment: PartitionOffsetMBR);
                    var partition = partition_table[partition_number];
                    volume = partition.Open();
                    first_sector = partition.FirstSector;
                    sector_count = partition.SectorCount;
                    break;
                }

            case PARTITION_STYLE.GPT:
                {
                    var partition_table = GuidPartitionTable.Initialize(disk);
                    var partition_number = partition_table.CreateAligned(WellKnownPartitionType.WindowsNtfs, active: true, alignment: PartitionOffsetGPT);
                    var partition = partition_table[partition_number];
                    volume = partition.Open();
                    first_sector = partition.FirstSector;
                    sector_count = partition.SectorCount;
                    break;
                }

            case PARTITION_STYLE.RAW:
                {
                    volume = disk.Content;
                    first_sector = 0;
                    sector_count = disk.Capacity / sectorSize;
                    break;
                }

            default:
                {
                    throw new ArgumentOutOfRangeException(nameof(partition_style));
                }
        }

        // Format file system
        switch (file_system)
        {
            case InitializeFileSystem.NTFS:
                {
                    using var fs = DiscUtils.Ntfs.NtfsFileSystem.Format(volume, label, discutils_geometry, 0, sector_count);
                    fs.SetSecurity(@"\", new RawSecurityDescriptor("O:LAG:BUD:(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;FA;;;CO)(A;OICI;FA;;;WD)"));
                    break;
                }

            case InitializeFileSystem.FAT:
                {
                    using var fs = DiscUtils.Fat.FatFileSystem.FormatPartition(volume, label, discutils_geometry, 0, (int)Math.Min(sector_count, int.MaxValue), 0);
                    break;
                }

            case InitializeFileSystem.None:
                {
                    break;
                }

            default:
                {
                    throw new NotSupportedException($"File system {file_system} is not currently supported.");
                }
        }

        // Adjust hidden sectors count
        byte[]? allocated = null;

        var vbr = sectorSize < 1024
            ? stackalloc byte[sectorSize]
            : (allocated = ArrayPool<byte>.Shared.Rent(sectorSize)).AsSpan(0, sectorSize);

        try
        {
            volume.Position = 0;

            volume.ReadExactly(vbr);

            NativeConstants.DefaultBootCode.Span.CopyTo(vbr);

            var argvalue = (uint)first_sector;
            MemoryMarshal.Write(vbr[0x1C..], ref argvalue);

            vbr[0x1fe] = 0x55;
            vbr[0x1ff] = 0xaa;

            volume.Position = 0;

            volume.Write(vbr);
        }
        finally
        {
            if (allocated is not null)
            {
                ArrayPool<byte>.Shared.Return(allocated);
            }
        }
    }

    /// <summary>Asynchronously initializes a disk using a geometry with the same logical sector size as the disk.</summary>
    public static async Task InitializeVirtualDiskAsync(VirtualDisk disk,
                                                        Geometry discutils_geometry,
                                                        PARTITION_STYLE partition_style,
                                                        InitializeFileSystem file_system,
                                                        string? label,
                                                        CancellationToken cancellationToken)
    {
        var sectorSize = GetFormatSectorSize(disk, discutils_geometry);
        using var mbrMem = MemoryPool<byte>.Shared.Rent(512);
        var mbr = mbrMem.Memory[..512];
        await disk.GetMasterBootRecordAsync(mbr, cancellationToken).ConfigureAwait(false);
        NativeConstants.DefaultBootCode.CopyTo(mbr);
        var signature = NativeCalls.GenerateDiskSignature();
        MemoryMarshal.Write(mbr.Span[0x1B8..], ref signature);
        await disk.SetMasterBootRecordAsync(mbr, cancellationToken).ConfigureAwait(false);

        Stream volume;
        long first_sector;
        long sector_count;

        switch (partition_style)
        {
            case PARTITION_STYLE.MBR:
                {
                    var partition_table = BiosPartitionTable.Initialize(disk);
                    var partition_number = partition_table.CreateAligned(WellKnownPartitionType.WindowsNtfs, active: true, alignment: PartitionOffsetMBR);
                    var partition = partition_table[partition_number];
                    volume = partition.Open();
                    first_sector = partition.FirstSector;
                    sector_count = partition.SectorCount;
                    break;
                }

            case PARTITION_STYLE.GPT:
                {
                    var partition_table = GuidPartitionTable.Initialize(disk);
                    var partition_number = partition_table.CreateAligned(WellKnownPartitionType.WindowsNtfs, active: true, alignment: PartitionOffsetGPT);
                    var partition = partition_table[partition_number];
                    volume = partition.Open();
                    first_sector = partition.FirstSector;
                    sector_count = partition.SectorCount;
                    break;
                }

            case PARTITION_STYLE.RAW:
                volume = disk.Content;
                first_sector = 0;
                sector_count = disk.Capacity / sectorSize;
                break;

            default:
                throw new ArgumentOutOfRangeException(nameof(partition_style));
        }

        // Format file system
        switch (file_system)
        {
            case InitializeFileSystem.NTFS:
                {
                    using var fs = DiscUtils.Ntfs.NtfsFileSystem.Format(volume, label, discutils_geometry, 0, sector_count);
                    fs.SetSecurity(@"\", new RawSecurityDescriptor("O:LAG:BUD:(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;FA;;;CO)(A;OICI;FA;;;WD)"));
                    break;
                }

            case InitializeFileSystem.FAT:
                {
                    using var fs = DiscUtils.Fat.FatFileSystem.FormatPartition(volume, label, discutils_geometry, 0, (int)Math.Min(sector_count, int.MaxValue), 0);
                    break;
                }

            case InitializeFileSystem.None:
                break;

            default:
                throw new NotSupportedException($"File system {file_system} is not currently supported.");
        }

        // Adjust hidden sectors count
        using var allocated = MemoryPool<byte>.Shared.Rent(sectorSize);

        var vbr = allocated.Memory[..sectorSize];

        volume.Position = 0;

        await volume.ReadExactlyAsync(vbr, cancellationToken).ConfigureAwait(false);

        NativeConstants.DefaultBootCode.CopyTo(vbr);

        var argvalue = (uint)first_sector;
        MemoryMarshal.Write(vbr.Span[0x1C..], ref argvalue);

        vbr.Span[0x1fe] = 0x55;
        vbr.Span[0x1ff] = 0xaa;

        volume.Position = 0;

        await volume.WriteAsync(vbr, cancellationToken).ConfigureAwait(false);
    }

    public static DiscUtils.Raw.Disk OpenPhysicalDiskAsDiscUtilsDisk(this DiskDevice diskDevice, Ownership ownsStream)
        => OpenPhysicalDiskAsDiscUtilsDisk(diskDevice, ownsStream, allowDetection: false);

    /// <summary>Opens a raw disk over an existing device without reopening its path.</summary>
    /// <param name="diskDevice">The open device.</param>
    /// <param name="ownsStream">Dispose transfers ownership, including on failure. None leaves the device with the caller.</param>
    /// <param name="allowDetection">Allow stream-based geometry detection if native geometry is unavailable.</param>
    public static DiscUtils.Raw.Disk OpenPhysicalDiskAsDiscUtilsDisk(this DiskDevice diskDevice, Ownership ownsStream, bool allowDetection)
    {
        try
        {
            Geometry? geometry = null;
            if (diskDevice.Geometry is { BytesPerSector: > 0 } native)
            {
                var size = diskDevice.DiskSize ?? throw new InvalidOperationException("Unknown size");
                geometry = native.TracksPerCylinder > 0 && native.SectorsPerTrack > 0
                    ? new Geometry(size, native.TracksPerCylinder, native.SectorsPerTrack, native.BytesPerSector)
                    : Geometry.FromCapacity(size, native.BytesPerSector);
            }
            else if (!allowDetection)
            {
                throw new InvalidOperationException("Unknown geometry");
            }

            var disk = new DiscUtils.Raw.Disk(diskDevice.GetRawDiskStream(), ownsStream, geometry);

            if (ownsStream == Ownership.Dispose)
            {
                disk.Disposed += (sender, e) => diskDevice.Dispose();
            }

            return disk;
        }
        catch (Exception ex)
        {
            if (ownsStream == Ownership.Dispose)
            {
                diskDevice.Dispose();
            }

            throw new IOException($"Failed to open device '{diskDevice.DevicePath}'", ex);
        }
    }

    public static DiscUtils.Raw.Disk OpenPhysicalDiskAsDiscUtilsDisk(string devicePath, FileAccess access)
        => OpenPhysicalDiskAsDiscUtilsDisk(new DiskDevice(devicePath, access), Ownership.Dispose);
}

