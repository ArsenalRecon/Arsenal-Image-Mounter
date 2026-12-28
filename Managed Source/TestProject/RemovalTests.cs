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
using System.IO;
using System.Linq;
using System.Text;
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

    private sealed class Devices : DeviceRemoval
    {
        internal DeviceProperties Disk { get; } = new(7, 34 << 20, 4096, 0, DeviceFlags.TypeVM, null, null);
        internal AdapterAssignments Table { get; } = new();
        protected override AdapterAssignments Assignments => Table;
        internal Action<string>? OnOperation { get; set; }
        internal Action? OnInspect { get; set; }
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

        protected override DeviceProperties? Query(uint number)
        {
            if (Reply is not null)
            {
                return Reply(number);
            }

            return number == Disk.DeviceNumber ? Disk : new(number, Disk.DiskSize, 4096, 0, Disk.Flags, null, null);
        }

        protected override RemovalDisk Inspect(uint number)
        {
            OnInspect?.Invoke();
            return number == Disk.DeviceNumber ? Identity : new(new(1, number), number, DeviceType.Disk, "other", false);
        }

        protected override IReadOnlyDictionary<string, DiskExtent[]> Snapshot(RemovalDisk disk)
        {
            Assert.Equal(Identity, disk);
            Record("snapshot");
            return Volumes;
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
            => AcquireVolumes(Table.Submit(() => Disk, default), Identity, static () => { });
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

    private static void FailChildLookup(Exception error)
        => _ = DeviceRemoval.ResolveDevicePath(7, [12u], _ => throw error);

    private static void FailMembership(Exception error, DiskExtent[]? observed = null)
        => _ = NativeFileIO.CollectDiskVolumes(2, ["A", "B"], name => name == "A" && observed is not null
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

        Assert.Equal("original", DeviceRemoval.ResolveDevicePath(7, [1u, 2u], Identify));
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
        Assert.Equal(["snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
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