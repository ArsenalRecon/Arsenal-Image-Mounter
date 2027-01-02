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
using System.Runtime.ExceptionServices;
using System.Threading;

namespace Arsenal.ImageMounter;

/// <summary>
/// The repeated discovery scan could not read a volume's extents (Win32 433).
/// The first scan failed either reading the same extents or opening a child device
/// (Win32 55) before volume enumeration. No preparation or removal was submitted.
/// The caller may resume discovery once after a delay.
/// </summary>
public sealed class DeviceRemovalDiscoveryException : IOException
{
    internal DeviceRemovalDiscoveryException(Guid volumeId, DeviceRemovalDiscoveryTarget target)
        : base($"Cannot rediscover volumes on device {target.DeviceNumber:X6}.", target.Failures)
    {
        VolumeId = volumeId;
        Target = target;
    }

    /// <summary>Gets the volume whose disk membership could not be determined.</summary>
    public Guid VolumeId { get; }

    /// <summary>Gets the original selection for <see cref="ScsiAdapter.ResumeDeviceRemoval"/>.</summary>
    public DeviceRemovalDiscoveryTarget Target { get; }
}

/// <summary>
/// A single-use continuation for safe discovery. Retains no handles and cannot authorize force.
/// Keep the original selection and backing service alive. Assignment generations are process-local.
/// </summary>
public sealed class DeviceRemovalDiscoveryTarget
{
    private readonly Dictionary<string, DiskExtent[]> observed;
    private int used;

    internal DeviceRemovalDiscoveryTarget(AdapterAssignments.Assignment assignment, RemovalDisk disk,
        Dictionary<string, DiskExtent[]> observed, bool requiresOverlayConfirmation, AggregateException failures)
    {
        Assignment = assignment;
        Disk = disk;
        this.observed = observed;
        RequiresOverlayConfirmation = requiresOverlayConfirmation;
        Failures = failures;
    }

    /// <summary>Gets the adapter device number of the original selection.</summary>
    public uint DeviceNumber => Assignment.Reply.DeviceNumber;

    internal AdapterAssignments.Assignment Assignment { get; }
    internal RemovalDisk Disk { get; }
    internal bool RequiresOverlayConfirmation { get; }
    internal AggregateException Failures { get; }

    internal void BeginAttempt(AdapterAssignments adapter)
    {
        if (!Assignment.BelongsTo(adapter))
        {
            throw new InvalidOperationException("The selected disk belongs to another adapter.");
        }

        if (Interlocked.Exchange(ref used, 1) != 0)
        {
            throw new InvalidOperationException("Volume discovery has already been resumed.");
        }
    }

    internal void VerifyVolumes(IReadOnlyDictionary<string, DiskExtent[]> current)
    {
        if (current.Count == 0 || !DeviceRemoval.ContainsVolumes(current, observed))
        {
            throw new IOException($"Cannot confirm volume membership on device {DeviceNumber:X6}.");
        }
    }
}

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
    internal bool RequiresOverlayConfirmation { get; init; }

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

/// <summary>Outcome of a safe rollback attempt for an unpublished disk.</summary>
public enum DeviceRollbackResult
{
    /// <summary>The adapter or Windows disk identity is pending. No removal was attempted.</summary>
    DiscoveryPending,

    /// <summary>The original assignment is absent or superseded. No removal was attempted.</summary>
    NoLongerAssigned,

    /// <summary>Safe removal of the original assignment succeeded.</summary>
    Removed
}

/// <summary>
/// Identifies the original create request for <see cref="ScsiAdapter.RollbackDevice"/>.
/// Generation checks are process-local. The driver cannot atomically compare and remove across processes.
/// </summary>
public sealed class DeviceRollbackTarget
{
    private readonly AdapterAssignments.Assignment assignment;
    private int used;

    internal DeviceRollbackTarget(AdapterAssignments.Assignment assignment)
    {
        this.assignment = assignment;
    }

    /// <summary>Gets the adapter device number assigned to the failed mount.</summary>
    public uint DeviceNumber => assignment.Reply.DeviceNumber;

    internal AdapterAssignments.Assignment BeginAttempt(AdapterAssignments adapter)
    {
        if (!assignment.BelongsTo(adapter))
        {
            throw new InvalidOperationException("The selected disk belongs to another adapter.");
        }

        if (Interlocked.Exchange(ref used, 1) != 0)
        {
            throw new InvalidOperationException("This rollback target has already been used.");
        }

        return assignment;
    }

    internal void AllowDiscoveryRetry() => Volatile.Write(ref used, 0);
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

// A strict lookup identifies the child that supplied the path. This is
// context for one safe attempt, never a substitute for disk identity.
internal readonly record struct RemovalPath(uint Child, string NtPath);

/// <summary>Coordinates adapter removal while the caller owns the backing service.</summary>
internal abstract class DeviceRemoval
{
    protected abstract AdapterAssignments Assignments { get; }
    protected virtual IOverlayRemovalTransport? OverlayTransport => null;
    protected abstract DeviceProperties? Query(uint number);
    protected abstract RemovalDisk Inspect(uint number, out RemovalPath path, out RemovalState writeState);
    private RemovalDisk Inspect(uint number, out RemovalPath path) => Inspect(number, out path, out _);
    protected abstract IReadOnlyDictionary<string, DiskExtent[]> Snapshot(RemovalDisk disk, CancellationToken token);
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

    // Only the first strict inspection of an unpublished assignment may wait for discovery.
    internal static bool IsDiscoveryPending(IOException error)
        => error is MissingDriveNameException
            or NativeFileIO.RemovalChildOpenException { OpenError: NativeConstants.ERROR_NO_SUCH_DEVICE };

    internal static RemovalPath ResolveDevicePath(uint number, IEnumerable<uint> children,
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
                    return new(child, path);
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
            if (error is NativeFileIO.RemovalChildFailure failure && failure.Child == failedChild)
            {
                ExceptionDispatchInfo.Capture(error).Throw();
            }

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

        internal List<(string Name, DiskExtent[] Extents)> Unmounted { get; } = [];

        private bool rechecked;

        // Shared by all volumes of this attempt. Both observations are from
        // successful assignment and disk checks on the same adapter.
        internal bool TryBeginRecheck(RemovalDisk disk, RemovalPath original, RemovalPath beforeFlush,
                                      NativeFileIO.RemovalChildFailure failure)
        {
            if (rechecked || !failure.Disappeared || string.IsNullOrWhiteSpace(disk.Serial)
                || original.Child == 0 || string.IsNullOrWhiteSpace(original.NtPath) || beforeFlush != original
                || failure.Child == 0 || failure.Child == original.Child)
            {
                return false;
            }

            rechecked = true;
            return true;
        }

        public void Dispose()
        {
            foreach (var volume in Locked)
            {
                volume.Handle.Dispose();
            }
        }
    }

    private RemovalState ProbeVolume(string name, DiskExtent[] extents)
    {
        using var probe = OpenVolume(name, 0);
        VerifyVolume(probe, extents);
        return State(probe, fileSystem: false);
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
                                                                    IReadOnlyDictionary<string, DiskExtent[]> snapshot,
                                                                    Dictionary<string, DiskExtent[]>? names = null)
    {
        names ??= new(StringComparer.OrdinalIgnoreCase);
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

    private Dictionary<string, DiskExtent[]> ReadVolumes(RemovalDisk disk, AdapterAssignments.Assignment? assignment = null,
                                                         bool allowDiscoveryRetry = false, CancellationToken token = default)
    {
        try
        {
            return ValidateVolumes(disk, Snapshot(disk, token));
        }
        catch (IOException first) when (assignment is not null && !string.IsNullOrWhiteSpace(disk.Serial)
            && first is ChildNotPresentException or NativeFileIO.VolumeNotPresentException
                or NativeFileIO.RemovalChildOpenException { OpenError: NativeConstants.ERROR_DEV_NOT_EXIST }
                or NativeFileIO.RemovalChildException { ScsiAddressError: NativeConstants.ERROR_DEV_NOT_EXIST })
        {
            // Restart only this read, before opening any preparation handles.
            // Force confirmation and the initial disk lookup cannot enter this path.
            Trace.WriteLine($"Repeating volume discovery for device {disk.Address.DWordDeviceNumber:X6}. {first}");
            try
            {
                return RepeatDiscovery(assignment, disk, first, allowDiscoveryRetry, token);
            }
            catch (Exception failure) when (failure is not (OperationCanceledException or DeviceRemovalDiscoveryException))
            {
                throw new IOException($"Cannot rediscover volumes on device {disk.Address.DWordDeviceNumber:X6}.",
                                      new AggregateException(first, failure));
            }
        }
    }

    // A child open fails before volume enumeration. Only the repeated scan can
    // identify a volume in this case, and the child need not belong to it.
    internal static bool IsRetryableDiscoveryPair(Exception first, Exception second)
    {
        if (second is not NativeFileIO.VolumeNotPresentException
            {
                Operation: NativeFileIO.VolumeDiscoveryOperation.ReadExtents,
                VolumeId: not null,
                InnerException: Win32Exception { NativeErrorCode: NativeConstants.ERROR_NO_SUCH_DEVICE }
            } missing)
        {
            return false;
        }

        return first switch
        {
            NativeFileIO.RemovalChildOpenException child => child.OpenError == NativeConstants.ERROR_DEV_NOT_EXIST,
            NativeFileIO.VolumeNotPresentException { InnerException: Win32Exception error } previous
                => error.NativeErrorCode == NativeConstants.ERROR_NO_SUCH_DEVICE && missing.RepeatsExtentFailure(previous),
            _ => false
        };
    }

    private Dictionary<string, DiskExtent[]> RepeatDiscovery(AdapterAssignments.Assignment assignment, RemovalDisk disk,
                                                             IOException first, bool allowDiscoveryRetry, CancellationToken token)
    {
        var observed = first is NativeFileIO.VolumeNotPresentException volume
            ? ValidateVolumes(disk, volume.Observed) : null;
        _ = VerifyDisk(assignment, disk);
        IReadOnlyDictionary<string, DiskExtent[]> snapshot;
        try
        {
            snapshot = Snapshot(disk, token);
        }
        catch (NativeFileIO.VolumeNotPresentException second) when (IsRetryableDiscoveryPair(first, second))
        {
            Trace.WriteLine(first is NativeFileIO.RemovalChildOpenException child
                ? $"Opening child {child.Child} failed (55), then reading volume {second.VolumeId:B} "
                    + $"extents failed (433) for device {disk.Address.DWordDeviceNumber:X6}."
                : $"Repeated failure reading volume {second.VolumeId:B} extents for device {disk.Address.DWordDeviceNumber:X6}.");
            if (!allowDiscoveryRetry || second.VolumeId is not { } id)
            {
                throw;
            }

            // Retain both partial scans. Only the second has observations after a child open failure.
            token.ThrowIfCancellationRequested();
            try
            {
                observed = ValidateVolumes(disk, second.Observed, observed);
                _ = VerifyDisk(assignment, disk);
            }
            catch (Exception error) when (error is not OperationCanceledException)
            {
                throw new AggregateException(second, error);
            }

            token.ThrowIfCancellationRequested();
            throw new DeviceRemovalDiscoveryException(id, new(assignment, disk, observed, OverlayTransport is not null,
                                                               new AggregateException(first, second)));
        }

        var current = ValidateVolumes(disk, snapshot);
        _ = VerifyDisk(assignment, disk);
        if ((current.Count == 0) || (observed is not null && !ContainsVolumes(current, observed)))
        {
            throw new IOException("Cannot confirm volume membership after incomplete discovery.");
        }

        return current;
    }

    private void RecheckBeforeLock(AdapterAssignments.Assignment assignment, RemovalDisk disk, RemovalPath original,
                                   SafeFileHandle handle, DiskExtent[] extents, NativeFileIO.RemovalChildFailure first)
    {
        var number = assignment.Reply.DeviceNumber;
        Trace.WriteLine($"Rechecking device {number:X6}, target child {original.Child} after flush. {first}");
        try
        {
            // Inspect starts a new strict walk at the adapter. A child number
            // can be reused, so require the entire identity on both sides.
            if (!assignment.IsCurrentOnce(Query) || Inspect(number, out var current) != disk
                || current != original || !assignment.IsCurrentOnce(Query))
            {
                throw new IOException($"Device {number:X6} disappeared or changed during the post-flush recheck.");
            }

            VerifyVolume(handle, extents);
        }
        catch (Exception failure)
        {
            // Even a missing name on this walk is inconclusive. Keep both
            // causes without issuing a target for another attempt or force.
            Trace.WriteLine($"Post-flush recheck of device {number:X6} failed. {failure}");
            throw new AggregateException(first, failure);
        }

        Trace.WriteLine($"Post-flush recheck of device {number:X6} succeeded.");
    }

    internal PreparedVolumes AcquireVolumes(AdapterAssignments.Assignment assignment, RemovalDisk disk,
                                            Func<RemovalPath> verify, DeviceRemovalTarget? retry = null,
                                            bool allowDiscoveryRetry = false, CancellationToken token = default,
                                            Dictionary<string, DiskExtent[]>? resumed = null)
    {
        var original = verify();
        var prepared = new PreparedVolumes();
        if (!disk.Writable)
        {
            return prepared;
        }

        try
        {
            var names = resumed ?? ReadVolumes(disk, assignment, allowDiscoveryRetry, token);
            token.ThrowIfCancellationRequested();
            retry?.VerifyVolumes(names);

            void VerifyBeforeLock(RemovalPath beforeFlush, SafeFileHandle handle, DiskExtent[] extents)
            {
                try
                {
                    _ = verify();
                }
                catch (NativeFileIO.RemovalChildFailure failure)
                    when (prepared.TryBeginRecheck(disk, original, beforeFlush, failure))
                {
                    RecheckBeforeLock(assignment, disk, original, handle, extents, failure);
                    return;
                }

                VerifyVolume(handle, extents);
            }

            void PrepareVolume(string name, DiskExtent[] extents, bool recheck)
            {
                void Report(string message)
                    => Trace.WriteLine($"Safe removal {assignment.Reply.DeviceNumber:X6}, {(retry is null ? "initial" : "retry")}, "
                        + $"volume {name}, {message}.");

                DeviceRemovalPreparationException Failure(DeviceRemovalRetryReason reason, Exception error)
                    => new(reason, name, error, new(assignment, disk, names) { RequiresOverlayConfirmation = OverlayTransport is not null });

                try
                {
                    _ = verify();
                    var state = ProbeVolume(name, extents);
                    if (state == RemovalState.Unmounted)
                    {
                        prepared.Unmounted.Add((name, extents));
                        Report(recheck ? "still unmounted at recheck" : "skipped as unmounted");
                    }
                    else if (recheck)
                    {
                        Report($"mount recheck returned {state}");
                    }

                    if (state != RemovalState.Writable)
                    {
                        return;
                    }

                    _ = verify();
                    var handle = OpenVolume(name, FileAccess.ReadWrite);
                    try
                    {
                        VerifyVolume(handle, extents);
                        var fileSystem = State(handle, fileSystem: true);
                        if (fileSystem != RemovalState.Writable)
                        {
                            if (recheck)
                            {
                                Report($"file system excluded after recheck ({fileSystem})");
                            }

                            return;
                        }

                        var beforeFlush = verify();
                        VerifyVolume(handle, extents);
                        Flush(handle);
                        VerifyBeforeLock(beforeFlush, handle, extents);
                        try
                        {
                            Lock(handle);
                        }
                        catch (Win32Exception ex) when (ex.NativeErrorCode == NativeConstants.ERROR_ACCESS_DENIED)
                        {
                            if (recheck)
                            {
                                Report("lock denied after recheck");
                            }

                            throw Failure(DeviceRemovalRetryReason.VolumeLockDenied, ex);
                        }

                        prepared.Locked.Add((name, extents, handle));
                        handle = null;
                        if (recheck)
                        {
                            Report("locked after recheck");
                        }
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

            foreach (var entry in names)
            {
                PrepareVolume(entry.Key, entry.Value, recheck: false);
            }

            // A volume can mount while another lock is pending. Take one
            // snapshot so a still-unmounted volume cannot extend this pass.
            if (prepared.Unmounted.Count != 0)
            {
                var skipped = prepared.Unmounted.ToArray();
                prepared.Unmounted.Clear();
                foreach (var (name, extents) in skipped)
                {
                    PrepareVolume(name, extents, recheck: true);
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

    private static OverlayPersistenceException MissingTarget(uint number)
        => new OverlayPersistenceException($"Cannot confirm removal of missing or replaced device {number:X6}.")
            .ForAttempt(number, null);

    private AdapterAssignments.Assignment? CaptureForRemoval(uint number)
    {
        var assignment = Assignments.Capture(number, Query);
        // Legacy safe removal is idempotent. A missing LUN cannot supply a save or acceptance receipt.
        return assignment is null && OverlayTransport is not null ? throw MissingTarget(number) : assignment;
    }

    internal void RemoveDeviceSafe(uint number, CancellationToken token = default, bool allowDiscoveryRetry = false)
    {
        token.ThrowIfCancellationRequested();
        if (CaptureForRemoval(number) is { } assignment)
        {
            RemoveAssigned(assignment, safe: true, token, allowDiscoveryRetry);
        }
    }

    internal void RemoveAllDevicesSafe(IEnumerable<uint> numbers, CancellationToken token = default)
    {
        // Capture every target before the first removal. Prepare one disk at a
        // time so one disk's locks cannot interfere with strict discovery on another.
        var targets = new List<(AdapterAssignments.Assignment Assignment, RemovalDisk Disk)>();
        var failures = new List<Exception>();
        void CheckCancellation()
        {
            if (token.IsCancellationRequested)
            {
                if (failures.Count == 0)
                {
                    token.ThrowIfCancellationRequested();
                }

                failures.Add(new OperationCanceledException(token));
                throw new AggregateException(failures);
            }
        }

        foreach (var number in numbers.Distinct())
        {
            CheckCancellation();
            try
            {
                if (CaptureForRemoval(number) is { } assignment)
                {
                    targets.Add((assignment, Inspect(number, out _)));
                }
            }
            catch (Exception ex)
            {
                failures.Add(ex);
            }
        }

        foreach (var target in targets)
        {
            CheckCancellation();
            try
            {
                RemoveSafely(target.Assignment, target.Disk, token: token);
            }
            catch (OperationCanceledException) when (token.IsCancellationRequested && failures.Count == 0)
            {
                throw;
            }
            catch (Exception ex)
            {
                failures.Add(ex);
                if (token.IsCancellationRequested)
                {
                    // Preserve rollback failures and stop before touching any more disks.
                    break;
                }
            }
        }

        if (failures.Count != 0)
        {
            throw new AggregateException(failures);
        }
    }

    internal DeviceRollbackResult RollbackDevice(DeviceRollbackTarget target, out IOException? discoveryError)
    {
        if (target is null)
        {
            throw new ArgumentNullException(nameof(target));
        }

        discoveryError = null;
        var assignment = target.BeginAttempt(Assignments);
        var current = assignment.CheckCurrentOnce(Query);
        if (current is false)
        {
            return DeviceRollbackResult.NoLongerAssigned;
        }

        if (current is null)
        {
            discoveryError = new IOException($"Incomplete adapter response for device {target.DeviceNumber:X6}.");
            target.AllowDiscoveryRetry();
            return DeviceRollbackResult.DiscoveryPending;
        }

        RemovalDisk disk;
        try
        {
            disk = Inspect(target.DeviceNumber, out _);
        }
        catch (IOException error) when (IsDiscoveryPending(error))
        {
            discoveryError = error;
            target.AllowDiscoveryRetry();
            return DeviceRollbackResult.DiscoveryPending;
        }

        // No later discovery failure can authorize repeating preparation or the remove request.
        RemoveSafely(assignment, disk);
        return DeviceRollbackResult.Removed;
    }

    internal void RemoveAssigned(AdapterAssignments.Assignment assignment, bool safe, CancellationToken token = default,
                                 bool allowDiscoveryRetry = false)
    {
        if (!safe)
        {
            assignment.Rollback(Query, Remove);
        }
        else if (assignment.IsCurrent(Query))
        {
            RemoveSafely(assignment, Inspect(assignment.Reply.DeviceNumber, out _), token: token,
                         allowDiscoveryRetry: allowDiscoveryRetry);
        }
        else if (OverlayTransport is not null && assignment.Reply.Flags.HasFlag(DeviceFlags.WriteOverlay))
        {
            throw MissingTarget(assignment.Reply.DeviceNumber);
        }
    }

    private (RemovalPath Path, RemovalState WriteState) VerifyDisk(AdapterAssignments.Assignment assignment,
                                                                 RemovalDisk disk, bool prepared = false)
    {
        var number = assignment.Reply.DeviceNumber;
        // A prepared filter rejects writes on the same disk. Require actual write
        // protection on this open. A locked disk also reports Writable == false.
        var expected = prepared ? disk with { Writable = false } : disk;
        if (!assignment.IsCurrent(Query) || Inspect(number, out var path, out var writeState) != expected
            || (prepared && writeState != RemovalState.ReadOnly))
        {
            throw new IOException($"Device {number:X6} disappeared or changed during removal.");
        }

        return (path, writeState);
    }

    internal void ResumeDeviceRemoval(DeviceRemovalDiscoveryTarget target, CancellationToken token = default)
    {
        if (target is null)
        {
            throw new ArgumentNullException(nameof(target));
        }

        target.BeginAttempt(Assignments);
        Dictionary<string, DiskExtent[]> current;
        try
        {
            token.ThrowIfCancellationRequested();
            if (target.RequiresOverlayConfirmation && OverlayTransport is null)
            {
                throw new InvalidOperationException("The original safe attempt requires overlay confirmation.");
            }

            _ = VerifyDisk(target.Assignment, target.Disk);
            // No assignment argument here. Resume gets exactly one complete scan.
            current = ReadVolumes(target.Disk, token: token);
            _ = VerifyDisk(target.Assignment, target.Disk);
            target.VerifyVolumes(current);
            token.ThrowIfCancellationRequested();
        }
        catch (Exception error) when (error is not OperationCanceledException)
        {
            throw new IOException($"Cannot resume volume discovery on device {target.DeviceNumber:X6}.",
                                  new AggregateException(target.Failures.InnerExceptions.Append(error)));
        }

        // From here on normal preparation, lock retry and overlay errors must remain directly visible.
        RemoveSafely(target.Assignment, target.Disk, token: token, resumed: current);
    }

    internal void RetryDeviceRemoval(DeviceRemovalTarget target, bool force)
    {
        if (target is null)
        {
            throw new ArgumentNullException(nameof(target));
        }

        if (!force && target.RequiresOverlayConfirmation && OverlayTransport is null)
        {
            throw new InvalidOperationException("The original safe attempt requires overlay confirmation.");
        }

        target.BeginAttempt(Assignments);
        if (!force)
        {
            RemoveSafely(target.Assignment, target.Disk, target);
            return;
        }

        // Force skips locking and dismounting, but a decision made before the
        // confirmation dialog cannot authorize removing a different disk.
        _ = VerifyDisk(target.Assignment, target.Disk);
        target.VerifyVolumes(ReadVolumes(target.Disk));
        _ = VerifyDisk(target.Assignment, target.Disk);
        target.Assignment.RemoveVerified(Query, Remove);
    }

    private void RemoveSafely(AdapterAssignments.Assignment assignment, RemovalDisk disk, DeviceRemovalTarget? retry = null,
                              CancellationToken token = default, bool allowDiscoveryRetry = false,
                              Dictionary<string, DiskExtent[]>? resumed = null)
    {
        token.ThrowIfCancellationRequested();
        (RemovalPath Path, RemovalState WriteState) inspection = default;
        (RemovalPath Path, RemovalState WriteState)? beforeSave = null;
        var number = assignment.Reply.DeviceNumber;
        var ownershipConfirmed = false;
        RemovalPath Verify(bool requireProtection = false)
        {
            ownershipConfirmed = false;
            inspection = VerifyDisk(assignment, disk, requireProtection);
            if (beforeSave is { } original && (inspection.Path != original.Path
                || (!requireProtection && inspection.WriteState != original.WriteState)))
            {
                throw new IOException($"Device path or write state changed after overlay preparation for device {number:X6}.");
            }

            ownershipConfirmed = true;
            return inspection.Path;
        }

        var discoveryToken = allowDiscoveryRetry || resumed is not null ? token : default;
        var prepared = AcquireVolumes(assignment, disk, () => Verify(), retry, allowDiscoveryRetry, discoveryToken, resumed);
        var offlineCount = 0;
        OverlayRemovalOperation? overlay = null;
        try
        {
            using (prepared)
            {
                token.ThrowIfCancellationRequested();
                foreach (var volume in prepared.Locked)
                {
                    _ = Verify();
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
                    _ = Verify();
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

            // No volume handles or assignment lock across the potentially slow save.
            // Raw disks also need a receipt, even when there were no volumes to lock.
            token.ThrowIfCancellationRequested();
            if (OverlayTransport is { } transport)
            {
                overlay = OverlayRemovalOperation.Prepare(transport, assignment, (disk, inspection.Path));
                if (overlay.SaveResult == OverlaySaveResult.Prepared)
                {
                    beforeSave = inspection;
                }
                else if (overlay.SaveResult != OverlaySaveResult.NotRequired)
                {
                    throw new OverlayPersistenceException($"Overlay confirmation for device {number:X6} is {overlay.SaveResult}.");
                }
            }

            token.ThrowIfCancellationRequested();

            // A skipped volume remains online and may have mounted during
            // dismount or offline. It is too late to acquire more locks.
            var requireProtection = overlay?.SaveResult == OverlaySaveResult.Prepared;
            foreach (var (name, extents) in prepared.Unmounted)
            {
                _ = Verify(requireProtection);
                RemovalState state;
                try
                {
                    state = ProbeVolume(name, extents);
                }
                catch (Exception ex)
                {
                    throw new IOException($"Cannot verify volume {name} before removing device {number:X6}.", ex);
                }

                Trace.WriteLine($"Safe removal {number:X6}, {(retry is null ? "initial" : "retry")}, "
                    + $"volume {name}, final mount check returned {state}.");
                if (state == RemovalState.Writable)
                {
                    throw new IOException($"Volume {name} mounted during removal of device {number:X6}.");
                }
            }

            // Serialize the final generation check and the one remove request.
            _ = Verify(requireProtection);
            ownershipConfirmed = false;
            assignment.RemoveVerified(Query, target =>
            {
                ownershipConfirmed = true;
                token.ThrowIfCancellationRequested();
                if (overlay?.SaveResult == OverlaySaveResult.Prepared)
                {
                    overlay.CommitVerified(target);
                }
                else
                {
                    Remove(target);
                }
            });
        }
        catch (Exception failure)
        {
            // Release the reservation before any volume is allowed to accept writes.
            // A closed handle alone is not proof that an uncertain COMMIT was withdrawn.
            overlay?.Dispose();
            if (failure is OverlayPersistenceException persistence)
            {
                _ = persistence.ForAttempt(number, overlay);
                ownershipConfirmed &= !persistence.IdentityChanged;
            }

            if (overlay?.RemovalResult == OverlayRemovalResult.Accepted)
            {
                throw;
            }

            var errors = new List<Exception> { failure };
            if (overlay?.SaveResult == OverlaySaveResult.Prepared && !overlay.AbortConfirmed)
            {
                errors.Add(overlay.AbortError ?? new OverlayPersistenceException("Overlay withdrawal was not confirmed."));
                ownershipConfirmed = false;
            }
            else if (overlay?.AbortConfirmed == true && ownershipConfirmed)
            {
                // Withdrawal ends write protection. Verify the original disk even without
                // volumes to restore. Never use an abort to regain lost ownership.
                try
                {
                    _ = Verify();
                }
                catch (Exception recovery)
                {
                    errors.Add(recovery);
                }
            }

            for (var i = offlineCount - 1; i >= 0; i--)
            {
                var volume = prepared.Locked[i];
                if (!ownershipConfirmed)
                {
                    errors.Add(new IOException($"Left volume {volume.Name} offline because safe recovery of device {number:X6} could not be verified."));
                    continue;
                }

                try
                {
                    _ = Verify();
                    if (ProbeVolume(volume.Name, volume.Extents) != RemovalState.Offline)
                    {
                        continue;
                    }

                    _ = Verify();
                    using var handle = OpenVolume(volume.Name, FileAccess.ReadWrite);
                    VerifyVolume(handle, volume.Extents);
                    _ = Verify();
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
        finally
        {
            overlay?.Dispose();
        }
    }
}