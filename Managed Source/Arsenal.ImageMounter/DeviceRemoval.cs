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
using System.IO;
using System.Linq;

namespace Arsenal.ImageMounter;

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

    internal PreparedVolumes AcquireVolumes(RemovalDisk disk, Action verify)
    {
        var prepared = new PreparedVolumes();
        if (!disk.Writable)
        {
            return prepared;
        }

        try
        {
            var names = new Dictionary<string, DiskExtent[]>(StringComparer.OrdinalIgnoreCase);
            foreach (var entry in Snapshot(disk))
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

            foreach (var entry in names)
            {
                var name = entry.Key;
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
                        Lock(handle);
                        prepared.Locked.Add((name, entry.Value, handle));
                        handle = null;
                    }
                    finally
                    {
                        handle?.Dispose();
                    }
                }
                catch (Exception ex)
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

    private void RemoveSafely(AdapterAssignments.Assignment assignment, RemovalDisk disk)
    {
        var number = assignment.Reply.DeviceNumber;
        var ownershipConfirmed = false;
        void Verify()
        {
            ownershipConfirmed = false;
            if (!assignment.IsCurrent(Query) || Inspect(number) != disk)
            {
                throw new IOException($"Device {number:X6} disappeared or changed during removal.");
            }

            ownershipConfirmed = true;
        }

        Verify();
        var prepared = AcquireVolumes(disk, Verify);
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