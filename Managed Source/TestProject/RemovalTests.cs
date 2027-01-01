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
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class RemovalTests
{
    private static DiskExtent[] Extent(uint number = 2, long offset = 4096)
    {
        var buffer = new byte[32];
        buffer[0] = 1;
        BitConverter.GetBytes(number).CopyTo(buffer, 8);
        BitConverter.GetBytes(offset).CopyTo(buffer, 16);
        BitConverter.GetBytes(8192L).CopyTo(buffer, 24);
        return NativeFileIO.ParseVolumeExtents(buffer);
    }

    internal sealed class Devices : DeviceRemoval
    {
        internal DeviceProperties Disk { get; init; } = new(7, 34 << 20, 4096, 0, DeviceFlags.TypeVM, null, null);
        internal IOverlayRemovalTransport? Transport { get; set; }
        protected override IOverlayRemovalTransport? OverlayTransport => Transport;
        internal AdapterAssignments Table { get; } = new();
        protected override AdapterAssignments Assignments => Table;
        internal Action<string>? OnOperation { get; set; }
        internal Action? OnInspect { get; set; }
        internal Func<uint, RemovalState, RemovalState>? WriteState { get; set; }
        internal Func<uint, DeviceProperties?>? Reply { get; set; }
        internal HashSet<string> Offline { get; } = [];
        private readonly Dictionary<string, SafeFileHandle> locks = [];
        internal List<string> Calls { get; } = [];
        internal string? Failure { get; set; }
        internal RemovalDisk Identity { get; set; } = new(new(1, 7), 2, DeviceType.Disk, "original", true);
        internal Dictionary<string, DiskExtent[]> Volumes { get; } = new() { [@"A\"] = Extent() };
        internal Dictionary<string, RemovalState> States { get; } = [];
        internal Dictionary<SafeFileHandle, string> Handles { get; } = [];
        internal Func<string, DiskExtent[]> ReadExtents { get; set; } = _ => Extent();
        internal Func<IReadOnlyDictionary<string, DiskExtent[]>>? Discover { get; set; }

        internal int Queries { get; private set; }

        protected override DeviceProperties? Query(uint number)
        {
            Queries++;
            if (Reply is not null)
            {
                return Reply(number);
            }

            return number == Disk.DeviceNumber ? Disk : new(number, Disk.DiskSize, 4096, 0, Disk.Flags, null, null);
        }

        internal RemovalPath Target { get; set; } = new(13, "pdo");
        internal int Inspections { get; private set; }

        protected override RemovalDisk Inspect(uint number, out RemovalPath path, out RemovalState writeState)
        {
            Inspections++;
            OnInspect?.Invoke();
            path = Target;
            var disk = number == Disk.DeviceNumber ? Identity : new(new(1, number), number, DeviceType.Disk, "other", false);
            var original = disk.Writable ? RemovalState.Writable : RemovalState.ReadOnly;
            writeState = WriteState?.Invoke(number, original) ?? original;
            return disk with { Writable = writeState == RemovalState.Writable };
        }

        internal RemovalDisk InspectDisk(uint number) => Inspect(number, out _, out _);

        protected override IReadOnlyDictionary<string, DiskExtent[]> Snapshot(RemovalDisk disk, CancellationToken token)
        {
            Assert.Equal(Identity, disk);
            Record("snapshot");
            return Discover?.Invoke() ?? Volumes;
        }

        protected override void Remove(uint number)
        {
            AssertClosed();
            Record($"remove {number}");
        }

        protected override SafeFileHandle OpenVolume(string name, FileAccess access)
        {
            Record($"{(access == 0 ? "probe" : "open")} {name}");
            var handle = new SafeFileHandle(new IntPtr(Handles.Count + 1), ownsHandle: false);
            Handles.Add(handle, name);
            return handle;
        }

        private void Record(string action)
        {
            Calls.Add(action);
            OnOperation?.Invoke(action);
            if (Failure == action)
            {
                throw new IOException(action);
            }
        }

        private string Name(SafeFileHandle volume)
        {
            Assert.False(volume.IsClosed);
            return Handles[volume];
        }

        protected override DiskExtent[] Extents(SafeFileHandle volume) => ReadExtents(Name(volume));

        protected override RemovalState State(SafeFileHandle volume, bool fileSystem)
        {
            var operation = $"{(fileSystem ? "filesystem" : "state")} {Name(volume)}";
            Record(operation);
            if (Offline.Contains(Name(volume)))
            {
                return RemovalState.Offline;
            }

            return States.TryGetValue(operation, out var state) ? state : RemovalState.Writable;
        }

        protected override void Flush(SafeFileHandle volume) => Record($"flush {Name(volume)}");

        protected override void Lock(SafeFileHandle volume)
        {
            var name = Name(volume);
            Record($"lock {name}");
            locks[name] = volume;
        }

        protected override void Dismount(SafeFileHandle volume)
        {
            var name = Name(volume);
            Assert.Same(locks[name], volume);
            Record($"dismount {name}");
        }

        protected override void SetOffline(SafeFileHandle volume, bool offline)
        {
            var name = Name(volume);
            if (offline)
            {
                Assert.Same(locks[name], volume);
                Record($"offline {name}");
                Assert.True(Offline.Add(name));
            }
            else
            {
                Assert.True(locks[name].IsClosed);
                Record($"online {name}");
                Assert.True(Offline.Remove(name));
            }
        }

        internal void RemoveSafely(bool assigned)
        {
            if (assigned)
            {
                RemoveAssigned(Table.Submit(() => Disk, default), safe: true);
            }
            else
            {
                RemoveDeviceSafe(Disk.DeviceNumber);
            }
        }

        internal DeviceRemovalTarget BlockRemoval(DeviceRemovalTarget? retry = null)
        {
            OnOperation = action =>
            {
                if (action == "lock A")
                {
                    throw new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);
                }
            };
            var error = Assert.Throws<DeviceRemovalPreparationException>(() =>
            {
                if (retry is null)
                {
                    RemoveDeviceSafe(Disk.DeviceNumber);
                }
                else
                {
                    RetryDeviceRemoval(retry, force: false);
                }
            });
            AssertClosed();
            OnOperation = null;
            Calls.Clear();
            return error.Target;
        }

        internal void AddSecondVolume()
        {
            Volumes["B"] = Extent(2, 16384);
            ReadExtents = name => name == "A" ? Extent() : Extent(2, 16384);
        }

        internal void AssertClosed() => Assert.All(Handles.Keys, handle => Assert.True(handle.IsClosed));

        internal PreparedVolumes Acquire()
            => AcquireVolumes(Table.Submit(() => Disk, default), Identity, () => Target);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void BothSafePathsLockEveryVolumeBeforeDismountThenOfflineAndRemove(bool assigned)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        devices.RemoveSafely(assigned);
        AssertTwoVolumeRemoval(devices);
    }

    private static void AssertTwoVolumeRemoval(Devices devices)
    {
        Assert.Equal([
            "snapshot", "probe A", "state A", "open A", "filesystem A", "flush A", "lock A",
            "probe B", "state B", "open B", "filesystem B", "flush B", "lock B",
            "dismount A", "dismount B", "offline A", "offline B", "remove 7"
        ], devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(false, DeviceRemovalRetryReason.VolumeLockDenied)]
    [InlineData(true, DeviceRemovalRetryReason.VolumeLockDenied)]
    [InlineData(false, DeviceRemovalRetryReason.DeviceNameUnavailable)]
    [InlineData(true, DeviceRemovalRetryReason.DeviceNameUnavailable)]
    public void PreparationFailureReleasesHandlesAndAllowsFreshSafeRetry(bool assigned, DeviceRemovalRetryReason reason)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        var denied = new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED, "localized message");
        devices.OnOperation = action =>
        {
            if (reason == DeviceRemovalRetryReason.DeviceNameUnavailable && action == "flush B")
            {
                devices.OnInspect = MissingName;
            }
            else if (action == "lock B")
            {
                throw denied;
            }
        };

        var error = Assert.Throws<DeviceRemovalPreparationException>(() => devices.RemoveSafely(assigned));
        Assert.Equal(reason, error.Reason);
        Assert.Equal("B", error.VolumeName);
        if (reason == DeviceRemovalRetryReason.VolumeLockDenied)
        {
            Assert.Same(denied, error.InnerException);
            Assert.Equal("lock B", devices.Calls.Last());
        }
        else
        {
            _ = Assert.IsAssignableFrom<DriveNotFoundException>(error.InnerException);
            Assert.Equal("flush B", devices.Calls.Last());
        }

        Assert.Single(devices.Calls, operation => operation == "lock A");
        Assert.Equal(4, devices.Handles.Count);
        devices.AssertClosed();

        Assert.Equal(7u, error.Target.DeviceNumber);
        devices.OnOperation = null;
        devices.OnInspect = null;
        devices.Calls.Clear();
        devices.RetryDeviceRemoval(error.Target, force: false);
        Assert.Equal(8, devices.Handles.Count);
        AssertTwoVolumeRemoval(devices);
    }

    [Theory]
    [InlineData(false, "gone")]
    [InlineData(true, "gone")]
    [InlineData(false, "generation")]
    [InlineData(true, "generation")]
    [InlineData(false, "serial")]
    [InlineData(true, "serial")]
    [InlineData(false, "port")]
    [InlineData(true, "storage")]
    [InlineData(false, "unknown")]
    [InlineData(true, "unknown")]
    public void RetryRejectsChangedOrUnverifiedDiskBeforeOpeningVolumes(bool force, string change)
    {
        var devices = new Devices();
        var target = devices.BlockRemoval();
        switch (change)
        {
            case "gone":
                devices.Reply = _ => null;
                break;
            case "generation":
                _ = devices.Table.Submit(() => devices.Disk, default);
                break;
            case "serial":
                devices.Identity = devices.Identity with { Serial = "replacement" };
                break;
            case "port":
                devices.Identity = devices.Identity with { Address = new(3, 7) };
                break;
            case "storage":
                devices.Identity = devices.Identity with { Number = 4 };
                break;
            case "unknown":
                devices.Reply = number => new(number, devices.Disk.DiskSize, 0, 0, devices.Disk.Flags, null, null);
                break;
        }

        Assert.Throws<IOException>(() => devices.RetryDeviceRemoval(target, force));
        Assert.Empty(devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(false, "added")]
    [InlineData(true, "added")]
    [InlineData(false, "missing")]
    [InlineData(true, "missing")]
    [InlineData(false, "moved")]
    [InlineData(true, "moved")]
    [InlineData(false, "incomplete")]
    [InlineData(true, "incomplete")]
    public void RetryChecksTheEntireOriginalVolumeSetBeforeMutating(bool force, string change)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        var target = devices.BlockRemoval();
        switch (change)
        {
            case "added":
                devices.Volumes["C"] = Extent(2, 28672);
                break;
            case "missing":
                _ = devices.Volumes.Remove("B");
                break;
            case "moved":
                devices.Volumes["B"][0] = Extent(2, 28672)[0];
                break;
            case "incomplete":
                devices.Failure = "snapshot";
                break;
        }

        Assert.Throws<IOException>(() => devices.RetryDeviceRemoval(target, force));
        Assert.Equal(["snapshot"], devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void RetryRejectsAnotherAdapterAndCannotResubmitAFailedRemoval()
    {
        var devices = new Devices();
        var target = devices.BlockRemoval();
        var other = new Devices();
        Assert.Throws<InvalidOperationException>(() => other.RetryDeviceRemoval(target, force: true));
        Assert.Empty(other.Calls);

        devices.Failure = "remove 7";
        Assert.Throws<IOException>(() => devices.RetryDeviceRemoval(target, force: false));
        Assert.Throws<InvalidOperationException>(() => devices.RetryDeviceRemoval(target, force: true));
        Assert.Single(devices.Calls, action => action == "remove 7");
        Assert.Empty(devices.Offline);
        devices.AssertClosed();
    }

    [Fact]
    public void RepeatedDenialYieldsAFreshTargetForConfirmedForceOnlyOnTheOriginal()
    {
        var devices = new Devices();
        var target = devices.BlockRemoval();
        var next = devices.BlockRemoval(target);
        Assert.NotSame(target, next);
        Assert.Throws<InvalidOperationException>(() => devices.RetryDeviceRemoval(target, force: true));
        devices.RetryDeviceRemoval(next, force: true);
        Assert.Equal(["snapshot", "remove 7"], devices.Calls);
        Assert.Throws<InvalidOperationException>(() => devices.RetryDeviceRemoval(next, force: true));
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void ReplacementDuringFreshDiscoveryCannotReachRemoval(bool force)
    {
        var devices = new Devices();
        var target = devices.BlockRemoval();
        devices.OnOperation = action =>
        {
            if (action == "snapshot")
            {
                _ = devices.Table.Submit(() => devices.Disk, default);
            }
        };

        Assert.Throws<IOException>(() => devices.RetryDeviceRemoval(target, force));
        Assert.Equal(["snapshot"], devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void RetryChecksGenerationAfterTheFinalDiskInspection(bool force)
    {
        var devices = new Devices();
        var target = devices.BlockRemoval();
        devices.OnOperation = action =>
        {
            if (action == (force ? "snapshot" : "offline A"))
            {
                devices.OnInspect = () => _ = devices.Table.Submit(() => devices.Disk, default);
            }
        };

        if (force)
        {
            Assert.Throws<IOException>(() => devices.RetryDeviceRemoval(target, force: true));
        }
        else
        {
            // The old disk was taken offline. Never try to bring its successor online.
            Assert.Throws<AggregateException>(() => devices.RetryDeviceRemoval(target, force: false));
            Assert.Equal("A", Assert.Single(devices.Offline));
        }

        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.DoesNotContain("online A", devices.Calls);
        devices.AssertClosed();
    }

    private static (string Path, SCSI_ADDRESS Address) QueryChild(uint child, uint status, int addressError,
                                                                 Win32Exception? openError = null)
    {
        SafeFileHandle Open(string path)
        {
            Assert.Equal(0u, status);
            Assert.Equal("pdo", path);
            return openError is null ? new(new IntPtr(1), ownsHandle: false) : throw openError;
        }

        SCSI_ADDRESS? ReadAddress(SafeFileHandle device, out int error)
        {
            Assert.False(device.IsClosed);
            error = addressError;
            return error == 0 ? new SCSI_ADDRESS(1, 7) : null;
        }

        return NativeFileIO.QueryRemovalDevice(child, status == 0 ? "pdo" : null, status, Open, ReadAddress);
    }

    [Theory]
    [InlineData(0xDu, 0, true)]
    [InlineData(0u, 55, true)]
    [InlineData(55u, 0, false)]
    [InlineData(0u, 0xD, false)]
    [InlineData(0u, NativeConstants.ERROR_ACCESS_DENIED, false)]
    public void ChildLookupPreservesTheFailedOperationAndStillAcceptsALaterMatch(uint status, int addressError, bool missing)
    {
        var visited = new List<uint>();
        (string, SCSI_ADDRESS) Identify(uint child)
        {
            visited.Add(child);
            return child == 12 ? QueryChild(child, status, addressError) : QueryChild(child, 0, 0);
        }

        var failure = Assert.Throws<NativeFileIO.RemovalChildException>(() => DeviceRemoval.ResolveDevicePath(7, [12u], Identify));
        Assert.Equal(12u, failure.Child);
        Assert.Equal(missing, failure.Disappeared);
        if (status != 0)
        {
            Assert.Equal(status, failure.PhysicalDeviceObjectStatus);
            Assert.Null(failure.ScsiAddressError);
            Assert.Null(failure.InnerException);
        }
        else
        {
            Assert.Null(failure.PhysicalDeviceObjectStatus);
            Assert.Equal(addressError, failure.ScsiAddressError);
            Assert.Equal(addressError, Assert.IsType<Win32Exception>(failure.InnerException).NativeErrorCode);
        }

        Assert.Equal([12u], visited);
        visited.Clear();
        Assert.Equal(new RemovalPath(13, "pdo"), DeviceRemoval.ResolveDevicePath(7, [12u, 13u, 14u], Identify));
        Assert.Equal([12u, 13u], visited);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void MultipleFailedChildrenCannotReportOneDisappearance(bool mixed)
    {
        var error = Assert.Throws<IOException>(() => DeviceRemoval.ResolveDevicePath(7, [12u, 13u], child =>
            child == 12 ? QueryChild(child, 0xD, 0) : QueryChild(child, 0, mixed ? NativeConstants.ERROR_ACCESS_DENIED : 55)));
        var failures = Assert.IsType<AggregateException>(error.InnerException).InnerExceptions;
        Assert.Equal([12u, 13u], failures.Select(failure => Assert.IsType<NativeFileIO.RemovalChildException>(failure).Child));
    }

    [Fact]
    public void ChildOpen55PreservesTheNodeAndDoesNotRequestRollbackDiscovery()
    {
        var error = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        (string, SCSI_ADDRESS) Identify(uint child)
        {
            return child == 12 ? QueryChild(child, 0, 0, error) : QueryChild(child, 0, 0);
        }

        var failure = Assert.Throws<NativeFileIO.RemovalChildOpenException>(() =>
            DeviceRemoval.ResolveDevicePath(7, [12u], Identify));
        Assert.Equal(12u, failure.Child);
        Assert.Same(error, failure.InnerException);
        Assert.False(DeviceRemoval.IsDiscoveryPending(failure));
        Assert.Equal(new RemovalPath(13, "pdo"), DeviceRemoval.ResolveDevicePath(7, [12u, 13u], Identify));
    }

    [Theory]
    [InlineData(true, false)]
    [InlineData(true, true)]
    [InlineData(false, false)]
    public void ChildOpen55OnlyRepeatsTheInitialSnapshotWithASerial(bool serial, bool persistent)
    {
        var devices = new Devices();
        if (!serial)
        {
            devices.Identity = devices.Identity with { Serial = null };
        }

        var first = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        var second = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        var scans = 0;
        devices.Discover = () =>
        {
            if (++scans == 1 || persistent)
            {
                _ = DeviceRemoval.ResolveDevicePath(7, [12u], child =>
                    QueryChild(child, 0, 0, scans == 1 ? first : second));
            }

            return devices.Volumes;
        };

        if (!serial)
        {
            var failure = Assert.Throws<NativeFileIO.RemovalChildOpenException>(() =>
                devices.RemoveDeviceSafe(7, allowDiscoveryRetry: true));
            Assert.Same(first, failure.InnerException);
            Assert.Equal(["snapshot"], devices.Calls);
        }
        else if (persistent)
        {
            var failure = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7, allowDiscoveryRetry: true));
            var causes = Assert.IsType<AggregateException>(failure.InnerException).InnerExceptions;
            Assert.Collection(causes,
                error => Assert.Same(first, Assert.IsType<NativeFileIO.RemovalChildOpenException>(error).InnerException),
                error => Assert.Same(second, Assert.IsType<NativeFileIO.RemovalChildOpenException>(error).InnerException));
            Assert.Equal(["snapshot", "snapshot"], devices.Calls);
        }
        else
        {
            devices.RemoveDeviceSafe(7, allowDiscoveryRetry: true);
            Assert.Equal(["snapshot", "snapshot", "probe A", "state A", "open A", "filesystem A",
                          "flush A", "lock A", "dismount A", "offline A", "remove 7"], devices.Calls);
        }

        devices.AssertClosed();
    }

    private static string CaptureTrace(Action action)
    {
        using var output = new StringWriter();
        using var listener = new TextWriterTraceListener(output);
        _ = Trace.Listeners.Add(listener);
        try
        {
            action();
        }
        finally
        {
            Trace.Listeners.Remove(listener);
        }

        return output.ToString();
    }

    [Fact]
    public void PersistentSiblingOpenFailureStopsAfterOneRecheck()
    {
        var devices = new Devices();
        var error = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        devices.OnOperation = operation =>
        {
            if (operation == "flush A")
            {
                devices.OnInspect = () => _ = DeviceRemoval.ResolveDevicePath(7, [12u], child =>
                    QueryChild(child, 0, 0, error));
            }
        };

        var log = CaptureTrace(() =>
        {
            var failure = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
            var causes = Assert.IsType<AggregateException>(failure.InnerException).InnerExceptions;
            Assert.Equal(2, causes.Count);
            Assert.NotSame(causes[0], causes[1]);
            Assert.All(causes, cause =>
                Assert.Same(error, Assert.IsType<NativeFileIO.RemovalChildOpenException>(cause).InnerException));
        });

        Assert.Contains("Post-flush recheck of device 000007 failed", log);
        Assert.Equal(7, devices.Inspections);
        Assert.Equal("flush A", devices.Calls.Last());
        devices.AssertClosed();
    }

    [Fact]
    public void CompletedChildSearchCanWaitForDiscoveryButStillAcceptsALaterMatch()
    {
        var openError = new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE);
        (string, SCSI_ADDRESS) Identify(uint child)
            => child switch
            {
                11 => ("other", new SCSI_ADDRESS(1, 8)),
                12 => QueryChild(child, 0, 0, openError),
                _ => QueryChild(child, 0, 0)
            };

        foreach (var children in new uint[][] { [], [11] })
        {
            var missing = Assert.ThrowsAny<DriveNotFoundException>(() => DeviceRemoval.ResolveDevicePath(7, children, Identify));
            Assert.True(DeviceRemoval.IsDiscoveryPending(missing));
        }

        var failure = Assert.Throws<NativeFileIO.RemovalChildOpenException>(() =>
            DeviceRemoval.ResolveDevicePath(7, [11u, 12u], Identify));
        Assert.Equal(12u, failure.Child);
        Assert.Same(openError, failure.InnerException);
        Assert.True(DeviceRemoval.IsDiscoveryPending(failure));
        Assert.Equal(new RemovalPath(13, "pdo"), DeviceRemoval.ResolveDevicePath(7, [11u, 12u, 13u], Identify));
    }

    [Fact]
    public void IncompleteOrAmbiguousLookupCannotRequestDiscoveryWait()
    {
        var missing = new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE);
        static IEnumerable<uint> Interrupted()
        {
            yield return 12;
            throw new IOException("Child enumeration failed.");
        }

        static void Reject(IEnumerable<uint> children, Func<uint, (string, SCSI_ADDRESS)> identify)
            => Assert.False(DeviceRemoval.IsDiscoveryPending(Assert.ThrowsAny<IOException>(() =>
                DeviceRemoval.ResolveDevicePath(7, children, identify))));

        Reject(Interrupted(), child => QueryChild(child, 0, 0, missing));
        Reject([12u, 13u], child => QueryChild(child, 0, 0, missing));
        Reject([12u, 13u], child => QueryChild(child, 0, 0, child == 12 ? missing : new Win32Exception(5)));
        Reject([12u], child => QueryChild(child, 0, 0, new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED)));
        Reject([12u], child => QueryChild(child, 0, NativeConstants.ERROR_NO_SUCH_DEVICE));
        Reject([12u], child => QueryChild(child, NativeConstants.ERROR_NO_SUCH_DEVICE, 0));
        Reject([12u], _ => throw missing);

        var gone = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        Reject(Interrupted(), child => QueryChild(child, 0, 0, gone));
        Reject([12u, 13u], child => QueryChild(child, 0, 0, gone));
        Reject([12u, 13u], child => QueryChild(child, 0, 0, child == 12 ? gone : missing));
        Reject([12u], _ => throw gone);
        Reject([12u], _ => throw new IOException("Unrelated lookup", gone));
        Assert.False(DeviceRemoval.IsDiscoveryPending(new DriveNotFoundException()));
    }

    [Theory]
    [InlineData(0xDu, 0, false)]
    [InlineData(0u, 55, true)]
    public void InitialSnapshotStillOnlyRepeatsForTheWin32ChildFailure(uint status, int addressError, bool repeat)
    {
        var devices = new Devices();
        devices.OnOperation = operation =>
        {
            if (operation == "snapshot" && devices.Calls.Count == 1)
            {
                _ = DeviceRemoval.ResolveDevicePath(7, [12u], child => QueryChild(child, status, addressError));
            }
        };

        if (repeat)
        {
            devices.RemoveDeviceSafe(7);
            Assert.Equal(2, devices.Calls.Count(action => action == "snapshot"));
            Assert.Contains("remove 7", devices.Calls);
        }
        else
        {
            Assert.Throws<NativeFileIO.RemovalChildException>(() => devices.RemoveDeviceSafe(7));
            Assert.Equal(["snapshot"], devices.Calls);
        }

        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true, 12u, 13u)]
    [InlineData(false, 13u, 12u)]
    public void RecheckBelongsToOneVerifiedChildAndOneAttempt(bool assigned, uint departing, uint target)
    {
        var devices = new Devices();
        var children = new[] { 11u, 12u, 13u };
        var original = DeviceRemoval.ResolveDevicePath(7, children, child =>
            child == target ? ("pdo", new SCSI_ADDRESS(1, 7)) : ("other", new SCSI_ADDRESS(1, 8)));
        Assert.Equal(target, original.Child);
        var failure = Assert.Throws<NativeFileIO.RemovalChildException>(() =>
            DeviceRemoval.ResolveDevicePath(7, [11u, departing], child =>
                child == departing ? QueryChild(child, 0xD, 0) : ("other", new SCSI_ADDRESS(1, 8))));

        using var prepared = new DeviceRemoval.PreparedVolumes();
        Assert.False(prepared.TryBeginRecheck(devices.Identity, default, default, failure));
        Assert.False(prepared.TryBeginRecheck(devices.Identity, original, original with { Child = 11 }, failure));
        Assert.False(prepared.TryBeginRecheck(devices.Identity, original, original with { NtPath = "changed" }, failure));
        Assert.False(prepared.TryBeginRecheck(devices.Identity with { Serial = " " }, original, original, failure));
        Assert.False(prepared.TryBeginRecheck(devices.Identity, original, original,
            new NativeFileIO.RemovalChildException(target, 0xD)));
        Assert.False(prepared.TryBeginRecheck(devices.Identity, original, original,
            new NativeFileIO.RemovalChildException(departing, 55u)));
        Assert.True(prepared.TryBeginRecheck(devices.Identity, original, original, failure));
        Assert.False(prepared.TryBeginRecheck(devices.Identity, original, original,
            new NativeFileIO.RemovalChildException(11, new Win32Exception(55))));

        devices.Target = original;
        devices.AddSecondVolume();
        devices.RemoveSafely(assigned);
        AssertTwoVolumeRemoval(devices);
        Assert.Equal(15, devices.Inspections);
        // By-number removal captures the assignment before the shared safe path.
        Assert.Equal(assigned ? 16 : 17, devices.Queries);
    }

    public static TheoryData<ChildFailure, string> OtherInspectionPhases => ChildFailuresAt(
        "snapshot", "probe A", "open A", "filesystem A", "lock A", "dismount A", "offline A");

    [Theory]
    [MemberData(nameof(OtherInspectionPhases))]
    public void DisappearingChildOutsideThePostFlushCheckCannotRepeatInspection(ChildFailure failure, string operation)
    {
        var devices = new Devices();
        var failures = 0;
        devices.OnOperation = action =>
        {
            if (action == operation)
            {
                devices.OnInspect = () =>
                {
                    failures++;
                    _ = DeviceRemoval.ResolveDevicePath(7, [12u], child => FailChild(child, failure));
                };
            }
        };

        var error = Record.Exception(() => devices.RemoveDeviceSafe(7));
        Assert.True(error is IOException or AggregateException);
        Assert.IsNotType<DeviceRemovalPreparationException>(error);
        Assert.Equal(1, failures);
        Assert.DoesNotContain("remove 7", devices.Calls);
        devices.AssertClosed();
    }

    public enum ChildFailure
    {
        Property,
        Open,
        Address
    }

    private static TheoryData<ChildFailure, string> ChildFailuresAt(params string[] cases)
    {
        var data = new TheoryData<ChildFailure, string>();
        foreach (var scenario in cases)
        {
            data.Add(ChildFailure.Property, scenario);
            data.Add(ChildFailure.Open, scenario);
            data.Add(ChildFailure.Address, scenario);
        }

        return data;
    }

    private static void AssertChildFailure(Exception? cause, ChildFailure failure, uint child)
    {
        var error = Assert.IsAssignableFrom<NativeFileIO.RemovalChildFailure>(cause);
        Assert.Equal(child, error.Child);
        switch (failure)
        {
            case ChildFailure.Open:
                Assert.Equal(55, Assert.IsType<NativeFileIO.RemovalChildOpenException>(error).OpenError);
                break;
            case ChildFailure.Address:
                Assert.Equal(55, Assert.IsType<NativeFileIO.RemovalChildException>(error).ScsiAddressError);
                break;
            case ChildFailure.Property:
                Assert.Equal(0xDu, Assert.IsType<NativeFileIO.RemovalChildException>(error).PhysicalDeviceObjectStatus);
                break;
        }
    }

    private static (string Path, SCSI_ADDRESS Address) FailChild(uint child, ChildFailure failure)
    {
        return failure switch
        {
            ChildFailure.Property => QueryChild(child, 0xD, 0),
            ChildFailure.Open => QueryChild(child, 0, 0, new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST)),
            ChildFailure.Address => QueryChild(child, 0, NativeConstants.ERROR_DEV_NOT_EXIST),
            _ => throw new ArgumentOutOfRangeException(nameof(failure))
        };
    }

    internal static void InterruptNextInspection(Devices devices, ChildFailure failure, Action? onFailure = null,
                                                 uint departing = 12)
    {
        devices.OnInspect = () =>
        {
            devices.OnInspect = null;
            onFailure?.Invoke();
            _ = DeviceRemoval.ResolveDevicePath(7, [departing], child => FailChild(child, failure));
        };
    }

    [Theory]
    [InlineData(true, ChildFailure.Property, "flush A")]
    [InlineData(true, ChildFailure.Address, "flush B")]
    [InlineData(false, ChildFailure.Property, "flush B")]
    [InlineData(false, ChildFailure.Address, "flush A")]
    [InlineData(true, ChildFailure.Open, "flush A")]
    [InlineData(true, ChildFailure.Open, "flush B")]
    [InlineData(false, ChildFailure.Open, "flush A")]
    [InlineData(false, ChildFailure.Open, "flush B")]
    public void OneFreshInspectionAfterFlushResumesAtTheSameLock(bool assigned, ChildFailure failure, string operation)
    {
        var target = assigned ? 13u : 12u;
        var departing = assigned ? 12u : 13u;
        var devices = new Devices { Target = new(target, "pdo") };
        devices.AddSecondVolume();
        devices.OnOperation = action =>
        {
            if (action == operation)
            {
                InterruptNextInspection(devices, failure, () =>
                {
                    var previous = devices.Queries;
                    devices.OnInspect = () =>
                    {
                        devices.OnInspect = null;
                        Assert.Equal(previous + 1, devices.Queries);
                        devices.Target = DeviceRemoval.ResolveDevicePath(7, [target], child => QueryChild(child, 0, 0));
                    };
                }, departing);
            }
        };

        var log = CaptureTrace(() => devices.RemoveSafely(assigned));
        Assert.Contains($"Rechecking device 000007, target child {target} after flush", log);
        Assert.Contains(failure switch
        {
            ChildFailure.Open => $"Cannot open child {departing} to query its SCSI address. Win32=55",
            ChildFailure.Address => $"Cannot query the SCSI address of child {departing}. Win32=55",
            _ => $"Cannot resolve the physical device object for child {departing}. CONFIGRET=0xD"
        }, log);
        Assert.Contains("Post-flush recheck of device 000007 succeeded", log);
        AssertTwoVolumeRemoval(devices);
        Assert.Equal(4, devices.Handles.Count);
        Assert.Equal(16, devices.Inspections);
        Assert.Equal(assigned ? 18 : 19, devices.Queries);
    }

    public static TheoryData<ChildFailure, string> RecheckChanges => ChildFailuresAt(
        "gone", "reused", "incomplete", "backing", "generation during inspection", "geometry during inspection",
        "incomplete after inspection", "child", "path", "serial", "address", "disk number", "type", "write state",
        "extents", "name", "second failure");

    [Theory]
    [MemberData(nameof(RecheckChanges))]
    public void InconclusiveRecheckRetainsBothCausesAndReleasesEarlierLocks(ChildFailure failure, string change)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        var inspections = 0;
        var incomplete = 0;
        DeviceProperties IncompleteReply(uint number)
        {
            incomplete++;
            return new(number, 0, 0, 0, default, null, null);
        }

        void ChangeTarget()
        {
            devices.OnInspect = null;
            switch (change)
            {
                case "generation during inspection":
                    _ = devices.Table.Submit(() => devices.Disk, default);
                    break;
                case "geometry during inspection":
                    devices.Reply = number => new(number, devices.Disk.DiskSize, 512, 0, devices.Disk.Flags, null, null);
                    break;
                case "incomplete after inspection":
                    devices.Reply = IncompleteReply;
                    break;
                case "child":
                    devices.Target = devices.Target with { Child = 14 };
                    break;
                case "path":
                    devices.Target = devices.Target with { NtPath = "different" };
                    break;
                case "serial":
                    devices.Identity = devices.Identity with { Serial = "other" };
                    break;
                case "address":
                    devices.Identity = devices.Identity with { Address = new(2, 7) };
                    break;
                case "disk number":
                    devices.Identity = devices.Identity with { Number = 3 };
                    break;
                case "type":
                    devices.Identity = devices.Identity with { Type = DeviceType.CdRom };
                    break;
                case "write state":
                    devices.Identity = devices.Identity with { Writable = false };
                    break;
                case "extents":
                    devices.ReadExtents = _ => Extent(3);
                    break;
                case "name":
                    MissingName();
                    break;
                case "second failure":
                    _ = DeviceRemoval.ResolveDevicePath(7, [11u], child => QueryChild(child, 0, 55));
                    break;
            }
        }

        devices.OnOperation = action =>
        {
            if (action == "flush B")
            {
                InterruptNextInspection(devices, failure, () =>
                {
                    inspections = devices.Inspections;
                    switch (change)
                    {
                        case "gone":
                            devices.Reply = _ => null;
                            break;
                        case "reused":
                            _ = devices.Table.Submit(() => devices.Disk, default);
                            break;
                        case "incomplete":
                            devices.Reply = IncompleteReply;
                            break;
                        case "backing":
                            devices.Reply = number => new(number, devices.Disk.DiskSize, 4096, 0, devices.Disk.Flags, "other", null);
                            break;
                        default:
                            devices.OnInspect = ChangeTarget;
                            break;
                    }
                });
            }
        };

        var error = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        var causes = Assert.IsType<AggregateException>(error.InnerException).InnerExceptions;
        Assert.Equal(2, causes.Count);
        AssertChildFailure(causes[0], failure, 12);
        Assert.IsAssignableFrom<IOException>(causes[1]);
        if (change == "second failure")
        {
            var second = Assert.IsType<NativeFileIO.RemovalChildException>(causes[1]);
            Assert.Equal(11u, second.Child);
            Assert.Equal(55, second.ScsiAddressError);
        }
        else if (change == "name")
        {
            Assert.IsAssignableFrom<DriveNotFoundException>(causes[1]);
        }

        var early = change is "gone" or "reused" or "incomplete" or "backing";
        Assert.Equal(early ? inspections : inspections + 1, devices.Inspections);
        Assert.Equal(change is "incomplete" or "incomplete after inspection" ? 1 : 0, incomplete);
        Assert.Contains("lock A", devices.Calls);
        Assert.Equal("flush B", devices.Calls.Last());
        Assert.Empty(devices.Offline);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(ChildFailure.Property, ChildFailure.Address)]
    [InlineData(ChildFailure.Open, ChildFailure.Property)]
    [InlineData(ChildFailure.Address, ChildFailure.Open)]
    public void SecondInterruptedVolumeStopsTheAttemptAndReleasesTheFirstLock(ChildFailure first, ChildFailure second)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        devices.OnOperation = action =>
        {
            if (action is "flush A" or "flush B")
            {
                InterruptNextInspection(devices, action == "flush B" ? second : first);
            }
        };

        var error = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        AssertChildFailure(error.InnerException, second, 12);
        Assert.Equal(["snapshot", "probe A", "state A", "open A", "filesystem A", "flush A", "lock A",
                      "probe B", "state B", "open B", "filesystem B", "flush B"], devices.Calls);
        devices.AssertClosed();

        // A separate safe request gets its own allowance.
        devices.Calls.Clear();
        devices.OnOperation = action =>
        {
            if (action == "flush B")
            {
                InterruptNextInspection(devices, second);
            }
        };
        devices.RemoveAllDevicesSafe([7, 8]);
        Assert.Equal(["remove 7", "remove 8"], devices.Calls.Where(action => action.StartsWith("remove", StringComparison.Ordinal)));
        devices.AssertClosed();
    }

    public static TheoryData<ChildFailure, string> UncertainChildren => ChildFailuresAt(
        "target", "missing serial", "unverified", "different path", "unknown", "mixed", "multiple");

    [Theory]
    [MemberData(nameof(UncertainChildren))]
    public void UncertainSiblingEvidenceCannotAuthorizeAFreshInspection(ChildFailure failure, string change)
    {
        var devices = new Devices();
        if (change == "missing serial")
        {
            devices.Identity = devices.Identity with { Serial = null };
        }

        devices.Target = change switch
        {
            "target" => new(12, "pdo"),
            "unverified" => default,
            _ => devices.Target
        };

        devices.OnOperation = action =>
        {
            if (action == "open A" && change == "different path")
            {
                devices.Target = new(13, "other");
            }
            else if (action == "flush A")
            {
                if (change is "mixed" or "multiple")
                {
                    devices.OnInspect = () => _ = DeviceRemoval.ResolveDevicePath(7, [11u, 12u], child =>
                        child == 12 && change == "mixed" ? throw new UnauthorizedAccessException() : FailChild(child, failure));
                }
                else
                {
                    InterruptNextInspection(devices, failure, departing: change == "unknown" ? 0u : 12u);
                }
            }
        };

        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal(6, devices.Inspections);
        Assert.Equal("flush A", devices.Calls.Last());
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("open 433")]
    [InlineData("access denied")]
    [InlineData("raw 55")]
    [InlineData("wrapped 55")]
    [InlineData("wrong child")]
    public void UnrelatedErrorsAfterFlushCannotRequestRecovery(string scenario)
    {
        var devices = new Devices();
        var error = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        var open = new NativeFileIO.RemovalChildOpenException(11, error);
        devices.OnOperation = operation =>
        {
            if (operation == "flush A")
            {
                devices.OnInspect = () => _ = DeviceRemoval.ResolveDevicePath(7, [12u], child => scenario switch
                {
                    "open 433" => QueryChild(child, 0, 0, new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE)),
                    "access denied" => QueryChild(child, 0, 0, new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED)),
                    "raw 55" => throw error,
                    "wrapped 55" => throw new IOException("Unrelated lookup", open),
                    "wrong child" => throw open,
                    _ => throw new ArgumentOutOfRangeException(nameof(scenario))
                });
            }
        };

        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7, allowDiscoveryRetry: true));
        Assert.Equal(6, devices.Inspections);
        Assert.Equal("flush A", devices.Calls.Last());
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(ChildFailure.Property)]
    [InlineData(ChildFailure.Open)]
    [InlineData(ChildFailure.Address)]
    public void DeniedLockAfterRecheckStillOffersOneBoundTarget(ChildFailure failure)
    {
        var devices = new Devices();
        devices.OnOperation = operation =>
        {
            if (operation == "flush A")
            {
                InterruptNextInspection(devices, failure);
            }
            else if (operation == "lock A")
            {
                throw new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);
            }
        };

        var denied = Assert.Throws<DeviceRemovalPreparationException>(() =>
            devices.RemoveDeviceSafe(7, allowDiscoveryRetry: true));
        Assert.Equal(DeviceRemovalRetryReason.VolumeLockDenied, denied.Reason);
        Assert.Equal("A", denied.VolumeName);
        Assert.Equal(["snapshot", "probe A", "state A", "open A", "filesystem A", "flush A", "lock A"], devices.Calls);
        devices.AssertClosed();

        devices.OnOperation = null;
        devices.Calls.Clear();
        devices.RetryDeviceRemoval(denied.Target, force: false);
        Assert.Equal(["snapshot", "probe A", "state A", "open A", "filesystem A", "flush A", "lock A",
                      "dismount A", "offline A", "remove 7"], devices.Calls);
        devices.AssertClosed();
    }

    public static TheoryData<ChildFailure, string> CommandsAfterRecheck => ChildFailuresAt(
        "lock A", "dismount A", "offline A", "remove 7");

    [Theory]
    [MemberData(nameof(CommandsAfterRecheck))]
    public void FailureAfterRecheckNeverReplaysTheCommand(ChildFailure failure, string operation)
    {
        var devices = new Devices { Failure = operation };
        devices.OnOperation = action =>
        {
            if (action == "flush A")
            {
                InterruptNextInspection(devices, failure);
            }
        };

        Assert.Throws<IOException>(() => devices.RemoveSafely(assigned: true));
        Assert.Single(devices.Calls, action => action == "flush A");
        Assert.Single(devices.Calls, action => action == operation);
        Assert.Equal(operation == "remove 7" ? "online A" : operation, devices.Calls.Last());
        Assert.Empty(devices.Offline);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void UnsupportedExtentsAllowRemovalOnlyForConfirmedFloppy(bool confirmed)
    {
        var devices = new Devices();
        var failure = new Win32Exception(NativeConstants.ERROR_INVALID_FUNCTION);
        using var floppy = new SafeFileHandle(new IntPtr(42), ownsHandle: false);
        devices.Discover = () => TestVolume.CollectDiskVolumes(2, [@"A\", "other"],
            name => name == "other"
                ? NativeFileIO.GetSnapshotExtents(floppy, null, _ => throw failure, _ => confirmed)
                : devices.Volumes[name], default);

        if (confirmed)
        {
            devices.RemoveDeviceSafe(7);
            Assert.Equal(["snapshot", "probe A", "state A", "open A", "filesystem A",
                          "flush A", "lock A", "dismount A", "offline A", "remove 7"], devices.Calls);
            devices.AssertClosed();
        }
        else
        {
            var error = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
            Assert.Contains("other", error.Message);
            Assert.Same(failure, error.InnerException);
            Assert.Equal(["snapshot"], devices.Calls);
            Assert.Empty(devices.Handles);
        }
    }

    private const string DepartingVolume = @"\\?\Volume{35df0c71-45df-4ae7-b52c-9cbb330f56ee}\";

    [Theory]
    [InlineData("repeat")]
    [InlineData("different")]
    [InlineData("open first")]
    [InlineData("open second")]
    [InlineData("invalid name")]
    [InlineData("mixed")]
    [InlineData("nested")]
    [InlineData("child")]
    [InlineData("cancel")]
    public void OnlyTheSameMissingVolumeDuringBothExtentQueriesMatches(string scenario)
    {
        var devices = new Devices();
        var opened = new List<TestVolume>();
        var first = new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE);
        var second = new Win32Exception(scenario == "mixed" ? NativeConstants.ERROR_DEV_NOT_EXIST : NativeConstants.ERROR_NO_SUCH_DEVICE);
        var observed = Extent();
        devices.Discover = () =>
        {
            var initial = devices.Calls.Count == 1;
            var failure = initial ? first : second;
            if (!initial && scenario == "child")
            {
                FailChildLookup(new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST));
            }

            var name = scenario == "invalid name" ? "other" : initial ? DepartingVolume
                : scenario == "different" ? @"\\?\Volume{35df0c71-45df-4ae7-b52c-9cbb330f56ef}"
                : DepartingVolume.TrimEnd('\\').ToUpperInvariant();
            return NativeFileIO.CollectDiskVolumes(2, ["A", name], path =>
            {
                if (path == name && scenario == (initial ? "open first" : "open second"))
                {
                    throw failure;
                }

                var volume = new TestVolume(path);
                opened.Add(volume);
                return volume;
            }, volume =>
            {
                if (volume.Name == "A")
                {
                    return observed;
                }

                if (!initial && scenario == "cancel")
                {
                    throw new OperationCanceledException();
                }

                if (!initial && scenario == "nested")
                {
                    throw new IOException("Nested", failure);
                }

                throw failure;
            }, default);
        };

        var error = Record.Exception(() => devices.RemoveDeviceSafe(7, allowDiscoveryRetry: scenario != "repeat"));
        Assert.Equal(["snapshot", "snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
        Assert.All(opened, volume => Assert.True(volume.Closed));
        if (scenario == "cancel")
        {
            Assert.IsType<OperationCanceledException>(error);
            return;
        }

        var causes = Assert.IsType<AggregateException>(Assert.IsType<IOException>(error).InnerException).InnerExceptions;
        Assert.Equal(2, causes.Count);
        var original = Assert.IsType<NativeFileIO.VolumeNotPresentException>(causes[0]);
        Assert.Same(first, original.InnerException);
        Assert.Equal(scenario == "open first" ? NativeFileIO.VolumeDiscoveryOperation.Open
            : NativeFileIO.VolumeDiscoveryOperation.ReadExtents, original.Operation);
        if (scenario is "mixed" or "nested" or "child")
        {
            Assert.IsNotType<NativeFileIO.VolumeNotPresentException>(causes[1]);
            return;
        }

        var repeated = Assert.IsType<NativeFileIO.VolumeNotPresentException>(causes[1]);
        Assert.Same(second, repeated.InnerException);
        Assert.Equal(scenario == "open second" ? NativeFileIO.VolumeDiscoveryOperation.Open
            : NativeFileIO.VolumeDiscoveryOperation.ReadExtents, repeated.Operation);
        Assert.Equal(scenario == "repeat", repeated.RepeatsExtentFailure(original));
        Assert.Equal(scenario == "invalid name" ? null : new Guid("35df0c71-45df-4ae7-b52c-9cbb330f56ee"), original.VolumeId);
        Assert.NotSame(observed, original.Observed["A"]);
        Assert.NotSame(original.Observed["A"], repeated.Observed["A"]);
        Assert.Equal(observed, repeated.Observed["A"]);
    }

    [Fact]
    public void DiscoveryRetryRequiresDirectFailuresInOrder()
    {
        var devices = new Devices();
        var open = new NativeFileIO.RemovalChildOpenException(12, new(NativeConstants.ERROR_DEV_NOT_EXIST));
        var error = new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE);
        var denied = new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);

        NativeFileIO.VolumeNotPresentException Missing(string name)
            => new(name, NativeFileIO.VolumeDiscoveryOperation.ReadExtents, error, devices.Volumes);

        var read = Missing(DepartingVolume);
        var volumeOpen = new NativeFileIO.VolumeNotPresentException(DepartingVolume,
            NativeFileIO.VolumeDiscoveryOperation.Open, error, devices.Volumes);
        var failedRead = new NativeFileIO.VolumeNotPresentException(DepartingVolume,
            NativeFileIO.VolumeDiscoveryOperation.ReadExtents, denied, devices.Volumes);

        Assert.True(DeviceRemoval.IsRetryableDiscoveryPair(open, read));
        Assert.False(read.RepeatsExtentFailure(open));
        Assert.True(DeviceRemoval.IsRetryableDiscoveryPair(read, Missing(DepartingVolume.TrimEnd('\\').ToUpperInvariant())));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(read, Missing(@"\\?\Volume{35df0c71-45df-4ae7-b52c-9cbb330f56ef}")));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(read, open));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(open, open));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(open, volumeOpen));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(open, Missing("other")));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(open, Missing($@"\\?\Volume{Guid.Empty:B}")));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(new NativeFileIO.RemovalChildException(12, 0xD), read));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(new NativeFileIO.RemovalChildException(12, new Win32Exception(55)), read));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(new NativeFileIO.RemovalChildOpenException(12, error), read));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(denied, read));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(open, failedRead));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(failedRead, read));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(new IOException("Wrapped", open), read));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(open, new IOException("Wrapped", read)));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(new AggregateException(open), read));
        Assert.False(DeviceRemoval.IsRetryableDiscoveryPair(open, new AggregateException(read)));
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void ChildOpenThenMissingExtentsStopsBeforePreparation(bool allowDiscoveryRetry)
    {
        var devices = new Devices();
        var open = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        var read = new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE);
        var volume = new TestVolume(DepartingVolume);
        devices.Discover = () =>
        {
            if (devices.Calls.Count == 1)
            {
                _ = DeviceRemoval.ResolveDevicePath(7, [12u], child => QueryChild(child, 0, 0, open));
            }

            return NativeFileIO.CollectDiskVolumes(2, [DepartingVolume], _ => volume, _ => throw read, default);
        };

        IOException? error = null;
        var log = CaptureTrace(() => error = Assert.ThrowsAny<IOException>(() =>
            devices.RemoveDeviceSafe(7, allowDiscoveryRetry: allowDiscoveryRetry)));
        if (allowDiscoveryRetry)
        {
            var discovery = Assert.IsType<DeviceRemovalDiscoveryException>(error);
            Assert.Equal(7u, discovery.Target.DeviceNumber);
            Assert.Equal(new Guid("35df0c71-45df-4ae7-b52c-9cbb330f56ee"), discovery.VolumeId);
        }
        else
        {
            Assert.IsType<IOException>(error);
        }

        Assert.Contains("Opening child 12 failed (55), then reading volume {35df0c71-45df-4ae7-b52c-9cbb330f56ee} "
            + "extents failed (433) for device 000007.", log);
        var causes = Assert.IsType<AggregateException>(error!.InnerException).InnerExceptions;
        Assert.Equal(2, causes.Count);
        var first = Assert.IsType<NativeFileIO.RemovalChildOpenException>(causes[0]);
        Assert.Equal(12u, first.Child);
        Assert.Same(open, first.InnerException);
        var second = Assert.IsType<NativeFileIO.VolumeNotPresentException>(causes[1]);
        Assert.Equal(NativeFileIO.VolumeDiscoveryOperation.ReadExtents, second.Operation);
        Assert.Same(read, second.InnerException);
        Assert.Equal(["snapshot", "snapshot"], devices.Calls);
        Assert.True(volume.Closed);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData(0)]
    [InlineData(1)]
    [InlineData(2)]
    public void DiscoveryOptInDoesNotDelaySuccessOrAcceptAnEmptyRescan(int failures)
    {
        var devices = new Devices();
        devices.Discover = () => devices.Calls.Count > failures ? devices.Volumes
            : TestVolume.CollectDiskVolumes(2, [DepartingVolume],
                _ => throw new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE), default);

        if (failures == 2)
        {
            var error = Assert.Throws<DeviceRemovalDiscoveryException>(() => devices.RemoveDeviceSafe(7, allowDiscoveryRetry: true));
            devices.Volumes.Clear();
            Assert.Throws<IOException>(() => devices.ResumeDeviceRemoval(error.Target));
            Assert.Equal(["snapshot", "snapshot", "snapshot"], devices.Calls);
            Assert.Empty(devices.Handles);
        }
        else
        {
            devices.RemoveDeviceSafe(7, allowDiscoveryRetry: true);
            Assert.Equal(failures + 1, devices.Calls.Count(action => action == "snapshot"));
            Assert.Single(devices.Calls, action => action == "remove 7");
            devices.AssertClosed();
        }
    }

    internal static DeviceRemovalDiscoveryException InterruptDiscovery(Devices devices, bool childOpen = false)
    {
        devices.Discover = () =>
        {
            if (childOpen && devices.Calls.Count == 1)
            {
                _ = DeviceRemoval.ResolveDevicePath(7, [12u], child => FailChild(child, ChildFailure.Open));
            }

            // The mixed case can only observe volumes in the second scan.
            // For two extent failures, require the union of two distinct prefixes.
            string[] names = childOpen
                ? [.. devices.Volumes.Keys, DepartingVolume]
                : [devices.Calls.Count == 1 ? @"A\" : "B", DepartingVolume];
            return TestVolume.CollectDiskVolumes(2, names, path => path == DepartingVolume
                ? throw new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE) : devices.Volumes[path], default);
        };

        var error = Assert.Throws<DeviceRemovalDiscoveryException>(() => devices.RemoveDeviceSafe(7, allowDiscoveryRetry: true));
        Assert.Equal(7u, error.Target.DeviceNumber);
        Assert.Equal(new Guid("35df0c71-45df-4ae7-b52c-9cbb330f56ee"), error.VolumeId);
        Assert.Equal(2, Assert.IsType<AggregateException>(error.InnerException).InnerExceptions.Count);
        Assert.Equal(["snapshot", "snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
        devices.Discover = null;
        return error;
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void DiscoveryResumesWithOneCompleteScanAndFreshHandles(bool childOpen)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        var error = InterruptDiscovery(devices, childOpen);
        var other = new Devices();
        Assert.Throws<InvalidOperationException>(() => other.ResumeDeviceRemoval(error.Target));
        Assert.Empty(other.Calls);

        devices.Volumes["C"] = Extent(2, 32768);
        devices.ReadExtents = name => devices.Volumes[name == "A" ? @"A\" : name];
        devices.ResumeDeviceRemoval(error.Target);

        Assert.Throws<InvalidOperationException>(() => devices.ResumeDeviceRemoval(error.Target));
        Assert.Equal(3, devices.Calls.Count(action => action == "snapshot"));
        Assert.Equal(["lock A", "lock B", "lock C"], devices.Calls.Where(action => action.StartsWith("lock ", StringComparison.Ordinal)));
        Assert.Single(devices.Calls, action => action == "remove 7");
        Assert.Equal(6, devices.Handles.Count);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void MixedDiscoveryWithoutPriorMatchesStillRequiresPositiveMembership(bool found)
    {
        var devices = new Devices();
        devices.Volumes.Clear();
        var error = InterruptDiscovery(devices, childOpen: true);
        if (found)
        {
            // The previously unreadable volume can turn out to belong to the target.
            devices.Volumes[DepartingVolume] = Extent();
            devices.ResumeDeviceRemoval(error.Target);
            var name = DepartingVolume.TrimEnd('\\');
            Assert.Equal(["snapshot", "snapshot", "snapshot", $"probe {name}", $"state {name}", $"open {name}",
                $"filesystem {name}", $"flush {name}", $"lock {name}", $"dismount {name}", $"offline {name}", "remove 7"],
                devices.Calls);
            devices.AssertClosed();
        }
        else
        {
            Assert.Throws<IOException>(() => devices.ResumeDeviceRemoval(error.Target));
            Assert.Equal(["snapshot", "snapshot", "snapshot"], devices.Calls);
            Assert.Empty(devices.Handles);
        }

        Assert.Throws<InvalidOperationException>(() => devices.ResumeDeviceRemoval(error.Target));
    }

    public static TheoryData<string, bool> UncertainResumes()
    {
        var data = new TheoryData<string, bool>();
        string[] changes = ["persistent", "empty", "spanned", "lost A", "lost B", "moved A", "moved B",
            "serial", "generation", "geometry", "replaced during scan", "cancel before", "cancel during"];
        foreach (var change in changes)
        {
            data.Add(change, false);
            data.Add(change, true);
        }

        return data;
    }

    [Theory]
    [MemberData(nameof(UncertainResumes))]
    public void UncertainResumeCannotPrepareOrIssueAnotherAttempt(string change, bool childOpen)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        var original = InterruptDiscovery(devices, childOpen);
        using var cancellation = new CancellationTokenSource();
        switch (change)
        {
            case "persistent":
                devices.Discover = () => TestVolume.CollectDiskVolumes(2, [DepartingVolume],
                    _ => throw new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE), default);
                break;
            case "empty":
                devices.Volumes.Clear();
                break;
            case "spanned":
                devices.Volumes["C"] = [.. Extent(), .. Extent(3)];
                break;
            case "lost A":
                _ = devices.Volumes.Remove(@"A\");
                break;
            case "lost B":
                _ = devices.Volumes.Remove("B");
                break;
            case "moved A":
                devices.Volumes[@"A\"] = Extent(2, 32768);
                break;
            case "moved B":
                devices.Volumes["B"] = Extent(2, 32768);
                break;
            case "serial":
                devices.Identity = devices.Identity with { Serial = "other" };
                break;
            case "generation":
                _ = devices.Table.Submit(() => devices.Disk, default);
                break;
            case "geometry":
                devices.Reply = number => new(number, devices.Disk.DiskSize, 512, 0, devices.Disk.Flags, null, null);
                break;
            case "replaced during scan":
                devices.OnOperation = _ => devices.Identity = devices.Identity with { Serial = "other" };
                break;
            case "cancel before":
                cancellation.Cancel();
                break;
            case "cancel during":
                devices.OnOperation = _ => cancellation.Cancel();
                break;
        }

        var error = Record.Exception(() => devices.ResumeDeviceRemoval(original.Target, cancellation.Token));
        if (change is "cancel before" or "cancel during")
        {
            Assert.IsType<OperationCanceledException>(error);
        }
        else
        {
            var causes = Assert.IsType<AggregateException>(Assert.IsType<IOException>(error).InnerException).InnerExceptions;
            var initial = Assert.IsType<AggregateException>(original.InnerException).InnerExceptions;
            Assert.Equal(3, causes.Count);
            Assert.Same(initial[0], causes[0]);
            Assert.Same(initial[1], causes[1]);
            if (change == "persistent")
            {
                Assert.IsType<NativeFileIO.VolumeNotPresentException>(causes[2]);
            }
        }

        Assert.Throws<InvalidOperationException>(() => devices.ResumeDeviceRemoval(original.Target));
        var scans = change is "serial" or "generation" or "geometry" or "cancel before" ? 2 : 3;
        Assert.Equal(Enumerable.Repeat("snapshot", scans), devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData("conflict", false)]
    [InlineData("spanned", false)]
    [InlineData("generation", false)]
    [InlineData("cancel", false)]
    [InlineData("conflict", true)]
    [InlineData("spanned", true)]
    [InlineData("generation", true)]
    [InlineData("cancel", true)]
    [InlineData("serial", true)]
    public void InvalidSecondObservationCannotOfferAContinuation(string condition, bool childOpen)
    {
        var devices = new Devices();
        using var cancellation = new CancellationTokenSource();
        devices.Discover = () =>
        {
            if (childOpen && devices.Calls.Count == 1)
            {
                _ = DeviceRemoval.ResolveDevicePath(7, [12u], child => FailChild(child, ChildFailure.Open));
            }

            var extents = Extent();
            if (devices.Calls.Count == 2)
            {
                switch (condition)
                {
                    case "serial":
                        devices.Identity = devices.Identity with { Serial = "other" };
                        break;
                    case "conflict" when childOpen:
                        return TestVolume.CollectDiskVolumes(2, ["A", @"A\", DepartingVolume], name => name switch
                        {
                            "A" => Extent(),
                            @"A\" => Extent(2, 16384),
                            _ => throw new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE)
                        }, default);
                    case "conflict":
                        extents = Extent(2, 16384);
                        break;
                    case "spanned":
                        extents = [.. Extent(), .. Extent(3)];
                        break;
                    case "generation":
                        _ = devices.Table.Submit(() => devices.Disk, default);
                        break;
                    case "cancel":
                        cancellation.Cancel();
                        break;
                }
            }

            return TestVolume.CollectDiskVolumes(2, ["A", DepartingVolume], name => name == "A"
                ? extents : throw new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE), default);
        };

        var error = Record.Exception(() => devices.RemoveDeviceSafe(7, cancellation.Token, allowDiscoveryRetry: true));
        if (condition == "cancel")
        {
            Assert.IsType<OperationCanceledException>(error);
        }
        else
        {
            var causes = Assert.IsType<AggregateException>(Assert.IsType<IOException>(error).InnerException).Flatten();
            Assert.Equal(3, causes.InnerExceptions.Count);
            if (childOpen)
            {
                AssertChildFailure(causes.InnerExceptions[0], ChildFailure.Open, 12);
                Assert.IsType<NativeFileIO.VolumeNotPresentException>(causes.InnerExceptions[1]);
            }
        }

        Assert.Equal(["snapshot", "snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData("legacy", false)]
    [InlineData("rollback", false)]
    [InlineData("all", false)]
    [InlineData("retry", false)]
    [InlineData("force", false)]
    [InlineData("legacy", true)]
    [InlineData("rollback", true)]
    [InlineData("all", true)]
    [InlineData("retry", true)]
    [InlineData("force", true)]
    public void OtherRemovalPathsNeverReturnDiscoveryTargets(string path, bool childOpen)
    {
        var devices = new Devices();
        var target = path is "retry" or "force" ? devices.BlockRemoval() : null;
        devices.Discover = () =>
        {
            if (childOpen && devices.Calls.Count == 1)
            {
                _ = DeviceRemoval.ResolveDevicePath(7, [12u], child => FailChild(child, ChildFailure.Open));
            }

            return TestVolume.CollectDiskVolumes(2, [DepartingVolume],
                _ => throw new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE), default);
        };

        var error = Record.Exception(() =>
        {
            switch (path)
            {
                case "rollback":
                    var assignment = devices.Table.Submit(() => devices.Disk, default);
                    _ = devices.RollbackDevice(new(assignment), out _);
                    break;
                case "all":
                    devices.RemoveAllDevicesSafe([7]);
                    break;
                case "legacy":
                    devices.RemoveDeviceSafe(7);
                    break;
                default:
                    devices.RetryDeviceRemoval(target!, path == "force");
                    break;
            }
        });

        if (path == "all")
        {
            error = Assert.Single(Assert.IsType<AggregateException>(error).InnerExceptions);
        }

        Assert.IsAssignableFrom<IOException>(error);
        Assert.IsNotType<DeviceRemovalDiscoveryException>(error);
        Assert.IsNotType<DeviceRemovalPreparationException>(error);
        Assert.Equal(Enumerable.Repeat("snapshot", path == "force" ? 1 : 2), devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("lock A")]
    [InlineData("dismount A")]
    [InlineData("offline A")]
    [InlineData("remove 7")]
    public void ResumedPreparationCannotReenterDiscovery(string operation)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        var original = InterruptDiscovery(devices);
        devices.OnOperation = action =>
        {
            if (action == operation)
            {
                throw new Win32Exception(operation == "lock A" ? NativeConstants.ERROR_ACCESS_DENIED : NativeConstants.ERROR_NO_SUCH_DEVICE);
            }
        };

        var error = Record.Exception(() => devices.ResumeDeviceRemoval(original.Target));
        if (operation == "lock A")
        {
            var failure = Assert.IsType<DeviceRemovalPreparationException>(error);
            Assert.Equal(DeviceRemovalRetryReason.VolumeLockDenied, failure.Reason);
            Assert.Equal(7u, failure.Target.DeviceNumber);
        }
        else
        {
            Assert.NotNull(error);
            Assert.IsNotType<DeviceRemovalDiscoveryException>(error);
            Assert.IsNotType<DeviceRemovalPreparationException>(error);
        }

        Assert.Throws<InvalidOperationException>(() => devices.ResumeDeviceRemoval(original.Target));
        Assert.Equal(3, devices.Calls.Count(action => action == "snapshot"));
        Assert.Single(devices.Calls, action => action == operation);
        devices.AssertClosed();
    }

    private static void FailChildLookup(Exception error)
        => _ = DeviceRemoval.ResolveDevicePath(7, [12u], _ => throw error);

    private static void FailMembership(Exception error, DiskExtent[]? observed = null)
        => _ = TestVolume.CollectDiskVolumes(2, ["A", "B"], name => name == "A" && observed is not null
            ? observed : throw error, default);

    private static void FailDiscovery(Win32Exception error)
    {
        if (error.NativeErrorCode == NativeConstants.ERROR_DEV_NOT_EXIST)
        {
            FailChildLookup(error);
        }
        else
        {
            FailMembership(error);
        }
    }

    [Theory]
    [InlineData(false, NativeConstants.ERROR_DEV_NOT_EXIST)]
    [InlineData(true, NativeConstants.ERROR_DEV_NOT_EXIST)]
    [InlineData(false, NativeConstants.ERROR_NO_SUCH_DEVICE)]
    [InlineData(true, NativeConstants.ERROR_NO_SUCH_DEVICE)]
    public void DepartingSiblingAllowsOneFreshSnapshotWithinASingleSafeAttempt(bool assigned, int code)
    {
        var devices = new Devices();
        var inspections = 0;
        var snapshots = 0;
        devices.OnInspect = () => inspections++;
        devices.OnOperation = operation =>
        {
            if (operation == "snapshot")
            {
                if (++snapshots == 1)
                {
                    inspections = 0;
                    FailDiscovery(new(code));
                }

                Assert.True(inspections > 0);
                Assert.Empty(devices.Handles);
                inspections = 0;
            }
            else if (operation == "probe A")
            {
                Assert.True(inspections > 0);
            }
        };

        devices.RemoveSafely(assigned);

        Assert.Equal(["snapshot", "snapshot", "probe A", "state A", "open A", "filesystem A",
                      "flush A", "lock A", "dismount A", "offline A", "remove 7"], devices.Calls);
        Assert.Equal(2, devices.Handles.Count);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(NativeConstants.ERROR_DEV_NOT_EXIST)]
    [InlineData(NativeConstants.ERROR_NO_SUCH_DEVICE)]
    public void PersistentDiscoveryFailurePreservesBothCausesWithoutOfferingARemovalTarget(int code)
    {
        var devices = new Devices();
        var first = new Win32Exception(code, "first");
        var second = new Win32Exception(code, "second");
        devices.OnOperation = _ => FailDiscovery(devices.Calls.Count == 1 ? first : second);

        var error = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));

        var failures = Assert.IsType<AggregateException>(error.InnerException).InnerExceptions;
        Assert.Collection(failures, failure => Assert.Same(first, failure.InnerException),
                                    failure => Assert.Same(second, failure.InnerException));
        Assert.Contains(code == NativeConstants.ERROR_DEV_NOT_EXIST ? "12" : "A", failures[0].Message);
        Assert.Equal(["snapshot", "snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData("gone", 1)]
    [InlineData("generation", 1)]
    [InlineData("serial", 1)]
    [InlineData("geometry", 1)]
    [InlineData("generation", 2)]
    [InlineData("serial", 2)]
    [InlineData("geometry", 2)]
    public void RecoveryChecksTheOriginalAssignmentAndDiskAroundTheFreshRead(string change, int when)
    {
        var devices = new Devices();
        devices.OnOperation = action =>
        {
            Assert.Equal("snapshot", action);
            if (devices.Calls.Count == when)
            {
                switch (change)
                {
                    case "gone":
                        devices.Reply = _ => null;
                        break;
                    case "generation":
                        _ = devices.Table.Submit(() => devices.Disk, default);
                        break;
                    case "serial":
                        devices.Identity = devices.Identity with { Serial = "other" };
                        break;
                    case "geometry":
                        devices.Reply = number => new(number, devices.Disk.DiskSize, 512, 0, devices.Disk.Flags, null, null);
                        break;
                }
            }

            if (devices.Calls.Count == 1)
            {
                FailChildLookup(new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST));
            }
        };

        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));

        Assert.Equal(Enumerable.Repeat("snapshot", when), devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData("empty")]
    [InlineData("missing")]
    [InlineData("moved")]
    [InlineData("spanned")]
    [InlineData("originally spanned")]
    public void IncompleteMembershipCannotDiscardConflictingEvidence(string change)
    {
        var devices = new Devices();
        var observed = Extent();
        switch (change)
        {
            case "empty":
                devices.Volumes.Clear();
                break;
            case "missing":
                devices.Volumes.Clear();
                devices.Volumes["C"] = Extent();
                break;
            case "moved":
                devices.Volumes["A\\"] = Extent(2, 16384);
                break;
            case "spanned":
                devices.Volumes["A\\"] = [.. Extent(), .. Extent(3)];
                break;
            case "originally spanned":
                observed = [.. Extent(), .. Extent(3)];
                break;
        }

        devices.OnOperation = _ =>
        {
            if (devices.Calls.Count == 1)
            {
                FailMembership(new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE), change == "empty" ? null : observed);
            }
        };

        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));

        Assert.Equal(change == "originally spanned" ? ["snapshot"] : ["snapshot", "snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData("serial")]
    [InlineData("initial")]
    [InlineData("other child error")]
    [InlineData("other volume error")]
    [InlineData("mixed children")]
    [InlineData("raw error")]
    [InlineData("open")]
    public void RecoveryRequiresAPositiveIdentityAndAnIsolatedDiscoveryFailure(string condition)
    {
        var devices = new Devices();
        var missing = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        switch (condition)
        {
            case "serial":
                devices.Identity = devices.Identity with { Serial = null };
                devices.OnOperation = _ => FailChildLookup(missing);
                break;
            case "initial":
                devices.OnInspect = () => FailChildLookup(missing);
                break;
            case "other child error":
                devices.OnOperation = _ => FailChildLookup(new IOException("CONFIGRET=0xD"));
                break;
            case "other volume error":
                devices.OnOperation = _ => FailMembership(missing);
                break;
            case "mixed children":
                devices.OnOperation = operation =>
                    _ = DeviceRemoval.ResolveDevicePath(7, [12u, 13u], child =>
                        child == 12 ? throw missing : throw new UnauthorizedAccessException());
                break;
            case "raw error":
                devices.OnOperation = _ => throw missing;
                break;
            case "open":
                devices.OnOperation = _ => throw new DriveNotFoundException("Open failed", missing);
                break;
        }

        var error = Record.Exception(() => devices.RemoveDeviceSafe(7));

        Assert.NotNull(error);
        Assert.IsNotType<DeviceRemovalPreparationException>(error);
        Assert.Equal(condition == "initial" ? [] : ["snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void OnlyCompleteDiscoveryCanSupplyATargetAndItsFullMembershipStillApplies(bool force)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        devices.OnOperation = operation =>
        {
            if (operation == "snapshot" && devices.Calls.Count == 1)
            {
                FailMembership(new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE), Extent());
            }
            else if (operation == "lock B")
            {
                throw new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);
            }
        };

        var blocked = Assert.Throws<DeviceRemovalPreparationException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal(DeviceRemovalRetryReason.VolumeLockDenied, blocked.Reason);
        Assert.Equal("B", blocked.VolumeName);
        devices.AssertClosed();

        devices.Calls.Clear();
        _ = devices.Volumes.Remove("B");
        var error = Assert.ThrowsAny<IOException>(() => devices.RetryDeviceRemoval(blocked.Target, force));
        Assert.IsNotType<DeviceRemovalPreparationException>(error);
        Assert.Equal(force ? ["snapshot"] : ["snapshot", "snapshot"], devices.Calls);
        Assert.Throws<InvalidOperationException>(() => devices.RetryDeviceRemoval(blocked.Target, force));
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("flush A")]
    [InlineData("lock A")]
    [InlineData("dismount A")]
    [InlineData("offline A")]
    [InlineData("remove 7")]
    public void DiscoveryErrorsAfterSubmissionCannotRestartPreparation(string operation)
    {
        var devices = new Devices();
        var missing = new Win32Exception(NativeConstants.ERROR_DEV_NOT_EXIST);
        devices.OnOperation = action =>
        {
            if (action == operation)
            {
                if (action == "remove 7")
                {
                    throw missing;
                }

                devices.OnInspect = () => FailChildLookup(missing);
            }
        };

        var failure = Record.Exception(() => devices.RemoveDeviceSafe(7));

        Assert.NotNull(failure);
        Assert.IsNotType<DeviceRemovalPreparationException>(failure);
        Assert.Single(devices.Calls, action => action == "snapshot");
        var mutations = new[] { "flush A", "lock A", "dismount A", "offline A", "remove 7" };
        Assert.Equal(mutations.Take(Array.IndexOf(mutations, operation) + 1), devices.Calls.Where(mutations.Contains));
        devices.AssertClosed();
    }

    private static void MissingName()
        => _ = DeviceRemoval.ResolveDevicePath(7, [1u], _ => ("other", new SCSI_ADDRESS(1, 8)));

    [Fact]
    public void FailedChildQueryIsDistinctFromMissingNameAndDoesNotHideAnotherDisk()
    {
        var denied = new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);
        (string, SCSI_ADDRESS) Identify(uint child)
            => child == 1 ? throw denied : ("original", new SCSI_ADDRESS(1, 7));

        Assert.Equal(new RemovalPath(2, "original"), DeviceRemoval.ResolveDevicePath(7, [1u, 2u], Identify));
        var error = Assert.Throws<IOException>(() => DeviceRemoval.ResolveDevicePath(7, [1u], Identify));
        Assert.Same(denied, error.InnerException);
        _ = Assert.ThrowsAny<DriveNotFoundException>(MissingName);
    }

    [Theory]
    [InlineData("probe A")]
    [InlineData("open A")]
    [InlineData("flush A")]
    [InlineData("dismount A")]
    [InlineData("offline A")]
    [InlineData("remove 7")]
    public void AccessDeniedOutsideLockIsNotRetryable(string operation)
    {
        var devices = new Devices();
        var denied = new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED, "FSCTL_LOCK_VOLUME");
        devices.OnOperation = action =>
        {
            if (action == operation)
            {
                throw denied;
            }
        };

        var failure = Record.Exception(() => devices.RemoveDeviceSafe(7));
        Assert.NotNull(failure);
        Assert.IsNotType<DeviceRemovalPreparationException>(failure);
        Assert.Same(denied, failure.GetBaseException());
        devices.AssertClosed();
    }

    [Fact]
    public void RollbackWaitsOnlyForTheOriginalAssignmentAndFirstDiskInspection()
    {
        var devices = new Devices { OnInspect = MissingName };
        var target = new DeviceRollbackTarget(devices.Table.Submit(() => devices.Disk, default));
        Assert.Equal(DeviceRollbackResult.DiscoveryPending, devices.RollbackDevice(target, out var missing));
        _ = Assert.IsAssignableFrom<DriveNotFoundException>(missing);
        Assert.Equal(1, devices.Queries);
        Assert.Equal(1, devices.Inspections);

        // A listed zero-size response can follow a complete one between attempts.
        devices.Reply = number => new(number, 0, 0, 0, devices.Disk.Flags, null, null);
        Assert.Equal(DeviceRollbackResult.DiscoveryPending, devices.RollbackDevice(target, out var incomplete));
        _ = Assert.IsType<IOException>(incomplete);
        Assert.Equal(2, devices.Queries);
        Assert.Equal(1, devices.Inspections);

        devices.Reply = null;
        var openError = new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE);
        devices.OnInspect = () => _ = DeviceRemoval.ResolveDevicePath(7, [12u], child => QueryChild(child, 0, 0, openError));
        Assert.Equal(DeviceRollbackResult.DiscoveryPending, devices.RollbackDevice(target, out var opening));
        Assert.Same(openError, Assert.IsType<NativeFileIO.RemovalChildOpenException>(opening).InnerException);
        Assert.Equal(3, devices.Queries);
        Assert.Empty(devices.Calls);

        devices.OnInspect = null;
        Assert.Equal(DeviceRollbackResult.Removed, devices.RollbackDevice(target, out var ready));
        Assert.Null(ready);
        Assert.Throws<InvalidOperationException>(() => devices.RollbackDevice(target, out _));
        Assert.Equal(["lock A", "dismount A", "offline A", "remove 7"],
                     devices.Calls.Where(action => action is "lock A" or "dismount A" or "offline A" or "remove 7"));
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("absent")]
    [InlineData("new generation")]
    [InlineData("different backing")]
    public void RollbackDoesNotFollowAReassignedNumber(string change)
    {
        var devices = new Devices { OnInspect = MissingName };
        var target = new DeviceRollbackTarget(devices.Table.Submit(() => devices.Disk, default));
        Assert.Equal(DeviceRollbackResult.DiscoveryPending, devices.RollbackDevice(target, out _));
        if (change == "new generation")
        {
            _ = devices.Table.Submit(() => devices.Disk, default);
            devices.Reply = _ => throw new InvalidOperationException("Superseded generation queried.");
        }
        else
        {
            devices.Reply = number => change == "absent" ? null
                : new(number, devices.Disk.DiskSize, 4096, 0, devices.Disk.Flags, "replacement", null);
        }

        Assert.Equal(DeviceRollbackResult.NoLongerAssigned, devices.RollbackDevice(target, out var error));
        Assert.Null(error);
        Assert.Equal(1, devices.Inspections);
        Assert.Empty(devices.Calls);
        Assert.Throws<InvalidOperationException>(() => devices.RollbackDevice(target, out _));
    }

    [Fact]
    public async Task DiscoveryReleasesTheGenerationLockAndRechecksBeforePreparation()
    {
        var devices = new Devices();
        var target = new DeviceRollbackTarget(devices.Table.Submit(() => devices.Disk, default));
        using var inspecting = new ManualResetEventSlim();
        using var replaced = new ManualResetEventSlim();
        devices.OnInspect = () =>
        {
            inspecting.Set();
            Assert.True(replaced.Wait(TimeSpan.FromSeconds(5)));
        };

        var rollback = Task.Run(() => Assert.Throws<IOException>(() => devices.RollbackDevice(target, out _)));
        try
        {
            Assert.True(inspecting.Wait(TimeSpan.FromSeconds(5)));
            _ = devices.Table.Submit(() => devices.Disk, default);
        }
        finally
        {
            replaced.Set();
            _ = await rollback;
        }

        Assert.Empty(devices.Calls);
        Assert.Throws<InvalidOperationException>(() => devices.RollbackDevice(target, out _));
    }

    [Fact]
    public void RollbackRejectsWrongAdapterAndConcurrentUse()
    {
        var devices = new Devices();
        var target = new DeviceRollbackTarget(devices.Table.Submit(() => devices.Disk, default));
        var other = new Devices();
        Assert.Throws<ArgumentNullException>(() => devices.RollbackDevice(null!, out _));
        Assert.Throws<InvalidOperationException>(() => other.RollbackDevice(target, out _));
        Assert.Equal(0, other.Queries);
        devices.OnInspect = () =>
        {
            Assert.Throws<InvalidOperationException>(() => devices.RollbackDevice(target, out _));
            throw new DriveNotFoundException();
        };
        Assert.Throws<DriveNotFoundException>(() => devices.RollbackDevice(target, out _));
        Assert.Throws<InvalidOperationException>(() => devices.RollbackDevice(target, out _));
        Assert.Empty(devices.Calls);
    }

    [Theory]
    [InlineData("second inspection")]
    [InlineData("lock A")]
    [InlineData("remount")]
    [InlineData("remove 7")]
    public void RollbackNeverRestartsSafeRemovalAfterInitialDiscovery(string failure)
    {
        var devices = new Devices();
        var target = new DeviceRollbackTarget(devices.Table.Submit(() => devices.Disk, default));
        if (failure == "remount")
        {
            devices.States["state A"] = RemovalState.Unmounted;
        }

        devices.OnInspect = () =>
        {
            if (failure == "second inspection" && devices.Inspections == 2)
            {
                MissingName();
            }
        };
        devices.OnOperation = action =>
        {
            if (failure == "remount" && action == "state A" && devices.Calls.Count(call => call == action) == 3)
            {
                devices.States.Clear();
            }
            else if (action == failure)
            {
                if (action == "lock A")
                {
                    throw new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);
                }

                MissingName();
            }
        };

        var error = Assert.ThrowsAny<IOException>(() => devices.RollbackDevice(target, out _));
        if (failure == "lock A")
        {
            Assert.Equal(DeviceRemovalRetryReason.VolumeLockDenied, Assert.IsType<DeviceRemovalPreparationException>(error).Reason);
        }
        else if (failure == "remount")
        {
            Assert.Equal(3, devices.Calls.Count(action => action == "state A"));
        }

        Assert.Throws<InvalidOperationException>(() => devices.RollbackDevice(target, out _));
        Assert.Equal(failure == "remove 7" ? 1 : 0, devices.Calls.Count(action => action == "remove 7"));
        Assert.Equal(failure == "second inspection" ? 0 : 1, devices.Calls.Count(action => action == "snapshot"));
        devices.AssertClosed();
    }

    [Fact]
    public void InitialLookupAndMissingNameAfterPreparationAreNotRetryable()
    {
        var devices = new Devices { OnInspect = MissingName };
        _ = Assert.ThrowsAny<DriveNotFoundException>(() => devices.RemoveDeviceSafe(7));
        Assert.Empty(devices.Calls);

        devices.OnInspect = null;
        devices.OnOperation = action =>
        {
            if (action == "lock A")
            {
                devices.OnInspect = MissingName;
            }
        };
        _ = Assert.ThrowsAny<DriveNotFoundException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal("lock A", devices.Calls.Last());
        devices.AssertClosed();
    }

    [Fact]
    public void FailedDiskOpenOrAssignmentQueryDuringPreparationDoesNotReportMissingName()
    {
        var devices = new Devices();
        var error = new DriveNotFoundException("No drive found for device number 000007");
        devices.OnOperation = action =>
        {
            if (action == "flush A")
            {
                devices.OnInspect = () => throw error;
            }
        };
        Assert.Same(error, Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7)).InnerException);
        devices.OnInspect = null;
        devices.OnOperation = action =>
        {
            if (action == "flush A")
            {
                devices.Reply = _ => throw error;
            }
        };
        Assert.Same(error, Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7)).InnerException);
        devices.AssertClosed();
    }

    [Fact]
    public void CancellationAndOtherLockErrorsDoNotQualify()
    {
        foreach (var error in new Exception[] { new OperationCanceledException(), new Win32Exception(NativeConstants.ERROR_NOT_READY) })
        {
            var devices = new Devices();
            devices.OnOperation = action =>
            {
                if (action == "lock A")
                {
                    throw error;
                }
            };
            Assert.Same(error, Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7)).InnerException);
            devices.AssertClosed();
        }
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void FailedFlushStopsBothSafePaths(bool assigned)
    {
        var devices = new Devices { Failure = "flush A" };
        var error = Assert.Throws<IOException>(() => devices.RemoveSafely(assigned));
        Assert.Equal("flush A", error.InnerException!.Message);
        Assert.Equal(["snapshot", "probe A", "state A", "open A", "filesystem A", "flush A"], devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("dismount A", "dismount A")]
    [InlineData("dismount B", "dismount A,dismount B")]
    [InlineData("offline A", "dismount A,dismount B,offline A")]
    [InlineData("offline B", "dismount A,dismount B,offline A,offline B,online A")]
    [InlineData("remove 7", "dismount A,dismount B,offline A,offline B,remove 7,online B,online A")]
    public void PartialFailureRestoresOnlyNewlyOfflineVolumes(string failure, string expected)
    {
        var devices = new Devices { Failure = failure };
        devices.AddSecondVolume();
        devices.Volumes["C"] = Extent(2, 28672);
        devices.Offline.Add("C");
        devices.ReadExtents = name => name == "A" ? Extent() : devices.Volumes[name];
        var assignment = devices.Table.Submit(() => devices.Disk, default);
        var exception = Assert.Throws<IOException>(() => devices.RemoveAssigned(assignment, true));
        Assert.Equal(failure, exception.GetBaseException().Message);
        Assert.Equal(expected.Split(','), devices.Calls.Where(action => action.Split(' ')[0] is "dismount" or "offline" or "remove" or "online"));
        Assert.Equal("C", Assert.Single(devices.Offline));
        devices.AssertClosed();

        devices.Failure = null;
        devices.Calls.Clear();
        devices.RemoveAssigned(assignment, true);
        Assert.Single(devices.Calls, action => action == "remove 7");
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("online A", "A")]
    [InlineData("online B", "B")]
    public void RecoveryErrorsPreserveInitialFailureAndAllowOtherVolumesToRecover(string failure, string remaining)
    {
        var devices = new Devices { Failure = "remove 7" };
        devices.AddSecondVolume();
        devices.OnOperation = action =>
        {
            if (action == "probe B" && devices.Offline.Count == 2)
            {
                devices.Failure = failure;
            }
        };

        var errors = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7));
        Assert.Collection(errors.InnerExceptions,
            original => Assert.Equal("remove 7", original.Message),
            recovery => Assert.Equal(failure, recovery.GetBaseException().Message));
        Assert.Single(devices.Calls, action => action == "remove 7");
        Assert.Equal(remaining, Assert.Single(devices.Offline));
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("lock A", "serial")]
    [InlineData("dismount A", "generation")]
    [InlineData("offline A", "generation")]
    [InlineData("offline A", "serial")]
    [InlineData("offline A", "path")]
    [InlineData("offline A", "absent")]
    [InlineData("offline A", "unknown")]
    public void ReplacementOrUncertaintyStopsSafeRemovalAndRecovery(string when, string change)
    {
        var devices = new Devices();
        devices.OnOperation = action =>
        {
            if (action != when)
            {
                return;
            }

            switch (change)
            {
                case "generation":
                    _ = devices.Table.Submit(() => devices.Disk, default);
                    break;
                case "serial":
                    devices.Identity = devices.Identity with { Serial = "replacement" };
                    break;
                case "path":
                    devices.Reply = number => new(number, devices.Disk.DiskSize, 4096, 0, devices.Disk.Flags, "other", null);
                    break;
                case "absent":
                    devices.Reply = _ => null;
                    break;
                case "unknown":
                    devices.Reply = _ => throw new IOException("Unknown identity");
                    break;
            }
        };

        var failure = Record.Exception(() => devices.RemoveDeviceSafe(7));
        Assert.True(failure is IOException or AggregateException);
        Assert.Equal(when, devices.Calls.Last());
        devices.AssertClosed();
    }

    [Fact]
    public void FailedRemovalCannotBringAReassignedVolumeOnline()
    {
        var devices = new Devices { Failure = "remove 7" };
        devices.ReadExtents = _ => devices.Offline.Count == 0 ? Extent() : Extent(3);
        var failure = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal("remove 7", failure.InnerExceptions[0].Message);
        Assert.Contains("extents changed", failure.InnerExceptions[1].ToString());
        Assert.DoesNotContain("online A", devices.Calls);
        Assert.Single(devices.Calls, action => action == "remove 7");
        devices.AssertClosed();
    }

    [Fact]
    public void MissingVolumesAndMissingAdapterDisksAreDifferent()
    {
        var devices = new Devices { Reply = _ => null };
        devices.RemoveDeviceSafe(7);
        Assert.Empty(devices.Calls);
        devices.Reply = number => new(number, 0, 0, 0, default, null, null);
        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.Empty(devices.Calls);

        devices.Reply = null;
        devices.OnOperation = action =>
        {
            if (action == "open A")
            {
                throw new DriveNotFoundException();
            }
        };
        var failure = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.IsType<DriveNotFoundException>(failure.InnerException);
        Assert.DoesNotContain("remove 7", devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void RemoveAllAttemptsEachOriginalTargetOnceEvenIfAnotherIsBusy()
    {
        var devices = new Devices { Failure = "lock A" };
        var failure = Assert.Throws<AggregateException>(() => devices.RemoveAllDevicesSafe([7, 8, 8]));
        Assert.Single(failure.InnerExceptions);
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.Single(devices.Calls, action => action == "remove 8");
        devices.AssertClosed();
    }

    [Fact]
    public void IdentityFailureAfterOfflineRequiresANewVerifiedAttempt()
    {
        var devices = new Devices();
        devices.OnOperation = action =>
        {
            if (action == "offline A")
            {
                devices.Reply = _ =>
                {
                    devices.Reply = null;
                    throw new IOException("Cannot confirm ownership");
                };
            }
        };

        var error = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal("Cannot confirm ownership", error.InnerExceptions[0].Message);
        Assert.Equal("A", Assert.Single(devices.Offline));
        Assert.Equal("offline A", devices.Calls.Last());
        devices.AssertClosed();

        devices.RemoveDeviceSafe(7);
        Assert.Single(devices.Calls, action => action == "remove 7");
        Assert.DoesNotContain("online A", devices.Calls);
    }

    [Fact]
    public void DisappearanceAfterFailedRemovePreservesTheOriginalError()
    {
        var devices = new Devices { Failure = "remove 7" };
        devices.OnOperation = action =>
        {
            if (action == "remove 7")
            {
                devices.Reply = _ => null;
            }
        };

        var error = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal("remove 7", error.InnerExceptions[0].Message);
        Assert.Single(devices.Calls, action => action == "remove 7");
        Assert.DoesNotContain("online A", devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void FailedNumberBasedRemovalDoesNotRetireTheOriginalAssignment()
    {
        var devices = new Devices { Failure = "lock A" };
        var original = devices.Table.Submit(() => devices.Disk, default);
        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.True(original.IsCurrent(_ => devices.Disk));
        devices.Failure = null;
        devices.RemoveAssigned(original, true);
        Assert.Equal("remove 7", devices.Calls.Last());
    }

    [Fact]
    public void RemoveAllSkipsAReusedNumberEvenWithTheSameGeometry()
    {
        var devices = new Devices();
        devices.OnOperation = action =>
        {
            if (action == "remove 8")
            {
                _ = devices.Table.Submit(() => devices.Disk, default);
            }
        };

        var failure = Assert.Throws<AggregateException>(() => devices.RemoveAllDevicesSafe([8, 7]));
        Assert.Single(failure.InnerExceptions);
        Assert.Equal(["remove 8"], devices.Calls);
    }

    [Fact]
    public void ExplicitForceSkipsVolumePreparation()
    {
        var devices = new Devices();
        devices.RemoveAssigned(devices.Table.Submit(() => devices.Disk, default), safe: false);
        Assert.Equal(["remove 7"], devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData("snapshot")]
    [InlineData("probe B")]
    [InlineData("state B")]
    [InlineData("open B")]
    [InlineData("filesystem B")]
    [InlineData("flush B")]
    [InlineData("lock B")]
    public void PreparationReleasesEveryLockOnFailureAndCanBeRetried(string failure)
    {
        var devices = new Devices { Failure = failure };
        devices.AddSecondVolume();
        var exception = Assert.Throws<IOException>(() => devices.Acquire());
        Assert.Contains(failure, exception.ToString());
        devices.AssertClosed();
        Assert.DoesNotContain(devices.Calls, action => action.StartsWith("offline") || action.StartsWith("remove"));

        devices.Failure = null;
        using (var retry = devices.Acquire())
        {
            Assert.Equal(["A", "B"], retry.Locked.Select(volume => volume.Name));
            Assert.All(retry.Locked, volume => Assert.False(volume.Handle.IsClosed));
        }

        devices.AssertClosed();
    }

    [Fact]
    public void MembershipChangeAfterFlushPreventsLock()
    {
        var devices = new Devices();
        devices.ReadExtents = _ => devices.Calls.Contains("flush A") ? Extent(3) : Extent();
        Assert.Throws<IOException>(() => devices.Acquire());
        Assert.Contains("flush A", devices.Calls);
        Assert.DoesNotContain("lock A", devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void EmptyAndReadOnlyDisksDoNotOpenVolumes()
    {
        var devices = new Devices();
        devices.Volumes.Clear();
        using var empty = devices.Acquire();
        devices.Identity = devices.Identity with { Writable = false };
        using var readOnly = devices.Acquire();
        Assert.Empty(empty.Unmounted);
        Assert.Empty(readOnly.Unmounted);
        Assert.Equal(["snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Fact]
    public void OnlyUnmountedVolumesAreTrackedByNormalizedNameAndExtents()
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        devices.Volumes.Add("a", Extent());
        devices.Volumes.Add("C", [.. Extent(2, 32768), .. Extent(2, 49152)]);
        devices.Volumes.Add("D", Extent(2, 65536));
        devices.Volumes.Add("E", Extent(2, 81920));
        devices.Volumes.Add("F", Extent(2, 98304));
        devices.Volumes.Add("G", Extent(2, 114688));
        devices.ReadExtents = name => name == "A" ? Extent() : devices.Volumes[name];
        devices.States["state A"] = RemovalState.Unmounted;
        devices.States["state C"] = RemovalState.Unmounted;
        devices.States["state D"] = RemovalState.ReadOnly;
        devices.States["state E"] = RemovalState.Offline;
        devices.States["state F"] = RemovalState.Locked;
        devices.States["filesystem G"] = RemovalState.Raw;

        using (var prepared = devices.Acquire())
        {
            Assert.Equal("B", Assert.Single(prepared.Locked).Name);
            Assert.Equal(["A", "C"], prepared.Unmounted.Select(volume => volume.Name));
            Assert.Equal(Extent(), prepared.Unmounted[0].Extents);
            Assert.Equal([.. Extent(2, 32768), .. Extent(2, 49152)], prepared.Unmounted[1].Extents);
            Assert.Equal(["open B", "open G"], devices.Calls.Where(action => action.StartsWith("open ")));
            Assert.Equal(11, devices.Handles.Count);
            Assert.Equal(["probe A", "probe B", "probe C", "probe D", "probe E", "probe F", "probe G", "probe A", "probe C"],
                         devices.Calls.Where(action => action.StartsWith("probe ")));
            Assert.Same(prepared.Locked[0].Handle, Assert.Single(devices.Handles.Keys, handle => !handle.IsClosed));
        }

        devices.AssertClosed();
    }

    [Fact]
    public void RetryAfterSecondLockDenialStartsWithFreshMountStates()
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        devices.Volumes.Add("C", Extent(2, 32768));
        devices.ReadExtents = name => name == "A" ? Extent() : devices.Volumes[name];
        devices.States["state A"] = RemovalState.Unmounted;
        devices.OnOperation = action =>
        {
            if (action == "lock C")
            {
                throw new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);
            }
        };

        var denied = Assert.Throws<DeviceRemovalPreparationException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal(DeviceRemovalRetryReason.VolumeLockDenied, denied.Reason);
        Assert.Equal(["lock B", "lock C"], devices.Calls.Where(action => action.StartsWith("lock ")));
        devices.AssertClosed();

        devices.Calls.Clear();
        devices.OnOperation = null;
        devices.States.Clear();
        devices.RetryDeviceRemoval(denied.Target, force: false);
        Assert.Single(devices.Calls, action => action == "probe A");
        Assert.Equal(["lock A", "lock B", "lock C"], devices.Calls.Where(action => action.StartsWith("lock ")));
        Assert.Equal("remove 7", devices.Calls.Last());
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true, false)]
    [InlineData(false, false)]
    [InlineData(true, true)]
    [InlineData(false, true)]
    public void RetryLocksAVolumeThatRemountsDuringAnotherLock(bool assigned, bool reverse)
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        devices.OnOperation = action =>
        {
            if (action == "lock B")
            {
                throw new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);
            }
        };

        var denied = Assert.Throws<DeviceRemovalPreparationException>(() => devices.RemoveSafely(assigned));
        Assert.Equal("B", denied.VolumeName);
        Assert.Contains("lock A", devices.Calls);
        devices.AssertClosed();

        // A's successful first lock dismounted it. On retry it finishes
        // mounting while B's lock is pending, as in the two-volume trace.
        devices.Calls.Clear();
        if (reverse)
        {
            devices.Volumes.Clear();
            devices.AddSecondVolume();
            devices.Volumes[@"A\"] = Extent();
        }

        devices.States["state A"] = RemovalState.Unmounted;
        devices.OnOperation = action =>
        {
            if (action == "lock B")
            {
                devices.States["state A"] = RemovalState.Writable;
            }
        };

        devices.RetryDeviceRemoval(denied.Target, force: false);
        Assert.Equal(["flush B", "lock B", "flush A", "lock A", "dismount B", "dismount A", "offline B", "offline A", "remove 7"],
                     devices.Calls.Where(action => action.Split(' ')[0] is "flush" or "lock" or "dismount" or "offline" or "remove"));
        Assert.Equal(reverse ? 1 : 2, devices.Calls.Count(action => action == "probe A"));
        Assert.Single(devices.Calls, action => action == "snapshot");
        devices.AssertClosed();
    }

    private static Devices WithUnmountedFirstVolume()
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        devices.States["state A"] = RemovalState.Unmounted;
        return devices;
    }

    [Fact]
    public void RecheckLocksOnlyNewlyMountedWritableFileSystems()
    {
        var devices = new Devices();
        devices.Volumes.Add("C", Extent(2, 32768));
        devices.Volumes.Add("D", Extent(2, 49152));
        devices.Volumes.Add("E", Extent(2, 65536));
        devices.AddSecondVolume();
        devices.ReadExtents = name => name == "A" ? Extent() : devices.Volumes[name];
        devices.States["state A"] = RemovalState.Unmounted;
        devices.States["state C"] = RemovalState.Unmounted;
        devices.States["state D"] = RemovalState.Unmounted;
        devices.States["state E"] = RemovalState.Unmounted;
        devices.OnOperation = action =>
        {
            if (action == "lock B")
            {
                devices.States.Clear();
                devices.States["state E"] = RemovalState.Unmounted;
                devices.States["filesystem D"] = RemovalState.Raw;
            }
        };

        using (var prepared = devices.Acquire())
        {
            Assert.Equal(["B", "A", "C"], prepared.Locked.Select(volume => volume.Name));
            Assert.All(prepared.Locked, volume => Assert.False(volume.Handle.IsClosed));
            Assert.Equal("E", Assert.Single(prepared.Unmounted).Name);
            Assert.Equal(["flush B", "flush A", "flush C"], devices.Calls.Where(action => action.StartsWith("flush ")));
            Assert.Single(devices.Calls, action => action == "filesystem D");
            Assert.DoesNotContain("open E", devices.Calls);
            Assert.Equal(2, devices.Calls.Count(action => action == "probe E"));
        }

        devices.AssertClosed();
    }

    [Theory]
    [InlineData("probe A")]
    [InlineData("state A")]
    [InlineData("open A")]
    [InlineData("filesystem A")]
    [InlineData("flush A")]
    [InlineData("lock A")]
    [InlineData("extents")]
    [InlineData("serial")]
    [InlineData("missing name")]
    public void FailedMountRecheckReleasesEarlierLocksBeforeExplicitDismount(string failure)
    {
        var devices = WithUnmountedFirstVolume();
        devices.OnOperation = action =>
        {
            if (action == "lock B")
            {
                devices.States.Clear();
                switch (failure)
                {
                    case "extents":
                        devices.ReadExtents = _ => Extent(3);
                        break;
                    case "serial":
                        devices.Identity = devices.Identity with { Serial = "other" };
                        break;
                    case "missing name":
                        devices.OnInspect = MissingName;
                        break;
                }
            }
            else if (action == failure && devices.Calls.Contains("lock B"))
            {
                throw new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED);
            }
        };

        var error = Assert.ThrowsAny<IOException>(() => devices.RemoveDeviceSafe(7));
        if (failure is "lock A" or "missing name")
        {
            var preparation = Assert.IsType<DeviceRemovalPreparationException>(error);
            Assert.Equal("A", preparation.VolumeName);
            var reason = failure == "lock A" ? DeviceRemovalRetryReason.VolumeLockDenied : DeviceRemovalRetryReason.DeviceNameUnavailable;
            Assert.Equal(reason, preparation.Reason);
        }
        else
        {
            _ = Assert.IsType<IOException>(error);
        }

        Assert.Contains("lock B", devices.Calls);
        Assert.DoesNotContain(devices.Calls, action => action.Split(' ')[0] is "dismount" or "offline" or "remove");
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true, ChildFailure.Address)]
    [InlineData(false, ChildFailure.Address)]
    [InlineData(true, ChildFailure.Open)]
    [InlineData(false, ChildFailure.Open)]
    public void MountRecheckSharesThePostFlushAllowance(bool alreadySpent, ChildFailure failure)
    {
        var devices = WithUnmountedFirstVolume();
        devices.OnOperation = action =>
        {
            if (action == "lock B")
            {
                devices.States.Clear();
            }
            else if (action == "flush A" || (alreadySpent && action == "flush B"))
            {
                InterruptNextInspection(devices, action == "flush A" ? failure : ChildFailure.Property);
            }
        };

        if (alreadySpent)
        {
            var error = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
            AssertChildFailure(error.InnerException, failure, 12);

            Assert.Equal("flush A", devices.Calls.Last());
        }
        else
        {
            devices.RemoveDeviceSafe(7);
            Assert.Single(devices.Calls, action => action == "lock A");
            Assert.Equal("remove 7", devices.Calls.Last());
        }

        Assert.Single(devices.Calls, action => action == "flush A");
        Assert.Single(devices.Calls, action => action == "lock B");
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void RemountDuringOfflineStopsRemovalAndRestoresOnlyTheNewlyOfflineVolume(bool assigned)
    {
        var devices = WithUnmountedFirstVolume();
        devices.Volumes.Add("C", Extent(2, 32768));
        devices.ReadExtents = name => name == "A" ? Extent() : devices.Volumes[name];
        devices.Offline.Add("C");
        devices.OnOperation = action =>
        {
            if (action == "offline B")
            {
                devices.States.Clear();
            }
        };

        var error = Assert.Throws<IOException>(() => devices.RemoveSafely(assigned));
        Assert.Contains("Volume A", error.Message);
        Assert.Equal(["lock B", "dismount B", "offline B", "online B"],
                     devices.Calls.Where(action => action.Split(' ')[0] is "lock" or "dismount" or "offline" or "online" or "remove"));
        Assert.Equal("C", Assert.Single(devices.Offline));
        Assert.DoesNotContain("open A", devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void FinalMountCheckCanStopRemovalEvenWithoutEarlierLocks(bool resume)
    {
        var devices = new Devices();
        var discovery = resume ? InterruptDiscovery(devices, childOpen: true) : null;
        devices.States["state A"] = RemovalState.Unmounted;
        var probes = 0;
        devices.OnOperation = action =>
        {
            if (action == "state A" && ++probes == 3)
            {
                devices.States.Clear();
            }
        };

        var error = discovery is null
            ? Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7))
            : Assert.Throws<IOException>(() => devices.ResumeDeviceRemoval(discovery.Target));
        Assert.Contains("Volume A", error.Message);
        Assert.Equal(["snapshot", "probe A", "state A", "probe A", "state A", "probe A", "state A"],
                     devices.Calls.Skip(resume ? 2 : 0));
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("missing")]
    [InlineData("extents")]
    [InlineData("state")]
    public void InconclusiveFinalProbeStopsRemovalWithoutOfferingForce(string failure)
    {
        var devices = WithUnmountedFirstVolume();
        devices.OnOperation = action =>
        {
            if (action == "offline B")
            {
                if (failure == "extents")
                {
                    devices.ReadExtents = name => name == "A" ? Extent(3) : Extent(2, 16384);
                }
                else
                {
                    devices.Failure = failure == "missing" ? "probe A" : "state A";
                }
            }
        };

        var error = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.Contains("volume A", error.Message);
        _ = Assert.IsType<IOException>(error.InnerException);
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.Equal("online B", devices.Calls.Last());
        Assert.Empty(devices.Offline);
        devices.AssertClosed();
    }

    [Fact]
    public void FailedRecoveryPreservesTheLateMountAndTheOnlineError()
    {
        var devices = WithUnmountedFirstVolume();
        devices.Failure = "online B";
        devices.OnOperation = action =>
        {
            if (action == "offline B")
            {
                devices.States.Clear();
            }
        };

        var errors = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7));
        Assert.Collection(errors.InnerExceptions,
            original => Assert.Contains("Volume A", Assert.IsType<IOException>(original).Message),
            recovery => Assert.Equal("online B", recovery.GetBaseException().Message));
        Assert.Equal("B", Assert.Single(devices.Offline));
        Assert.DoesNotContain("remove 7", devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void ReplacementDuringFinalMountCheckPreventsRemovalAndRecovery(bool reuseNumber)
    {
        var devices = WithUnmountedFirstVolume();
        devices.OnOperation = action =>
        {
            if (action == "state A" && devices.Offline.Contains("B"))
            {
                if (reuseNumber)
                {
                    _ = devices.Table.Submit(() => devices.Disk, default);
                }
                else
                {
                    devices.Identity = devices.Identity with { Serial = "replacement" };
                }
            }
        };

        var errors = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal(2, errors.InnerExceptions.Count);
        Assert.Equal("state A", devices.Calls.Last());
        Assert.Equal("B", Assert.Single(devices.Offline));
        devices.AssertClosed();
    }

    [Fact]
    public void StableUnmountedVolumeGetsOnlyThreeProbesAndNoDataOpen()
    {
        var devices = WithUnmountedFirstVolume();
        devices.RemoveAllDevicesSafe([7]);
        Assert.Equal([
            "snapshot", "probe A", "state A",
            "probe B", "state B", "open B", "filesystem B", "flush B", "lock B",
            "probe A", "state A", "dismount B", "offline B", "probe A", "state A", "remove 7"
        ], devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void ConfirmedForceStillOnlyVerifiesMembershipBeforeRemoving()
    {
        var devices = new Devices();
        devices.AddSecondVolume();
        devices.States["state B"] = RemovalState.Unmounted;
        var target = devices.BlockRemoval();
        devices.RetryDeviceRemoval(target, force: true);
        Assert.Equal(["snapshot", "remove 7"], devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void EquivalentNamesAreLockedOnceAndConflictingExtentsAreRejected()
    {
        var devices = new Devices();
        devices.Volumes.Add("a", Extent());
        using (var volumes = devices.Acquire())
        {
            Assert.Equal("A", Assert.Single(volumes.Locked).Name);
        }

        devices.Volumes["a"] = Extent(2, 0);
        Assert.Throws<IOException>(() => devices.Acquire());
        devices.AssertClosed();
    }

    [Fact]
    public void SpannedIncompleteOrReplacedVolumesCannotBeFlushed()
    {
        var devices = new Devices();
        devices.Volumes["B"] = [.. Extent(), .. Extent(3)];
        Assert.Throws<IOException>(() => devices.Acquire());
        devices.Volumes["B"] = [];
        Assert.Throws<IOException>(() => devices.Acquire());
        Assert.Empty(devices.Handles);
        devices.Volumes.Remove("B");
        var reads = 0;
        devices.ReadExtents = _ => ++reads == 1 ? Extent() : Extent(2, 0);
        Assert.Throws<IOException>(() => devices.Acquire());
        Assert.DoesNotContain("flush A", devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("state A", "ReadOnly")]
    [InlineData("state A", "Offline")]
    [InlineData("state A", "Locked")]
    [InlineData("state A", "Unmounted")]
    [InlineData("filesystem A", "Raw")]
    [InlineData("filesystem A", "ReadOnly")]
    public void IneligibleVolumesAreNotLocked(string operation, string state)
    {
        var devices = new Devices();
        devices.States.Add(operation, (RemovalState)Enum.Parse(typeof(RemovalState), state));
        using var volumes = devices.Acquire();
        Assert.Empty(volumes.Locked);
        Assert.DoesNotContain("flush A", devices.Calls);
        Assert.Equal(operation == "filesystem A", devices.Calls.Contains("open A"));
        devices.AssertClosed();
    }

    [Fact]
    public void NotReadyAndUnexpectedErrorsDoNotCountAsWriteProtection()
    {
        Assert.Equal(RemovalState.ReadOnly, NativeFileIO.RemovalWriteError(NativeConstants.ERROR_WRITE_PROTECT));
        Assert.Equal(RemovalState.Locked, NativeFileIO.RemovalWriteError(NativeConstants.FVE_E_LOCKED_VOLUME));
        Assert.Throws<Win32Exception>(() => NativeFileIO.RemovalWriteError(NativeConstants.ERROR_NOT_READY));
        Assert.Throws<Win32Exception>(() => NativeFileIO.RemovalWriteError(NativeConstants.ERROR_ACCESS_DENIED));
    }

    [Fact]
    public void FileSystemAttributesRequireACompleteCountedName()
    {
        var buffer = new byte[20];
        buffer[8] = 8;
        Encoding.Unicode.GetBytes("NTFS").CopyTo(buffer, 12);
        Assert.Equal(RemovalState.Writable, NativeFileIO.ParseRemovalFileSystem(buffer));
        buffer[2] = 8;
        Assert.Equal(RemovalState.ReadOnly, NativeFileIO.ParseRemovalFileSystem(buffer));
        buffer[8] = 6;
        Encoding.Unicode.GetBytes("RAW").CopyTo(buffer, 12);
        Assert.Equal(RemovalState.Raw, NativeFileIO.ParseRemovalFileSystem(buffer));
        foreach (var size in new byte[] { 0, 3, 10 })
        {
            buffer[8] = size;
            Assert.Throws<InvalidDataException>(() => NativeFileIO.ParseRemovalFileSystem(buffer));
        }
    }
}