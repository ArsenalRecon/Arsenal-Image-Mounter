//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.IO.Devices;
using Arsenal.ImageMounter.IO.Native;
using Microsoft.Win32.SafeHandles;
using System;
using System.ComponentModel;
using System.IO;
using System.Reflection;
using Xunit;
using static Arsenal.ImageMounter.IO.Native.NativeConstants;

namespace Arsenal.ImageMounter.Tests;

public sealed class DiskMediaTests
{
    private sealed class Reader(SafeFileHandle borrowed)
    {
        internal uint Number = 7;
        internal long Length = 4096;
        internal int Sector = 512;
        internal byte Serial = 65;
        internal uint? Count = 0;
        internal bool Removable = true;

        internal int? Query(SafeFileHandle handle, uint control, Span<byte> buffer)
        {
            Assert.Same(borrowed, handle);
            Assert.False(handle.IsClosed);
            buffer.Clear();
            switch (control)
            {
                case IOCTL_STORAGE_GET_DEVICE_NUMBER:
                    BitConverter.GetBytes((int)DeviceType.Disk).AsSpan().CopyTo(buffer);
                    BitConverter.GetBytes(Number).AsSpan().CopyTo(buffer[4..]);
                    break;
                case IOCTL_DISK_GET_DRIVE_GEOMETRY:
                    BitConverter.GetBytes(Sector).AsSpan().CopyTo(buffer[20..]);
                    break;
                case IOCTL_DISK_GET_LENGTH_INFO:
                    BitConverter.GetBytes(Length).AsSpan().CopyTo(buffer);
                    break;
                case IOCTL_STORAGE_CHECK_VERIFY2:
                    if (Count is not { } count)
                    {
                        return null;
                    }

                    BitConverter.GetBytes(count).AsSpan().CopyTo(buffer);
                    break;
                case IOCTL_STORAGE_QUERY_PROPERTY:
                    BitConverter.GetBytes(40).AsSpan().CopyTo(buffer);
                    BitConverter.GetBytes(48).AsSpan().CopyTo(buffer[4..]);
                    if (buffer.Length > 8)
                    {
                        buffer[10] = Removable ? (byte)1 : (byte)0;
                        buffer[24] = Serial == 0 ? (byte)0 : (byte)40;
                        buffer[40] = Serial;
                    }

                    break;
                default:
                    throw new InvalidOperationException();
            }

            return buffer.Length;
        }
    }

    [Fact]
    public void RepeatedReadsBypassTheDeviceCacheAndLeaveTheHandleOpen()
    {
        var path = Path.GetTempFileName();
        try
        {
            using var disk = new DiskDevice(path, FileAccess.Read);
            var handle = disk.SafeFileHandle;
            var reader = new Reader(handle);
            DiskMedia Read() => DiskMedia.Read(handle, reader.Query);

            // Seed a cached value without requiring a physical test drive.
            typeof(DiskDevice).GetField("<DiskSize>k__BackingField", BindingFlags.Instance | BindingFlags.NonPublic)!
                .SetValue(disk, 8192L);
            Assert.Equal(8192L, disk.DiskSize);
            var original = Read();
            Assert.Equal(original, Read());
            Assert.Equal(4096L, original.Length);
            Assert.Equal(0U, original.ChangeCount);
            Assert.Equal("A", original.SerialNumber);
            Assert.True(original.RemovableMedia);
            reader.Number++;
            Assert.Equal(8U, Read().Number.DeviceNumber);
            reader.Length = 0;
            Assert.Equal(0L, Read().Length);
            reader.Sector = 4096;
            Assert.Equal(4096, Read().Geometry?.BytesPerSector);
            reader.Serial++;
            Assert.Equal("B", Read().SerialNumber);
            reader.Serial = 0;
            Assert.Null(Read().SerialNumber);
            reader.Count = 1;
            Assert.Equal(1U, Read().ChangeCount);
            reader.Count = null;
            Assert.Null(Read().ChangeCount);
            reader.Removable = false;
            Assert.False(Read().RemovableMedia);
            Assert.Equal(8192L, disk.DiskSize);
            Assert.False(handle.IsClosed);
        }
        finally
        {
            File.Delete(path);
        }
    }

    [Theory]
    [InlineData(IOCTL_STORAGE_GET_DEVICE_NUMBER)]
    [InlineData(IOCTL_DISK_GET_DRIVE_GEOMETRY)]
    [InlineData(IOCTL_DISK_GET_LENGTH_INFO)]
    [InlineData(IOCTL_STORAGE_QUERY_PROPERTY)]
    [InlineData(IOCTL_STORAGE_CHECK_VERIFY2)]
    public void RejectsShortRepliesAndChangesDuringSampling(uint request)
    {
        using var handle = new SafeFileHandle((nint)1, ownsHandle: false);
        var reader = new Reader(handle);
        Assert.Throws<InvalidDataException>(() => DiskMedia.Read(handle, (h, code, buffer) =>
            code == request ? buffer.Length - 1 : reader.Query(h, code, buffer)));
        var calls = 0;
        Assert.Throws<IOException>(() => DiskMedia.Read(handle, (h, code, buffer) =>
        {
            if (code == request && (code != IOCTL_STORAGE_QUERY_PROPERTY || buffer.Length > 8) && ++calls == 2)
            {
                reader.Number++;
                reader.Sector *= 2;
                reader.Length *= 2;
                reader.Serial++;
                reader.Count++;
            }

            return reader.Query(h, code, buffer);
        }));
        Assert.False(handle.IsClosed);
    }

    [Fact]
    public void RemovalIsNotAnUnavailableOptionalField()
    {
        using var handle = new SafeFileHandle((nint)1, ownsHandle: false);
        var reader = new Reader(handle);
        var failure = new Win32Exception(1167);
        Assert.Same(failure, Assert.Throws<Win32Exception>(() => DiskMedia.Read(handle, (h, code, buffer) =>
            code == IOCTL_STORAGE_QUERY_PROPERTY ? throw failure : reader.Query(h, code, buffer))));
        Assert.Null(DiskMedia.Read(handle, (h, code, buffer) =>
            code == IOCTL_DISK_GET_LENGTH_INFO ? null : reader.Query(h, code, buffer)).Length);
        Assert.False(handle.IsClosed);
    }
}