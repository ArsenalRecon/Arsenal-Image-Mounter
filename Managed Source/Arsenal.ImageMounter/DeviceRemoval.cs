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
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;

namespace Arsenal.ImageMounter;

/// <summary>Identifies the operation that blocked preparation for safe removal.</summary>
public enum DeviceRemovalRetryReason
{
    /// <summary>FSCTL_LOCK_VOLUME returned ERROR_ACCESS_DENIED.</summary>
    VolumeLockDenied,

    /// <summary>The adapter assignment still matched but Windows no longer listed its drive name.</summary>
    DeviceNameUnavailable
}

/// <summary>
/// A safe removal attempt stopped during volume preparation, before explicit dismount,
/// offline or removal. All preparation handles have been released. The cause may persist.
/// </summary>
public sealed class DeviceRemovalPreparationException : IOException
{
    internal DeviceRemovalPreparationException(DeviceRemovalRetryReason reason, string volumeName, Exception error,
                                               DeviceRemovalTarget target)
        : base($"Cannot prepare volume {volumeName} for safe removal.", error)
    {
        Reason = reason;
        VolumeName = volumeName;
        Target = target;
    }

    /// <summary>Gets the failed operation and condition. The original error is in <see cref="Exception.InnerException"/>.</summary>
    public DeviceRemovalRetryReason Reason { get; }

    /// <summary>Gets the volume being prepared when the operation failed.</summary>
    public string VolumeName { get; }

    /// <summary>Gets the original selection for <see cref="ScsiAdapter.RetryDeviceRemoval"/>.</summary>
    public DeviceRemovalTarget Target { get; }
}

/// <summary>
/// Identifies the original disk and volumes for one subsequent removal attempt.
/// This object holds no handles. Keep the backing service alive until removal completes.
/// The assignment generation is process-local. The driver cannot atomically compare
/// identity and remove a disk across processes.
/// </summary>
public sealed class DeviceRemovalTarget
{
    private readonly Dictionary<string, DiskExtent[]> volumes;
    private int used;

    internal DeviceRemovalTarget(AdapterAssignments.Assignment assignment, RemovalDisk disk,
                                 IReadOnlyDictionary<string, DiskExtent[]> membership)
    {
        Assignment = assignment;
        Disk = disk;
        volumes = membership.ToDictionary(pair => pair.Key, pair => pair.Value.ToArray(), StringComparer.OrdinalIgnoreCase);
    }

    /// <summary>Gets the adapter device number for comparison with the caller's selection.</summary>
    public uint DeviceNumber => Assignment.Reply.DeviceNumber;

    internal AdapterAssignments.Assignment Assignment { get; }
    internal RemovalDisk Disk { get; }

    internal void BeginAttempt(AdapterAssignments adapter)
    {
        if (!Assignment.BelongsTo(adapter))
        {
            throw new InvalidOperationException("The selected disk belongs to another adapter.");
        }

        // A failed remove command may already have reached the driver.
        if (Interlocked.Exchange(ref used, 1) != 0)
        {
            throw new InvalidOperationException("This removal target has already been used.");
        }
    }

    internal void VerifyVolumes(IReadOnlyDictionary<string, DiskExtent[]> current)
    {
        if (volumes.Count != current.Count
            || !DeviceRemoval.ContainsVolumes(current, volumes))
        {
            throw new IOException($"Volume membership changed on device {DeviceNumber:X6}.");
        }
    }
}

internal enum RemovalState
{
    Writable,
    ReadOnly,
    Offline,
    Locked,
    Unmounted,
    Raw
}

internal readonly record struct RemovalDisk(SCSI_ADDRESS Address, uint Number, DeviceType Type, string? Serial, bool Writable);

/// <summary>Coordinates adapter removal while the caller owns the backing service.</summary>
internal abstract class DeviceRemoval
{
    protected abstract AdapterAssignments Assignments { get; }
    protected abstract DeviceProperties? Query(uint number);
    protected abstract RemovalDisk Inspect(uint number);
    protected abstract IReadOnlyDictionary<string, DiskExtent[]> Snapshot(RemovalDisk disk);
    protected abstract SafeFileHandle OpenVolume(string name, FileAccess access);
    protected abstract DiskExtent[] Extents(SafeFileHandle volume);
    protected abstract RemovalState State(SafeFileHandle volume, bool fileSystem);
    protected abstract void Flush(SafeFileHandle volume);
    protected abstract void Lock(SafeFileHandle volume);
    protected abstract void Dismount(SafeFileHandle volume);
    protected abstract void SetOffline(SafeFileHandle volume, bool offline);
    protected abstract void Remove(uint number);

    // Only a completed search with no matching child means the drive name is missing.
    // OpenDevice also wraps failed opens and queries in DriveNotFoundException.
    private sealed class MissingDriveNameException(uint number)
        : DriveNotFoundException($"No drive found for device number {number:X6}");

    private sealed class ChildNotPresentException(string message, Win32Exception error) : IOException(message, error);

    internal static string ResolveDevicePath(uint number, IEnumerable<uint> children,
                                             Func<uint, (string Path, SCSI_ADDRESS Address)> identify)
    {
        List<(uint Child, Exception Error)>? failures = null;
        foreach (var child in children)
        {
            try
            {
                var (path, address) = identify(child);
                if (address.DWordDeviceNumber == number)
                {
                    return path;
                }
            }
            catch (Exception ex) when (ex is Win32Exception or IOException or UnauthorizedAccessException)
            {
                // A departing sibling need not prevent a positive match on another child.
                (failures ??= []).Add((child, ex));
            }
        }

        if (failures is null)
        {
            throw new MissingDriveNameException(number);
        }

        if (failures is [(var failedChild, var error)])
        {
            var message = $"Cannot identify child {failedChild} during lookup of device {number:X6}.";
            throw error is Win32Exception { NativeErrorCode: NativeConstants.ERROR_DEV_NOT_EXIST } missing
                ? new ChildNotPresentException(message, missing)
                : new IOException(message, error);
        }

        throw new IOException($"Incomplete device lookup for device number {number:X6}.",
                              new AggregateException(failures.Select(failure => failure.Error)));
    }

    internal sealed class PreparedVolumes : IDisposable
    {
        internal List<(string Name, DiskExtent[] Extents, SafeFileHandle Handle)> Locked { get; } = [];

        public void Dispose()
        {
            foreach (var volume in Locked)
            {
                volume.Handle.Dispose();
            }
        }
    }

    private void VerifyVolume(SafeFileHandle handle, DiskExtent[] expected)
    {
        if (!Extents(handle).SequenceEqual(expected))
        {
            throw new IOException("Volume extents changed during removal.");
        }
    }

    internal static bool ContainsVolumes(IReadOnlyDictionary<string, DiskExtent[]> current,
                                         IReadOnlyDictionary<string, DiskExtent[]> expected)
        => expected.All(pair => current.TryGetValue(pair.Key, out var extents) && pair.Value.SequenceEqual(extents));

    private static Dictionary<string, DiskExtent[]> ValidateVolumes(RemovalDisk disk,
                                                                    IReadOnlyDictionary<string, DiskExtent[]> snapshot)
    {
        var names = new Dictionary<string, DiskExtent[]>(StringComparer.OrdinalIgnoreCase);
        foreach (var entry in snapshot)
        {
            var name = entry.Key.TrimEnd('\\');
            var extents = entry.Value;
            if (extents.Length == 0 || extents.Any(e => e.DiskNumber != disk.Number || e.StartingOffset < 0
                || e.ExtentLength <= 0 || e.StartingOffset > long.MaxValue - e.ExtentLength))
            {
                throw new IOException($"Cannot establish exclusive ownership of volume {name}.");
            }

            if (names.TryGetValue(name, out var previous) && !previous.SequenceEqual(extents))
            {
                throw new IOException($"Inconsistent extents for volume {name}.");
            }

            names[name] = extents;
        }

        return names;
    }

    private Dictionary<string, DiskExtent[]> ReadVolumes(RemovalDisk disk, AdapterAssignments.Assignment? assignment = null)
    {
        try
        {
            return ValidateVolumes(disk, Snapshot(disk));
        }
        catch (IOException first) when (assignment is not null && !string.IsNullOrWhiteSpace(disk.Serial)
            && first is ChildNotPresentException or NativeFileIO.VolumeNotPresentException)
        {
            // Restart only this read, before opening any preparation handles.
            // Force confirmation and the initial disk lookup cannot enter this path.
            Trace.WriteLine($"Repeating volume discovery for device {disk.Address.DWordDeviceNumber:X6}. {first}");
            try
            {
                var observed = first is NativeFileIO.VolumeNotPresentException volume
                    ? ValidateVolumes(disk, volume.Observed) : null;
                VerifyDisk(assignment, disk);
                var current = ValidateVolumes(disk, Snapshot(disk));
                VerifyDisk(assignment, disk);
                if ((current.Count == 0) || (observed is not null && !ContainsVolumes(current, observed)))
                {
                    throw new IOException("Cannot confirm volume membership after incomplete discovery.");
                }

                return current;
            }
            catch (Exception failure) when (failure is not OperationCanceledException)
            {
                throw new IOException($"Cannot rediscover volumes on device {disk.Address.DWordDeviceNumber:X6}.",
                                      new AggregateException(first, failure));
            }
        }
    }

    internal PreparedVolumes AcquireVolumes(AdapterAssignments.Assignment assignment, RemovalDisk disk, Action verify,
                                            DeviceRemovalTarget? retry = null)
    {
        var prepared = new PreparedVolumes();
        if (!disk.Writable)
        {
            return prepared;
        }

        try
        {
            var names = ReadVolumes(disk, assignment);
            retry?.VerifyVolumes(names);
            foreach (var entry in names)
            {
                var name = entry.Key;
                DeviceRemovalPreparationException Failure(DeviceRemovalRetryReason reason, Exception error)
                    => new(reason, name, error, new(assignment, disk, names));

                try
                {
                    verify();
                    using (var probe = OpenVolume(name, 0))
                    {
                        VerifyVolume(probe, entry.Value);
                        if (State(probe, fileSystem: false) != RemovalState.Writable)
                        {
                            continue;
                        }
                    }

                    verify();
                    var handle = OpenVolume(name, FileAccess.ReadWrite);
                    try
                    {
                        VerifyVolume(handle, entry.Value);
                        if (State(handle, fileSystem: true) != RemovalState.Writable)
                        {
                            continue;
                        }

                        verify();
                        VerifyVolume(handle, entry.Value);
                        Flush(handle);
                        verify();
                        VerifyVolume(handle, entry.Value);
                        try
                        {
                            Lock(handle);
                        }
                        catch (Win32Exception ex) when (ex.NativeErrorCode == NativeConstants.ERROR_ACCESS_DENIED)
                        {
                            throw Failure(DeviceRemovalRetryReason.VolumeLockDenied, ex);
                        }

                        prepared.Locked.Add((name, entry.Value, handle));
                        handle = null;
                    }
                    finally
                    {
                        handle?.Dispose();
                    }
                }
                catch (MissingDriveNameException ex)
                {
                    throw Failure(DeviceRemovalRetryReason.DeviceNameUnavailable, ex);
                }
                catch (Exception ex) when (ex is not DeviceRemovalPreparationException)
                {
                    throw new IOException($"Cannot prepare volume {name} for safe removal.", ex);
                }
            }

            return prepared;
        }
        catch
        {
            prepared.Dispose();
            throw;
        }
    }

    internal void RemoveDeviceSafe(uint number)
    {
        if (Assignments.Capture(number, Query) is { } assignment)
        {
            RemoveAssigned(assignment, safe: true);
        }
    }

    internal void RemoveAllDevicesSafe(IEnumerable<uint> numbers)
    {
        // Capture every target before the first removal. Prepare one disk at a
        // time so one disk's locks cannot interfere with strict discovery on another.
        var targets = new List<(AdapterAssignments.Assignment Assignment, RemovalDisk Disk)>();
        var failures = new List<Exception>();
        foreach (var number in numbers.Distinct())
        {
            try
            {
                if (Assignments.Capture(number, Query) is { } assignment)
                {
                    targets.Add((assignment, Inspect(number)));
                }
            }
            catch (Exception ex)
            {
                failures.Add(ex);
            }
        }

        foreach (var target in targets)
        {
            try
            {
                RemoveSafely(target.Assignment, target.Disk);
            }
            catch (Exception ex)
            {
                failures.Add(ex);
            }
        }

        if (failures.Count != 0)
        {
            throw new AggregateException(failures);
        }
    }

    internal void RemoveAssigned(AdapterAssignments.Assignment assignment, bool safe)
    {
        if (!safe)
        {
            assignment.Rollback(Query, Remove);
        }
        else if (assignment.IsCurrent(Query))
        {
            RemoveSafely(assignment, Inspect(assignment.Reply.DeviceNumber));
        }
    }

    private void VerifyDisk(AdapterAssignments.Assignment assignment, RemovalDisk disk)
    {
        var number = assignment.Reply.DeviceNumber;
        if (!assignment.IsCurrent(Query) || Inspect(number) != disk)
        {
            throw new IOException($"Device {number:X6} disappeared or changed during removal.");
        }
    }

    internal void RetryDeviceRemoval(DeviceRemovalTarget target, bool force)
    {
        if (target is null)
        {
            throw new ArgumentNullException(nameof(target));
        }

        target.BeginAttempt(Assignments);
        if (!force)
        {
            RemoveSafely(target.Assignment, target.Disk, target);
            return;
        }

        // Force skips locking and dismounting, but a decision made before the
        // confirmation dialog cannot authorize removing a different disk.
        VerifyDisk(target.Assignment, target.Disk);
        target.VerifyVolumes(ReadVolumes(target.Disk));
        VerifyDisk(target.Assignment, target.Disk);
        target.Assignment.RemoveVerified(Query, Remove);
    }

    private void RemoveSafely(AdapterAssignments.Assignment assignment, RemovalDisk disk, DeviceRemovalTarget? retry = null)
    {
        var number = assignment.Reply.DeviceNumber;
        var ownershipConfirmed = false;
        void Verify()
        {
            ownershipConfirmed = false;
            VerifyDisk(assignment, disk);
            ownershipConfirmed = true;
        }

        Verify();
        var prepared = AcquireVolumes(assignment, disk, Verify, retry);
        var offlineCount = 0;
        try
        {
            using (prepared)
            {
                foreach (var volume in prepared.Locked)
                {
                    Verify();
                    VerifyVolume(volume.Handle, volume.Extents);
                    try
                    {
                        Dismount(volume.Handle);
                    }
                    catch (Exception ex)
                    {
                        throw new IOException($"Cannot dismount volume {volume.Name}.", ex);
                    }
                }

                foreach (var volume in prepared.Locked)
                {
                    Verify();
                    VerifyVolume(volume.Handle, volume.Extents);
                    try
                    {
                        SetOffline(volume.Handle, true);
                        offlineCount++;
                    }
                    catch (Exception ex)
                    {
                        throw new IOException($"Cannot take volume {volume.Name} offline.", ex);
                    }
                }
            }

            // Serialize the final generation check and the one remove request.
            // The driver has no cross-process compare-and-remove.
            Verify();
            ownershipConfirmed = false;
            assignment.RemoveVerified(Query, target =>
            {
                ownershipConfirmed = true;
                Remove(target);
            });
        }
        catch (Exception failure) when (offlineCount != 0)
        {
            var errors = new List<Exception> { failure };
            for (var i = offlineCount - 1; i >= 0; i--)
            {
                var volume = prepared.Locked[i];
                if (!ownershipConfirmed)
                {
                    errors.Add(new IOException($"Left volume {volume.Name} offline because device {number:X6} could not be verified."));
                    continue;
                }

                try
                {
                    Verify();
                    using (var probe = OpenVolume(volume.Name, 0))
                    {
                        VerifyVolume(probe, volume.Extents);
                        if (State(probe, fileSystem: false) != RemovalState.Offline)
                        {
                            continue;
                        }
                    }

                    Verify();
                    using var handle = OpenVolume(volume.Name, FileAccess.ReadWrite);
                    VerifyVolume(handle, volume.Extents);
                    Verify();
                    SetOffline(handle, false);
                }
                catch (Exception recovery)
                {
                    errors.Add(new IOException($"Cannot restore volume {volume.Name} on device {number:X6}.", recovery));
                }
            }

            if (errors.Count > 1)
            {
                throw new AggregateException(errors);
            }

            throw;
        }
    }
}