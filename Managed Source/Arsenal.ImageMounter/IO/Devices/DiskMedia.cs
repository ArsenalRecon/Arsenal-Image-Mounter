//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.IO.Native;
using Microsoft.Win32.SafeHandles;
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Text;

namespace Arsenal.ImageMounter.IO.Devices;

/// <summary>
/// An uncached observation, not an atomic snapshot or a persistent media identifier.
/// A device number and serial can identify only the reader. A change count is
/// meaningful only for the lifetime of the same device stack.
/// </summary>
/// <param name="Number">Current storage device type, number and partition.</param>
/// <param name="Length">Capacity in bytes, if available to the handle.</param>
/// <param name="Geometry">Current disk geometry, if supported.</param>
/// <param name="SerialNumber">Device descriptor serial, if present.</param>
/// <param name="RemovableMedia">Whether the descriptor reports removable media, if available.</param>
/// <param name="ChangeCount">Reported media changes, or null if unsupported. Zero is a valid count.</param>
public readonly record struct DiskMedia(STORAGE_DEVICE_NUMBER Number, long? Length, DISK_GEOMETRY? Geometry,
                                        string? SerialNumber, bool? RemovableMedia, uint? ChangeCount)
{
    internal delegate int? Query(SafeFileHandle device, uint control, Span<byte> output);

    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    internal static int? Control(SafeFileHandle device, uint control, Span<byte> output)
    {
        uint returned;
        var success = control == NativeConstants.IOCTL_STORAGE_QUERY_PROPERTY
            ? NativeFileIO.UnsafeNativeMethods.DeviceIoControl(device, control,
                new STORAGE_PROPERTY_QUERY(STORAGE_PROPERTY_ID.StorageDeviceProperty, STORAGE_QUERY_TYPE.PropertyStandardQuery),
                (uint)Unsafe.SizeOf<STORAGE_PROPERTY_QUERY>(), ref output[0], (uint)output.Length, out returned, 0)
            : NativeFileIO.UnsafeNativeMethods.DeviceIoControl(device, control, 0, 0U,
                ref output[0], (uint)output.Length, out returned, 0);

        if (success)
        {
            return checked((int)returned);
        }

        var error = Marshal.GetLastWin32Error();
        if (error is NativeConstants.ERROR_INVALID_FUNCTION or NativeConstants.ERROR_NOT_SUPPORTED or NativeConstants.ERROR_INVALID_PARAMETER
            || (error == NativeConstants.ERROR_ACCESS_DENIED && control == NativeConstants.IOCTL_DISK_GET_LENGTH_INFO))
        {
            return null;
        }

        throw new Win32Exception(error);
    }

    internal static DiskMedia Read(SafeFileHandle device, Query query)
    {
        var count = ReadValue<uint>(NativeConstants.IOCTL_STORAGE_CHECK_VERIFY2);
        var first = Sample();
        if (first != Sample() || count != ReadValue<uint>(NativeConstants.IOCTL_STORAGE_CHECK_VERIFY2))
        {
            throw new IOException("The disk or its media changed during identification.");
        }

        return first;

        DiskMedia Sample()
        {
            var number = ReadValue<STORAGE_DEVICE_NUMBER>(NativeConstants.IOCTL_STORAGE_GET_DEVICE_NUMBER)
                ?? throw new DriveNotFoundException("The storage device number is unavailable.");
            var length = ReadValue<long>(NativeConstants.IOCTL_DISK_GET_LENGTH_INFO);
            var geometry = ReadValue<DISK_GEOMETRY>(NativeConstants.IOCTL_DISK_GET_DRIVE_GEOMETRY);
            var (serial, removable) = Descriptor();
            return new(number, length, geometry, serial, removable, count);
        }

        T? ReadValue<T>(uint control) where T : unmanaged
        {
            Span<byte> buffer = stackalloc byte[Unsafe.SizeOf<T>()];
            var returned = query(device, control, buffer);
            if (!returned.HasValue || (returned == 0 && control == NativeConstants.IOCTL_STORAGE_CHECK_VERIFY2))
            {
                return null;
            }

            return returned == buffer.Length ? MemoryMarshal.Read<T>(buffer)
                : throw new InvalidDataException($"Invalid reply length for storage request 0x{control:X}.");
        }

        (string? Serial, bool? Removable) Descriptor()
        {
            if (ReadValue<STORAGE_DESCRIPTOR_HEADER>(NativeConstants.IOCTL_STORAGE_QUERY_PROPERTY) is not { } header)
            {
                return default;
            }

            if (header.Size < Unsafe.SizeOf<STORAGE_DEVICE_DESCRIPTOR>() || header.Size > 1024 * 1024)
            {
                throw new InvalidDataException("Invalid storage descriptor size.");
            }

            var buffer = new byte[header.Size];
            if (query(device, NativeConstants.IOCTL_STORAGE_QUERY_PROPERTY, buffer) != buffer.Length)
            {
                throw new InvalidDataException("Incomplete storage descriptor.");
            }

            var descriptor = MemoryMarshal.Read<STORAGE_DEVICE_DESCRIPTOR>(buffer);
            if (descriptor.Header.Size != header.Size || descriptor.Header.Version != header.Version)
            {
                throw new InvalidDataException("Storage descriptor changed during identification.");
            }

            var offset = descriptor.SerialNumberOffset;
            var removable = descriptor.RemovableMedia != 0;
            if (offset == 0)
            {
                return (null, removable);
            }

            var end = offset >= Unsafe.SizeOf<STORAGE_DEVICE_DESCRIPTOR>() && offset < buffer.Length
                ? Array.IndexOf(buffer, (byte)0, offset) : -1;
            if (end < 0)
            {
                throw new InvalidDataException("Invalid storage serial number.");
            }

            var serial = Encoding.ASCII.GetString(buffer, offset, end - offset).Trim();
            return (serial.Length == 0 ? null : serial, removable);
        }
    }
}