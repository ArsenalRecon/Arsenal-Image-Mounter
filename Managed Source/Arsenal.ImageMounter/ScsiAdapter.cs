//  ScsiAdapter.vb
//  Class for controlling Arsenal Image Mounter Devices.
//  
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
// 
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/
// 

using Arsenal.ImageMounter.Extensions;
using Arsenal.ImageMounter.IO.Devices;
using Arsenal.ImageMounter.IO.Native;
using LTRData.Extensions.Buffers;
using LTRData.Extensions.Formatting;
using Microsoft.Win32.SafeHandles;
using System;
using System.Buffers;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Threading;
using System.Threading.Tasks;

#pragma warning disable IDE0079 // Remove unnecessary suppression
#pragma warning disable CS9191 // The 'ref' modifier for an argument corresponding to 'in' parameter is equivalent to 'in'. Consider using 'in' instead.
// #pragma warning disable IDE0057 // Use range operator

namespace Arsenal.ImageMounter;

/// <summary>
/// Represents Arsenal Image Mounter objects.
/// </summary>
[SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
public class ScsiAdapter : DeviceObject
{
    public const uint CompatibleDriverVersion = 0x101U;

    public const uint AutoDeviceNumber = 0xFFFFFFU;

    public ReadOnlyMemory<char> DeviceInstanceName { get; }

    public uint DeviceInstance { get; }

    /// <summary>
    /// Require driver-confirmed persistence and removal for retained overlays during safe removal,
    /// including retries, service-owned disks and mount rollback. Defaults to legacy cleanup for
    /// compatibility with existing stacks. When enabled, unsupported or unavailable confirmation
    /// stops the attempt. Direct <see cref="RemoveDevice"/> calls and explicit force are unaffected.
    /// </summary>
    public bool RequireOverlayConfirmation { get; init; }

    private static SafeFileHandle? OpenAdapterHandle(string ntdevice, uint devInst)
    {
        SafeFileHandle handle;
        try
        {
            handle = NativeFileIO.NtCreateFile(ntdevice, 0, FileAccess.ReadWrite, FileShare.ReadWrite, NtCreateDisposition.Open, 0, 0, null, out var argWasCreated);
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"PhDskMnt::OpenAdapterHandle: Error opening device '{ntdevice}': {ex.JoinMessages()}");

            return null;
        }

        bool acceptedversion;
        for (var i = 1; i <= 3; i++)
        {
            try
            {
                acceptedversion = CheckDriverVersion(handle);
                if (acceptedversion)
                {
                    return handle;
                }
                else
                {
                    handle.Dispose();
                    throw new Exception("Incompatible version of Arsenal Image Mounter Miniport driver.");
                }
            }
            catch (Win32Exception ex)
            when (ex.NativeErrorCode is NativeConstants.ERROR_INVALID_FUNCTION or NativeConstants.ERROR_IO_DEVICE)
            {
                // In case of SCSIPORT (Win XP) miniport, there is always a risk
                // that we lose contact with IOCTL_SCSI_MINIPORT after device adds
                // and removes. Therefore, in case we know that we have a handle to
                // the SCSI adapter and it fails IOCTL_SCSI_MINIPORT requests, just
                // issue a bus re-enumeration to find the dummy IOCTL device, which
                // will make SCSIPORT let control requests through again.
                if (!API.HasStorPort)
                {
                    Trace.WriteLine("PhDskMnt::OpenAdapterHandle: Lost contact with miniport, rescanning...");
                    try
                    {
                        API.RescanScsiAdapter(devInst);
                        Thread.Sleep(100);
                        continue;
                    }
                    catch (Exception ex2)
                    {
                        Trace.WriteLine($"PhDskMnt::RescanScsiAdapter: {ex2}");
                    }
                }

                handle.Dispose();
                return null;
            }
            catch (Exception ex)
            {
                if (ex is Win32Exception win32exception)
                {
                    Trace.WriteLine($"Error code 0x{win32exception.NativeErrorCode:X8}");
                }

                Trace.WriteLine($"PhDskMnt::OpenAdapterHandle: Error checking driver version: {ex.JoinMessages()}");
                handle.Dispose();
                return null;
            }
        }

        return null;
    }

    private record class AdapterDeviceInstance(ReadOnlyMemory<char> DevInstName, uint DevInst, SafeFileHandle SafeHandle);

    /// <summary>
    /// Retrieves a handle to first found adapter, or null if error occurs.
    /// </summary>
    /// <remarks>Arsenal Image Mounter does not currently support more than one adapter.</remarks>
    /// <returns>An object containing devinst value and an open handle to first found
    /// compatible adapter.</returns>
    private static AdapterDeviceInstance OpenAdapter()
    {
        var devinstNames = API.EnumerateAdapterDeviceInstanceNames()
            ?? throw new FileNotFoundException("No Arsenal Image Mounter adapter found.");

        var found = (from devInstName in devinstNames
                     let devinst = NativeFileIO.GetDevInst(devInstName)
                     where devinst.HasValue
                     let path = NativeFileIO.GetPhysicalDeviceObjectNtPath(devinst.Value)
                     where path is not null
                     let handle = OpenAdapterHandle(path, devinst.Value)
                     where handle is not null
                     select new AdapterDeviceInstance(devInstName, devinst.Value, handle)).FirstOrDefault()
                     ?? throw new FileNotFoundException("No Arsenal Image Mounter adapter found.");
        
        return found;
    }

    /// <summary>
    /// Opens first found Arsenal Image Mounter adapter.
    /// </summary>
    public ScsiAdapter()
        : this(OpenAdapter())
    {
    }

    private ScsiAdapter(AdapterDeviceInstance OpenAdapterHandle)
        : base(OpenAdapterHandle.SafeHandle, FileAccess.ReadWrite)
    {
        DeviceInstance = OpenAdapterHandle.DevInst;
        DeviceInstanceName = OpenAdapterHandle.DevInstName;

        Trace.WriteLine($"Successfully opened SCSI adapter '{OpenAdapterHandle.DevInstName}'.");
    }

    /// <summary>
    /// Opens a specific Arsenal Image Mounter adapter specified by SCSI port number.
    /// </summary>
    /// <param name="ScsiPortNumber">Scsi adapter port number as assigned by SCSI class driver.</param>
    public ScsiAdapter(byte ScsiPortNumber)
        : base($@"\\?\Scsi{ScsiPortNumber}:", FileAccess.ReadWrite)
    {
        Trace.WriteLine($"Successfully opened adapter with SCSI portnumber = {ScsiPortNumber}.");

        if (!CheckDriverVersion())
        {
            throw new Exception("Incompatible version of Arsenal Image Mounter Miniport driver.");
        }
    }

    /// <summary>
    /// Retrieves a list of virtual disks on this adapter. Each element in returned list holds device number of an existing
    /// virtual disk.
    /// </summary>
    public IEnumerable<uint> EnumerateDevices() => GetDeviceList();

    private static readonly System.Collections.Concurrent.ConcurrentDictionary<uint, AdapterAssignments> assignments = new();

    private DeviceProperties? QueryAssignment(uint number)
    {
        var device = QueryDevice(number);
        // A listed zero-size reply may still be initializing. Only a complete list confirms absence.
        return device.DiskSize == 0 && Array.IndexOf(GetDeviceList(), number) < 0 ? null : device;
    }

    /// <summary>
    /// Retrieves a list of virtual disks on this adapter. Each element in returned list holds device number of an existing
    /// virtual disk.
    /// </summary>
    public uint[] GetDeviceList()
    {
        var buffer = ArrayPool<byte>.Shared.Rent(65536);
        try
        {
            var responseLength = NativeFileIO.PhDiskMntCtl.SendSrbIoControl(SafeFileHandle, NativeFileIO.PhDiskMntCtl.SMP_IMSCSI_QUERY_ADAPTER, 0U, buffer, out var ReturnCode);

            if (ReturnCode != 0)
            {
                throw NativeFileIO.GetExceptionForNtStatus(ReturnCode);
            }

            return ParseDeviceList(buffer.AsSpan(0, responseLength));
        }
        finally
        {
            ArrayPool<byte>.Shared.Return(buffer);
        }
    }

    internal static uint[] ParseDeviceList(ReadOnlySpan<byte> reply)
    {
        if (reply.Length < sizeof(int))
        {
            throw new InvalidDataException("Missing adapter device count.");
        }

        var count = MemoryMarshal.Read<int>(reply);
        if (count < 0 || count > (reply.Length - sizeof(int)) / sizeof(uint))
        {
            throw new InvalidDataException("Incomplete adapter device list.");
        }

        return MemoryMarshal.Cast<byte, uint>(reply.Slice(sizeof(int), count * sizeof(uint))).ToArray();
    }

    internal static bool OverlayReady(bool isProtected, bool initialized, int error)
    {
        if (isProtected && initialized)
        {
            return true;
        }

        if (error != 0)
        {
            throw new IOException("Write overlay initialization failed.", NativeFileIO.GetExceptionForNtStatus(error));
        }

        if (!isProtected)
        {
            throw new IOException("The attached write filter has no active overlay configuration.");
        }

        return false;
    }

    internal static IDisposable InstallTemporaryFilter(Func<bool> add, Action remove)
    {
        // A pre-existing class entry can be left by a crashed mount. Always clear it.
        add();
        return new TemporaryFilter(remove);
    }

    private sealed class TemporaryFilter(Action remove) : IDisposable
    {
        public void Dispose() => remove();
    }

    /// <summary>
    /// Retrieves a list of DeviceProperties objects for each virtual disk on this adapter.
    /// </summary>
    public IEnumerable<DeviceProperties> EnumerateDevicesProperties()
        => EnumerateDevices().Select(QueryDevice);

    /// <summary>
    /// Creates a new virtual disk.
    /// </summary>
    /// <param name="DiskSize">Size of virtual disk. If this parameter is zero, current size of disk image file will
    /// automatically be used as virtual disk size.</param>
    /// <param name="BytesPerSector">Number of bytes per sector for virtual disk geometry. This parameter can be zero
    /// in which case most reasonable value will be automatically used by the driver.</param>
    /// <param name="ImageOffset">A skip offset if virtual disk data does not begin immediately at start of disk image file.
    /// Frequently used with image formats like Nero NRG which start with a file header not used by Arsenal Image Mounter
    /// or Windows filesystem drivers.</param>
    /// <param name="Flags">Flags specifying properties for virtual disk. See comments for each flag value.</param>
    /// <param name="Filename">Name of disk image file to use or create. If disk image file already exists, the DiskSize
    /// parameter can be zero in which case current disk image file size will be used as virtual disk size. If Filename
    /// parameter is Nothing/null disk will be created in virtual memory and not backed by a physical disk image file.</param>
    /// <param name="NativePath">Specifies whether Filename parameter specifies a path in Windows native path format, the
    /// path format used by drivers in Windows NT kernels, for example \Device\Harddisk0\Partition1\imagefile.img. If this
    /// parameter is False path in FIlename parameter will be interpreted as an ordinary user application path.</param>
    /// <param name="DeviceNumber">In: Device number for device to create. Device number must not be in use by an existing
    /// virtual disk. For automatic allocation of device number, pass ScsiAdapter.AutoDeviceNumber.
    /// 
    /// Out: Device number for created device.</param>
    public void CreateDevice(long DiskSize,
                             uint BytesPerSector,
                             long ImageOffset,
                             DeviceFlags Flags,
                             string? Filename,
                             bool NativePath,
                             ref uint DeviceNumber)
        => CreateDevice(DiskSize,
                        BytesPerSector,
                        ImageOffset,
                        Flags,
                        Filename,
                        NativePath,
                        WriteOverlayFilename: null,
                        WriteOverlayNativePath: default,
                        DeviceNumber: ref DeviceNumber);

    /// <summary>
    /// Creates a new virtual disk.
    /// </summary>
    /// <param name="DiskSize">Size of virtual disk. If this parameter is zero, current size of disk image file will
    /// automatically be used as virtual disk size.</param>
    /// <param name="BytesPerSector">Number of bytes per sector for virtual disk geometry. This parameter can be zero
    /// in which case most reasonable value will be automatically used by the driver.</param>
    /// <param name="ImageOffset">A skip offset if virtual disk data does not begin immediately at start of disk image file.
    /// Frequently used with image formats like Nero NRG which start with a file header not used by Arsenal Image Mounter
    /// or Windows filesystem drivers.</param>
    /// <param name="Flags">Flags specifying properties for virtual disk. See comments for each flag value.</param>
    /// <param name="Filename">Name of disk image file to use or create. If disk image file already exists, the DiskSize
    /// parameter can be zero in which case current disk image file size will be used as virtual disk size. If Filename
    /// parameter is Nothing/null disk will be created in virtual memory and not backed by a physical disk image file.</param>
    /// <param name="NativePath">Specifies whether Filename parameter specifies a path in Windows native path format, the
    /// path format used by drivers in Windows NT kernels, for example \Device\Harddisk0\Partition1\imagefile.img. If this
    /// parameter is False path in Filename parameter will be interpreted as an ordinary user application path.</param>
    /// <param name="WriteOverlayFilename">Name of differencing image file to use for write overlay operation. Flags fields
    /// must also specify read-only device and write overlay operation for this field to be used.</param>
    /// <param name="WriteOverlayNativePath">Specifies whether WriteOverlayFilename parameter specifies a path in Windows
    /// native path format, the path format used by drivers in Windows NT kernels, for example
    /// \Device\Harddisk0\Partition1\imagefile.img. If this parameter is False path in Filename parameter will be interpreted
    /// as an ordinary user application path.</param>
    /// <param name="DeviceNumber">In: Device number for device to create. Device number must not be in use by an existing
    /// virtual disk. For automatic allocation of device number, pass ScsiAdapter.AutoDeviceNumber.
    /// 
    /// Out: Device number for created device.</param>
    public void CreateDevice(long DiskSize,
                             uint BytesPerSector,
                             long ImageOffset,
                             DeviceFlags Flags,
                             string? Filename,
                             bool NativePath,
                             string? WriteOverlayFilename,
                             bool WriteOverlayNativePath,
                             ref uint DeviceNumber)
        => CreateDevice(DiskSize, BytesPerSector, ImageOffset, Flags, Filename, NativePath,
                        WriteOverlayFilename, WriteOverlayNativePath, ref DeviceNumber, null, default);

    internal static string? EffectiveOverlay(DeviceFlags flags, string? name)
        => !flags.HasFlag(DeviceFlags.WriteOverlay) ? null
        : string.IsNullOrWhiteSpace(name) ? throw new ArgumentException("Write overlay requires an image name.", nameof(name))
        : name;

    internal void CreateDevice(long DiskSize, uint BytesPerSector, long ImageOffset, DeviceFlags Flags,
                               string? Filename, bool NativePath, string? WriteOverlayFilename,
                               bool WriteOverlayNativePath, ref uint DeviceNumber,
                               DeviceAttachment? attachment, CancellationToken token, Action<AdapterAssignments.Assignment>? accept = null)
    {
        WriteOverlayFilename = EffectiveOverlay(Flags, WriteOverlayFilename);
        // Temporary variable for passing through lambda function
        var devnr = DeviceNumber;

        // Both UInt32.MaxValue and AutoDeviceNumber can be used
        // for auto-selecting device number, but only AutoDeviceNumber
        // is accepted by driver.
        if (devnr == uint.MaxValue)
        {
            devnr = AutoDeviceNumber;
        }

        // Translate Win32 path to native NT path that kernel understands
        if (Filename is not null && !string.IsNullOrWhiteSpace(Filename) && !NativePath)
        {
            switch (Flags.GetDiskType())
            {
                case DeviceFlags.TypeProxy:
                    switch (Flags.GetProxyType())
                    {
                        case DeviceFlags.ProxyTypeSharedMemory:
                            Filename = $@"\BaseNamedObjects\Global\{Filename}";
                            break;

                        case DeviceFlags.ProxyTypeComm:
                        case DeviceFlags.ProxyTypeTCP:
                            break;

                        default:
                            Filename = NativeFileIO.GetNtPath(Filename);
                            break;
                    }

                    break;

                default:
                    Filename = NativeFileIO.GetNtPath(Filename);
                    break;
            }
        }

        // Show what we got
        Trace.WriteLine($"ScsiAdapter.CreateDevice: Native filename='{Filename}'");

        token.ThrowIfCancellationRequested();
        GlobalCriticalMutex? write_filter_added = null;
        IDisposable? temporaryFilter = null;
        var table = assignments.GetOrAdd(DeviceInstance, static _ => new());
        AdapterAssignments.Assignment? assignment = null;

        void ReleaseFilter()
        {
            var filter = temporaryFilter;
            temporaryFilter = null;
            using var mutex = write_filter_added;
            write_filter_added = null;
            filter?.Dispose();
        }

        try
        {
            if (WriteOverlayFilename is not null
                && !string.IsNullOrWhiteSpace(WriteOverlayFilename))
            {
                if (!WriteOverlayNativePath)
                {
                    WriteOverlayFilename = NativeFileIO.GetNtPath(WriteOverlayFilename);
                }

                Trace.WriteLine($"ScsiAdapter.CreateDevice: Thread {Environment.CurrentManagedThreadId} entering global critical section");

                write_filter_added = new GlobalCriticalMutex(token);
                token.ThrowIfCancellationRequested();
                temporaryFilter = InstallTemporaryFilter(
                    () => NativeFileIO.AddFilter(NativeConstants.DiskDriveGuid, "aimwrfltr", addfirst: true),
                    () => NativeFileIO.RemoveFilter(NativeConstants.DiskDriveGuid, "aimwrfltr"));
            }

            // Show what we got
            Trace.WriteLine($"ScsiAdapter.CreateDevice: Native write overlay filename='{WriteOverlayFilename}'");

            var deviceConfig = new IMSCSI_DEVICE_CONFIGURATION(deviceNumber: devnr,
                                                               diskSize: DiskSize,
                                                               bytesPerSector: BytesPerSector,
                                                               imageOffset: ImageOffset,
                                                               flags: (int)Flags,
                                                               fileNameLength: (ushort)MemoryMarshal.AsBytes(Filename.AsSpan()).Length,
                                                               writeOverlayFileNameLength: (ushort)MemoryMarshal.AsBytes(WriteOverlayFilename.AsSpan()).Length);

            var buffer = ArrayPool<byte>.Shared.Rent(Unsafe.SizeOf<IMSCSI_DEVICE_CONFIGURATION>()
                + deviceConfig.FileNameLength
                + deviceConfig.WriteOverlayFileNameLength);

            try
            {
                MemoryMarshal.Write(buffer, ref deviceConfig);
                var header = Unsafe.SizeOf<IMSCSI_DEVICE_CONFIGURATION>();
                MemoryMarshal.AsBytes(Filename.AsSpan()).CopyTo(buffer.AsSpan(header));
                MemoryMarshal.AsBytes(WriteOverlayFilename.AsSpan()).CopyTo(buffer.AsSpan(header + deviceConfig.FileNameLength));

                DeviceProperties SubmitNative()
                {
                    var length = NativeFileIO.PhDiskMntCtl.SendSrbIoControl(SafeFileHandle,
                                                                           NativeFileIO.PhDiskMntCtl.SMP_IMSCSI_CREATE_DEVICE,
                                                                           0U, buffer, out var status);
                    if (status != 0)
                    {
                        throw NativeFileIO.GetExceptionForNtStatus(status);
                    }

                    var reply = MemoryMarshal.Read<IMSCSI_DEVICE_CONFIGURATION>(buffer.AsSpan(0, length));
                    return new(reply.DeviceNumber, reply.DiskSize, reply.BytesPerSector, reply.ImageOffset,
                               (DeviceFlags)reply.Flags, Filename, WriteOverlayFilename);
                }

                assignment = attachment is null
                    ? table.Submit(SubmitNative, token)
                    : attachment.Submit(table, SubmitNative, ref DeviceNumber, token);
                Flags = assignment.Reply.Flags;
            }
            finally
            {
                ArrayPool<byte>.Shared.Return(buffer);
            }

            token.ThrowIfCancellationRequested();
            var registered = false;
            var assigned = assignment ?? throw new IOException("Device assignment missing.");
            var number = assigned.Reply.DeviceNumber;
            assigned.VerifyInitial(QueryAssignment, token);

            DiskDevice DiskDevice;

            var waittime = TimeSpan.FromMilliseconds(500);

            for (; ; )
            {
                DeviceAttachment.Pause(waittime, token);

                try
                {
                    DiskDevice = OpenDevice(number, FileAccess.Read);
                }
                catch (DriveNotFoundException ex)
                {
                    Trace.WriteLine($"Error opening device: {ex.JoinMessages()}");
                    token.ThrowIfCancellationRequested();
                    assigned.Verify(QueryAssignment, token: token);
                    waittime += TimeSpan.FromMilliseconds(500);

                    Trace.WriteLine("Not ready, rescanning SCSI adapter...");

                    RescanBus();

                    continue;
                }

                using (DiskDevice)
                {
                    if (DiskDevice.DiskSize.GetValueOrDefault() == 0)
                    {
                        // Wait at most 20 x 500 msec for device to get initialized by driver
                        for (var i = 1; i <= 20; i++)
                        {
                            DeviceAttachment.Pause(TimeSpan.FromMilliseconds(500 * i), token);

                            if (DiskDevice.DiskSize.GetValueOrDefault(0) != 0)
                            {
                                break;
                            }

                            Trace.WriteLine("Updating disk properties...");
                            assigned.Verify(QueryAssignment, () => DiskDevice.UpdateProperties(), token, attachment);
                        }
                    }

                    if (!Flags.HasFlag(DeviceFlags.WriteOverlay) || string.IsNullOrWhiteSpace(WriteOverlayFilename))
                    {
                        break;
                    }

                    var result = API.GetWriteOverlayStatus(DiskDevice.SafeFileHandle, out var status);
                    if (result == 0)
                    {
                        if (OverlayReady(status.IsProtected, status.Initialized, status.LastErrorCode))
                        {
                            break;
                        }

                        assigned.Verify(QueryAssignment, token: token);
                        continue;
                    }

                    if (result is not (NativeConstants.ERROR_INVALID_FUNCTION or NativeConstants.ERROR_INVALID_PARAMETER
                        or NativeConstants.ERROR_NOT_SUPPORTED))
                    {
                        throw new Win32Exception(result);
                    }

                    if (registered)
                    {
                        throw new IOException("Write filter unavailable after device restart.", new Win32Exception(result));
                    }
                }

                token.ThrowIfCancellationRequested();
                assigned.Verify(QueryAssignment, () =>
                    API.RegisterWriteFilter(DeviceInstance, number, API.RegisterWriteFilterOperation.Register),
                    token, attachment);
                registered = true;
            }

            ReleaseFilter();
            token.ThrowIfCancellationRequested();
            assigned.Verify(QueryAssignment, accept is null ? null : () => accept(assigned), token);
            if (attachment is null && accept is null)
            {
                DeviceNumber = number;
            }
        }
        catch (Exception ex)
        {
            try
            {
                ReleaseFilter();
            }
            catch (Exception cleanup)
            {
                ex.Data["FilterCleanup"] = cleanup;
            }

            // Tracked callers own rollback through Assigned, even on cancellation.
            if (attachment is null && assignment is not null)
            {
                void Undo() => assignment.Rollback(QueryAssignment, RemoveDevice);
                try
                {
                    Undo();
                }
                catch (Exception cleanup)
                {
                    ex.Data["DeviceCleanup"] = cleanup;
                    ex.Data["DeviceNumber"] = assignment.Reply.DeviceNumber;
                    ex.Data["RetryDeviceCleanup"] = (Action)Undo;
                }
            }

            throw;
        }
    }

    /// <summary>
    /// Creates a new virtual disk.
    /// </summary>
    /// <param name="DiskSize">Size of virtual disk. If this parameter is zero, current size of disk image file will
    /// automatically be used as virtual disk size.</param>
    /// <param name="BytesPerSector">Number of bytes per sector for virtual disk geometry. This parameter can be zero
    /// in which case most reasonable value will be automatically used by the driver.</param>
    /// <param name="ImageOffset">A skip offset if virtual disk data does not begin immediately at start of disk image file.
    /// Frequently used with image formats like Nero NRG which start with a file header not used by Arsenal Image Mounter
    /// or Windows filesystem drivers.</param>
    /// <param name="Flags">Flags specifying properties for virtual disk. See comments for each flag value.</param>
    /// <param name="Filename">Name of disk image file to use or create. If disk image file already exists, the DiskSize
    /// parameter can be zero in which case current disk image file size will be used as virtual disk size. If Filename
    /// parameter is Nothing/null disk will be created in virtual memory and not backed by a physical disk image file.</param>
    /// <param name="NativePath">Specifies whether Filename parameter specifies a path in Windows native path format, the
    /// path format used by drivers in Windows NT kernels, for example \Device\Harddisk0\Partition1\imagefile.img. If this
    /// parameter is False path in Filename parameter will be interpreted as an ordinary user application path.</param>
    /// <param name="WriteOverlayFilename">Name of differencing image file to use for write overlay operation. Flags fields
    /// must also specify read-only device and write overlay operation for this field to be used.</param>
    /// <param name="WriteOverlayNativePath">Specifies whether WriteOverlayFilename parameter specifies a path in Windows
    /// native path format, the path format used by drivers in Windows NT kernels, for example
    /// \Device\Harddisk0\Partition1\imagefile.img. If this parameter is False path in Filename parameter will be interpreted
    /// as an ordinary user application path.</param>
    /// <param name="DeviceNumber">Device number for device to create. Device number must not be in use by an existing
    /// virtual disk. For automatic allocation of device number, pass ScsiAdapter.AutoDeviceNumber.</param>
    /// <param name="cancellationToken"></param>
    /// <returns>Device number for created device.</returns>
    public Task<uint> CreateDeviceAsync(long DiskSize,
                                        uint BytesPerSector,
                                        long ImageOffset,
                                        DeviceFlags Flags,
                                        string Filename,
                                        bool NativePath,
                                        string WriteOverlayFilename,
                                        bool WriteOverlayNativePath,
                                        uint DeviceNumber,
                                        CancellationToken cancellationToken)
    {
        // Use the same ownership boundary for plain and overlay mounts. A named
        // mutex must be released on the thread that acquired it.
        return Task.Run(() =>
        {
            var number = DeviceNumber;
            CreateDevice(DiskSize, BytesPerSector, ImageOffset, Flags, Filename, NativePath,
                         WriteOverlayFilename, WriteOverlayNativePath, ref number, null, cancellationToken);
            return number;
        }, cancellationToken);
    }

    /// <summary>
    /// Locks and dismounts writable file systems, takes their volumes offline and removes the virtual disk.
    /// A busy volume prevents safe removal. Close open files before retrying.
    /// </summary>
    /// <param name="DeviceNumber">Device number to remove. Note that AutoDeviceNumber constant passed
    /// in this parameter causes all present virtual disks to be removed from this adapter.</param>
    /// <exception cref="DeviceRemovalPreparationException">A single disk could not be locked or its
    /// drive name became unavailable during preparation. The caller retains responsibility for the disk.</exception>
    /// <exception cref="OverlayPersistenceException">A required overlay save or removal could not be confirmed.</exception>
    public void RemoveDeviceSafe(uint DeviceNumber) => RemoveDeviceSafe(DeviceNumber, default);

    /// <summary>
    /// Request safe removal with cooperative cancellation. An in-flight save or remove is synchronous.
    /// Cancellation observed before submitting removal triggers rollback. Acceptance is final.
    /// </summary>
    /// <param name="deviceNumber">A single virtual disk or <see cref="AutoDeviceNumber"/> for all disks.</param>
    /// <param name="cancellationToken">Requests cancellation between removal stages.</param>
    /// <exception cref="OverlayPersistenceException">A required overlay save or removal could not be confirmed.</exception>
    /// <exception cref="AggregateException">Multiple failures, rollback failures or failures during Remove All.</exception>
    public void RemoveDeviceSafe(uint deviceNumber, CancellationToken cancellationToken)
        => RemoveDeviceSafe(deviceNumber, cancellationToken, allowDiscoveryRetry: false);

    /// <summary>
    /// Requests safe removal and optionally reports a resumable discovery failure for a single disk.
    /// No delay is performed. Keep the selection and backing service alive until removal completes.
    /// </summary>
    /// <param name="deviceNumber">A virtual disk number or <see cref="AutoDeviceNumber"/> for all disks.</param>
    /// <param name="cancellationToken">Requests cancellation between removal stages.</param>
    /// <param name="allowDiscoveryRetry">Allow a single disk to return a discovery target. Ignored for Remove All.</param>
    /// <exception cref="DeviceRemovalDiscoveryException">
    /// An extent read failed after a child open failure or an earlier extent read failure on the same volume.
    /// The caller opted in to resuming discovery before preparation.
    /// </exception>
    /// <exception cref="DeviceRemovalPreparationException">Preparation stopped after establishing membership.</exception>
    /// <exception cref="IOException">Identity, membership or safe removal could not be confirmed.</exception>
    /// <exception cref="AggregateException">Multiple failures or a failure during Remove All.</exception>
    public void RemoveDeviceSafe(uint deviceNumber, CancellationToken cancellationToken, bool allowDiscoveryRetry)
    {
        cancellationToken.ThrowIfCancellationRequested();
        var removal = new Removal(this);
        if (deviceNumber == AutoDeviceNumber)
        {
            removal.RemoveAllDevicesSafe(GetDeviceList(), cancellationToken);
            return;
        }

        removal.RemoveDeviceSafe(deviceNumber, cancellationToken, allowDiscoveryRetry);
    }

    /// <summary>
    /// Resumes safe removal with one fresh discovery scan. The caller controls timing and must
    /// retain ownership of the original selection and its backing service throughout the wait.
    /// </summary>
    /// <param name="target">The single-use target from <see cref="DeviceRemovalDiscoveryException.Target"/>.</param>
    /// <param name="cancellationToken">Requests cancellation during discovery or between removal stages.</param>
    /// <exception cref="ArgumentNullException">The target is null.</exception>
    /// <exception cref="InvalidOperationException">The target belongs to another adapter or was already used.</exception>
    /// <exception cref="IOException">Discovery, verification or removal failed.</exception>
    /// <exception cref="DeviceRemovalPreparationException">Only the new preparation target can be used to retry.</exception>
    public void ResumeDeviceRemoval(DeviceRemovalDiscoveryTarget target, CancellationToken cancellationToken = default)
        => new Removal(this).ResumeDeviceRemoval(target, cancellationToken);

    /// <summary>
    /// Makes one fresh attempt on the original assignment, disk and volumes after a preparation failure.
    /// The caller controls retry timing and must retain ownership of the selection and its backing service.
    /// The existing adapter readiness checks still apply.
    /// </summary>
    /// <param name="target">The single-use target from <see cref="DeviceRemovalPreparationException.Target"/>.</param>
    /// <param name="force">Only after explicit confirmation, skip safe volume preparation. Identity checks still apply.</param>
    /// <exception cref="ArgumentNullException"><paramref name="target"/> is null.</exception>
    /// <exception cref="InvalidOperationException">The target belongs to another adapter or was already used.</exception>
    /// <exception cref="IOException">Identity or volume membership could not be verified, or removal failed.</exception>
    /// <exception cref="DeviceRemovalPreparationException">Preparation failed again. Only the new target can be used.</exception>
    public void RetryDeviceRemoval(DeviceRemovalTarget target, bool force = false)
        => new Removal(this).RetryDeviceRemoval(target, force);

    /// <summary>
    /// Makes one safe rollback attempt for an unpublished attachment after a failed or canceled mount.
    /// The caller must retain exclusive ownership of the attachment and its backing service.
    /// </summary>
    /// <param name="target">The original target saved during <see cref="DeviceAttachment.OnAssigned"/>.</param>
    /// <param name="discoveryError">The reason to wait when discovery is pending, otherwise null.</param>
    /// <returns>The outcome for the original assignment. Only <see cref="DeviceRollbackResult.DiscoveryPending"/>
    /// permits another call with this target. Apply a bounded delay outside the adapter gate before retrying.</returns>
    /// <remarks>
    /// Initial discovery does not sleep or prepare volumes while pending. Once discovery succeeds,
    /// normal synchronous safe removal applies. Do not retry this operation after an exception.
    /// </remarks>
    /// <exception cref="ArgumentNullException"><paramref name="target"/> is null.</exception>
    /// <exception cref="InvalidOperationException">The target belongs to another adapter or is already in use or consumed.</exception>
    /// <exception cref="IOException">Identity checks, preparation or removal failed.</exception>
    public DeviceRollbackResult RollbackDevice(DeviceRollbackTarget target, out IOException? discoveryError)
        => new Removal(this).RollbackDevice(target, out discoveryError);

    internal void RemoveAssigned(AdapterAssignments.Assignment assignment, bool safe)
        => new Removal(this).RemoveAssigned(assignment, safe);

    /// <summary>
    /// Negotiate a single low-level removal attempt for a quiescent disk. The caller must
    /// already have dismounted and taken its volumes offline and must keep this adapter open.
    /// Check SaveResult before choosing removal and dispose the attempt on every path.
    /// </summary>
    /// <param name="deviceNumber">One existing virtual device on this adapter.</param>
    /// <exception cref="OverlayPersistenceException">Eligibility, negotiation or saving failed.</exception>
    public OverlayRemovalOperation PrepareOverlayRemoval(uint deviceNumber)
        => new Removal(this).PrepareOverlayRemoval(deviceNumber);

    private sealed class Removal(ScsiAdapter adapter) : DeviceRemoval, IOverlayRemovalTransport
    {
        internal OverlayRemovalOperation PrepareOverlayRemoval(uint number)
            => OverlayRemovalOperation.Prepare(this, Assignments, number);

        protected override IOverlayRemovalTransport? OverlayTransport => adapter.RequireOverlayConfirmation ? this : null;

        SafeFileHandle IOverlayRemovalTransport.Adapter => adapter.SafeFileHandle;

        DeviceProperties? IOverlayRemovalTransport.Query(uint number) => Query(number);

        void IOverlayRemovalTransport.RemoveLegacy(uint number) => Remove(number);

        OverlayDisk IOverlayRemovalTransport.OpenDisk(uint number, FileAccess access)
        {
            var disk = OpenRemovalDisk(number, out var path, access);
            try
            {
                return new(disk, disk.SafeFileHandle, Identify(disk, number, out _), path);
            }
            catch
            {
                disk.Dispose();
                throw;
            }
        }

        SafeFileHandle IOverlayRemovalTransport.OpenOwner(string path)
            => NativeFileIO.OpenFileHandle(path, FileAccess.ReadWrite, FileShare.ReadWrite, FileMode.Open, Overlapped: false);

        unsafe int IOverlayRemovalTransport.Control(SafeFileHandle handle, uint code, Span<byte> buffer, out uint bytes)
        {
            fixed (byte* pointer = buffer)
            {
                var size = (uint)buffer.Length;
                var output = (nint)pointer;
                var input = code == OverlayProtocol.Statistics ? 0 : output;
                return NativeFileIO.DeviceIoControl(handle, code, input, input == 0 ? 0U : size, output, size, out bytes, 0)
                    ? 0 : Marshal.GetLastWin32Error();
            }
        }

        protected override DeviceProperties? Query(uint number) => adapter.QueryAssignment(number);

        protected override void Remove(uint number) => adapter.RemoveDevice(number);

        protected override AdapterAssignments Assignments => assignments.GetOrAdd(adapter.DeviceInstance, static _ => new());

        private static RemovalDisk Identify(DiskDevice disk, uint number, out RemovalState writeState)
        {
            if (disk.ScsiAddress is not { } address || address.DWordDeviceNumber != number
                || disk.StorageDeviceNumber is not { } storage || storage.DeviceType is not (DeviceType.Disk or DeviceType.CdRom))
            {
                throw new IOException($"Cannot verify the storage identity of device {number:X6}.");
            }

            writeState = storage.DeviceType == DeviceType.Disk
                ? NativeFileIO.GetRemovalWriteState(disk.SafeFileHandle)
                : RemovalState.ReadOnly;
            return new(address, storage.DeviceNumber, storage.DeviceType, disk.StorageStandardProperties?.SerialNumber,
                       writeState == RemovalState.Writable);
        }

        // Use the strict child lookup for both opens. The general OpenDevice path
        // can turn a failed sibling query into "no drive found" for this disk.
        private DiskDevice OpenRemovalDisk(uint number, out RemovalPath path, FileAccess access = 0)
        {
            path = ResolveDevicePath(number, NativeFileIO.EnumerateChildDevices(adapter.DeviceInstance, throwOnError: true),
                                     NativeFileIO.QueryRemovalDevice);
            var name = NativeFileIO.GetPhysicalDriveNameForNtDevice(path.NtPath);
            return new($@"\\?\{name}", access);
        }

        protected override RemovalDisk Inspect(uint number, out RemovalPath path, out RemovalState writeState)
        {
            using var disk = OpenRemovalDisk(number, out path);
            return Identify(disk, number, out writeState);
        }

        protected override IReadOnlyDictionary<string, DiskExtent[]> Snapshot(RemovalDisk disk, CancellationToken token)
        {
            var number = disk.Address.DWordDeviceNumber;
            using var current = OpenRemovalDisk(number, out _);
            if (Identify(current, number, out _) != disk)
            {
                throw new IOException($"Device {number:X6} changed before volume discovery.");
            }

            return current.GetDiskVolumeSnapshot(token);
        }

        protected override DiskExtent[] Extents(SafeFileHandle volume) => NativeFileIO.GetVerifiedVolumeExtents(volume);

        protected override RemovalState State(SafeFileHandle volume, bool fileSystem)
            => fileSystem ? NativeFileIO.GetRemovalFileSystemState(volume) : NativeFileIO.GetRemovalVolumeState(volume);

        protected override void Lock(SafeFileHandle volume) => NativeFileIO.VolumeControls.Lock(volume);

        protected override SafeFileHandle OpenVolume(string name, FileAccess access)
            => NativeFileIO.OpenFileHandle(name, access, FileShare.ReadWrite, FileMode.Open, FileOptions.None);

        protected override void Dismount(SafeFileHandle volume) => NativeFileIO.VolumeControls.Dismount(volume);

        protected override void Flush(SafeFileHandle volume) => NativeFileIO.VolumeControls.Flush(volume);

        protected override void SetOffline(SafeFileHandle volume, bool offline) => NativeFileIO.SetVolumeOffline(volume, offline);
    }

    /// <summary>
    /// Attempts safe removal of every selected virtual disk independently.
    /// </summary>
    /// <exception cref="AggregateException">One or more disks could not be removed safely.</exception>
    public void RemoveAllDevicesSafe()
        => new Removal(this).RemoveAllDevicesSafe(GetDeviceList());

    /// <summary>
    /// Removes an existing virtual disk from adapter.
    /// </summary>
    /// <param name="DeviceNumber">Device number to remove. Note that AutoDeviceNumber constant passed
    /// in this parameter causes all present virtual disks to be removed from this adapter.</param>
    public void RemoveDevice(uint DeviceNumber)
    {
        NativeFileIO.PhDiskMntCtl.SendSrbIoControl(SafeFileHandle,
                                                   NativeFileIO.PhDiskMntCtl.SMP_IMSCSI_REMOVE_DEVICE,
                                                   0U,
                                                   BitConverter.GetBytes(DeviceNumber),
                                                   out var ReturnCode);

        if (ReturnCode == NativeConstants.STATUS_OBJECT_NAME_NOT_FOUND) // Device already removed
        {
            return;
        }
        else if (ReturnCode != 0)
        {
            throw NativeFileIO.GetExceptionForNtStatus(ReturnCode);
        }
    }

    /// <summary>
    /// Removes all virtual disks on current adapter.
    /// </summary>
    public void RemoveAllDevices() => RemoveDevice(AutoDeviceNumber);

    /// <summary>
    /// Retrieves properties for an existing virtual disk.
    /// </summary>
    /// <param name="DeviceNumber">Device number of virtual disk to retrieve properties for.</param>
    /// <param name="DiskSize">Size of virtual disk.</param>
    /// <param name="BytesPerSector">Number of bytes per sector for virtual disk geometry.</param>
    /// <param name="ImageOffset">A skip offset if virtual disk data does not begin immediately at start of disk image file.
    /// Frequently used with image formats like Nero NRG which start with a file header not used by Arsenal Image Mounter
    /// or Windows filesystem drivers.</param>
    /// <param name="Flags">Flags specifying properties for virtual disk. See comments for each flag value.</param>
    /// <param name="Filename">Name of disk image file holding storage for file type virtual disk or used to create a
    /// virtual memory type virtual disk.</param>
    public void QueryDevice(uint DeviceNumber, out long DiskSize, out uint BytesPerSector, out long ImageOffset, out DeviceFlags Flags, out string? Filename)
        => QueryDevice(DeviceNumber, out DiskSize, out BytesPerSector, out ImageOffset, out Flags, out Filename, WriteOverlayImagefile: out _);

    /// <summary>
    /// Retrieves properties for an existing virtual disk.
    /// </summary>
    /// <param name="DeviceNumber">Device number of virtual disk to retrieve properties for.</param>
    /// <param name="DiskSize">Size of virtual disk.</param>
    /// <param name="BytesPerSector">Number of bytes per sector for virtual disk geometry.</param>
    /// <param name="ImageOffset">A skip offset if virtual disk data does not begin immediately at start of disk image file.
    /// Frequently used with image formats like Nero NRG which start with a file header not used by Arsenal Image Mounter
    /// or Windows filesystem drivers.</param>
    /// <param name="Flags">Flags specifying properties for virtual disk. See comments for each flag value.</param>
    /// <param name="Filename">Name of disk image file holding storage for file type virtual disk or used to create a
    /// virtual memory type virtual disk.</param>
    /// <param name="WriteOverlayImagefile">Path to differencing file used in write-temporary mode.</param>
    public void QueryDevice(uint DeviceNumber,
                            out long DiskSize,
                            out uint BytesPerSector,
                            out long ImageOffset,
                            out DeviceFlags Flags,
                            out string? Filename,
                            out string? WriteOverlayImagefile)
    {
        DiskSize = 0;
        BytesPerSector = 0;
        ImageOffset = 0;
        Flags = 0;
        Filename = null;
        WriteOverlayImagefile = null;

        var buffer = ArrayPool<byte>.Shared.Rent(Unsafe.SizeOf<IMSCSI_DEVICE_CONFIGURATION>() + 65535);

        try
        {
            var deviceConfig = new IMSCSI_DEVICE_CONFIGURATION(deviceNumber: DeviceNumber, fileNameLength: 65535);

            MemoryMarshal.Write(buffer, ref deviceConfig);

            var responseLength = NativeFileIO.PhDiskMntCtl.SendSrbIoControl(SafeFileHandle, NativeFileIO.PhDiskMntCtl.SMP_IMSCSI_QUERY_DEVICE, 0U, buffer, out var ReturnCode);

            // STATUS_OBJECT_NAME_NOT_FOUND. Possible "zombie" device, just return empty data.
            if (ReturnCode == NativeConstants.STATUS_OBJECT_NAME_NOT_FOUND)
            {
                return;
            }
            else if (ReturnCode != 0)
            {
                throw NativeFileIO.GetExceptionForNtStatus(ReturnCode);
            }

            var response = buffer.AsSpan(0, responseLength);

            deviceConfig = MemoryMarshal.Read<IMSCSI_DEVICE_CONFIGURATION>(response);
            DeviceNumber = deviceConfig.DeviceNumber;
            DiskSize = deviceConfig.DiskSize;
            BytesPerSector = deviceConfig.BytesPerSector;
            ImageOffset = deviceConfig.ImageOffset;
            Flags = (DeviceFlags)deviceConfig.Flags;
            if (deviceConfig.FileNameLength == 0)
            {
                Filename = null;
            }
            else
            {
                Filename = MemoryMarshal.Cast<byte, char>(response.Slice(Unsafe.SizeOf<IMSCSI_DEVICE_CONFIGURATION>(),
                                                                         deviceConfig.FileNameLength))
                    .ToString();
            }

            if (Flags.HasFlag(DeviceFlags.WriteOverlay))
            {
                WriteOverlayImagefile = MemoryMarshal.Cast<byte, char>(response.Slice(Unsafe.SizeOf<IMSCSI_DEVICE_CONFIGURATION>() + deviceConfig.FileNameLength,
                                                                                      deviceConfig.WriteOverlayFileNameLength))
                    .ToString();
            }
        }
        finally
        {
            ArrayPool<byte>.Shared.Return(buffer);
        }
    }

    /// <summary>
    /// Retrieves properties for an existing virtual disk.
    /// </summary>
    /// <param name="DeviceNumber">Device number of virtual disk to retrieve properties for.</param>
    public DeviceProperties QueryDevice(uint DeviceNumber) => new(this, DeviceNumber);

    /// <summary>
    /// Modifies properties for an existing virtual disk.
    /// </summary>
    /// <param name="DeviceNumber">Device number of virtual disk to modify properties for.</param>
    /// <param name="FlagsToChange">Flags for which to change values for.</param>
    /// <param name="FlagValues">New flag values.</param>
    public void ChangeFlags(uint DeviceNumber, DeviceFlags FlagsToChange, DeviceFlags FlagValues)
    {
        Span<byte> Request = stackalloc byte[Unsafe.SizeOf<IMSCSI_SET_DEVICE_FLAGS>()];

        var changeFlags = new IMSCSI_SET_DEVICE_FLAGS(DeviceNumber, (uint)FlagsToChange, (uint)FlagValues);

        MemoryMarshal.Write(Request, ref changeFlags);

        NativeFileIO.PhDiskMntCtl.SendSrbIoControl(SafeFileHandle, NativeFileIO.PhDiskMntCtl.SMP_IMSCSI_SET_DEVICE_FLAGS, 0U, Request, out var ReturnCode);

        if (ReturnCode != 0)
        {
            throw NativeFileIO.GetExceptionForNtStatus(ReturnCode);
        }
    }

    /// <summary>
    /// Extends size of an existing virtual disk.
    /// </summary>
    /// <param name="DeviceNumber">Device number of virtual disk to modify.</param>
    /// <param name="ExtendSize">Number of bytes to extend.</param>
    public void ExtendSize(uint DeviceNumber, long ExtendSize)
    {
        Span<byte> Request = stackalloc byte[Unsafe.SizeOf<IMSCSI_EXTEND_SIZE>()];

        var changeFlags = new IMSCSI_EXTEND_SIZE(DeviceNumber, ExtendSize);

        MemoryMarshal.Write(Request, ref changeFlags);

        NativeFileIO.PhDiskMntCtl.SendSrbIoControl(SafeFileHandle, NativeFileIO.PhDiskMntCtl.SMP_IMSCSI_SET_DEVICE_FLAGS, 0U, Request, out var ReturnCode);

        if (ReturnCode != 0)
        {
            throw NativeFileIO.GetExceptionForNtStatus(ReturnCode);
        }
    }

    /// <summary>
    /// Checks if version of running Arsenal Image Mounter SCSI miniport servicing this device object is compatible with this API
    /// library. If this device object is not created by Arsenal Image Mounter SCSI miniport, an exception is thrown.
    /// </summary>
    public bool CheckDriverVersion() => CheckDriverVersion(SafeFileHandle);

    /// <summary>
    /// Checks if version of running Arsenal Image Mounter SCSI miniport servicing this device object is compatible with this API
    /// library. If this device object is not created by Arsenal Image Mounter SCSI miniport, an exception is thrown.
    /// </summary>
    public static bool CheckDriverVersion(SafeFileHandle SafeFileHandle)
    {
        NativeFileIO.PhDiskMntCtl.SendSrbIoControl(SafeFileHandle, NativeFileIO.PhDiskMntCtl.SMP_IMSCSI_QUERY_VERSION, 0U, null, out var ReturnCode);

        if (ReturnCode == CompatibleDriverVersion)
        {
            return true;
        }

        Trace.WriteLine($"Library version: {CompatibleDriverVersion:X4}");
        Trace.WriteLine($"Driver version: {ReturnCode:X4}");

        return false;
    }

    /// <summary>
    /// Retrieves the sub version of the driver. This is not the same as the API compatibility version checked for by
    /// CheckDriverVersion method. The version record returned by this GetDriverSubVersion method can be used to find
    /// out whether the latest version of the driver is loaded, for example to show a dialog box asking user whether to
    /// upgrade the driver. If driver does not support this version query, this method returns Nothing/null.
    /// </summary>
    public Version? GetDriverSubVersion()
    {
        Span<byte> buffer = stackalloc byte[4];

        try
        {
            var responseLength = NativeFileIO.PhDiskMntCtl.SendSrbIoControl(SafeFileHandle,
                                                                            NativeFileIO.PhDiskMntCtl.SMP_IMSCSI_QUERY_VERSION,
                                                                            0U,
                                                                            buffer,
                                                                            out var ReturnCode);

            Trace.WriteLine($"Library version: {CompatibleDriverVersion:X4}");
            Trace.WriteLine($"Driver version: {ReturnCode:X4}");

            if (ReturnCode != CompatibleDriverVersion)
            {
                return null;
            }

            var build = buffer[0];
            var low = buffer[1];
            var minor = buffer[2];
            var major = buffer[3];

            return new Version(major, minor, low, build);
        }
        catch (IOException)
        {
            return null;
        }
    }

    public bool RescanScsiAdapter() => API.RescanScsiAdapter(DeviceInstance);

    /// <summary>
    /// Issues a SCSI bus rescan to find newly attached devices and remove missing ones.
    /// </summary>
    public void RescanBus()
    {
        try
        {
            NativeFileIO.DeviceIoControl(SafeFileHandle, NativeConstants.IOCTL_SCSI_RESCAN_BUS, default, 0);
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"IOCTL_SCSI_RESCAN_BUS failed: {ex.JoinMessages()}");
            API.RescanScsiAdapter(DeviceInstance);
        }
    }

    /// <summary>
    /// Re-enumerates partitions on all disk drives currently connected to this adapter. No
    /// exceptions are thrown on error, but any exceptions from underlying API calls are logged
    /// to trace log.
    /// </summary>
    public void UpdateDiskProperties()
    {
        foreach (var device in EnumerateDevices())
        {
            UpdateDiskProperties(device);
        }
    }

    /// <summary>
    /// Re-enumerates partitions on specified disk currently connected to this adapter. No
    /// exceptions are thrown on error, but any exceptions from underlying API calls are logged
    /// to trace log.
    /// </summary>
    public bool UpdateDiskProperties(uint DeviceNumber)
    {
        try
        {
            using var disk = OpenDevice(DeviceNumber, 0);
            
            if (!NativeFileIO.UpdateDiskProperties(disk.SafeFileHandle, throwOnFailure: false))
            {
                Trace.WriteLine($"Error updating disk properties for device {DeviceNumber:X6}: {new Win32Exception().Message}");

                return false;
            }

            return true;
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"Error updating disk properties for device {DeviceNumber:X6}: {ex.JoinMessages()}");

            return false;
        }
    }

    /// <summary>
    /// Opens a DiskDevice object for specified device number. Device numbers are created when
    /// a new virtual disk is created and returned in a reference parameter to CreateDevice
    /// method.
    /// </summary>
    public DiskDevice OpenDevice(uint DeviceNumber, FileAccess AccessMode)
    {
        try
        {
            var device_name = GetDeviceName(DeviceNumber);

            return device_name is null
                ? throw new DriveNotFoundException($"No drive found for device number {DeviceNumber:X6}")
                : new DiskDevice($@"\\?\{device_name}", AccessMode);
        }
        catch (Exception ex)
        when (ex is not DriveNotFoundException)
        {
            throw new DriveNotFoundException($"Device {DeviceNumber:X6} is not ready", ex);
        }
    }

    /// <summary>
    /// Opens a DiskDevice object for specified device number. Device numbers are created when
    /// a new virtual disk is created and returned in a reference parameter to CreateDevice
    /// method. This overload requests a DiskDevice object without read or write access, that
    /// can only be used to query metadata such as size, geometry, SCSI address etc.
    /// </summary>
    public DiskDevice OpenDevice(uint DeviceNumber)
    {
        try
        {
            var device_name = GetDeviceName(DeviceNumber);

            return device_name is null
                ? throw new DriveNotFoundException($"No drive found for device number {DeviceNumber:X6}")
                : new DiskDevice($@"\\?\{device_name}");
        }
        catch (Exception ex)
        when (ex is not DriveNotFoundException)
        {
            throw new DriveNotFoundException($"Device {DeviceNumber:X6} is not ready", ex);
        }
    }

    /// <summary>
    /// Returns a PhysicalDrive or CdRom device name for specified device number. Device numbers
    /// are created when a new virtual disk is created and returned in a reference parameter to
    /// CreateDevice method or as a return value from CreateDeviceAsync method.
    /// </summary>
    public string? GetDeviceName(uint DeviceNumber)
    {
        try
        {
            var raw_device = GetRawDeviceName(DeviceNumber);

            return raw_device is null ? null : NativeFileIO.GetPhysicalDriveNameForNtDevice(raw_device);
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"Error getting device name for device number {DeviceNumber}: {ex.JoinMessages()}");
            return null;
        }
    }

    /// <summary>
    /// Returns an NT device path to the physical device object that SCSI port driver has created for a mounted device.
    /// This device path can be used even if there is no functional driver attached to the device stack.
    /// </summary>
    public string? GetRawDeviceName(uint DeviceNumber)
        => API.EnumeratePhysicalDeviceObjectPaths(DeviceInstance, DeviceNumber).FirstOrDefault();

    /// <summary>
    /// Returns a PnP registry property for the device object that SCSI port driver has created for a mounted device.
    /// </summary>
    public IEnumerable<string> GetPnPDeviceName(uint DeviceNumber, CmDevNodeRegistryProperty prop)
        => API.EnumerateDeviceProperty(DeviceInstance, DeviceNumber, prop);
}