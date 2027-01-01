// Copyright (c) 2012-2022, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <https://www.ArsenalRecon.com>
// This source code and API are available under the terms of the Affero General Public
// License v3.
//
// Please see LICENSE.txt for full license terms, including the availability of
// proprietary exceptions.
// Questions, comments, or requests for clarification: https://ArsenalRecon.com/contact/
//

using Arsenal.ImageMounter.Devio.Server.Services;
using Arsenal.ImageMounter.IO.Devices;
using Arsenal.ImageMounter.IO.Native;
using Microsoft.Win32.SafeHandles;
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading;
using Xunit;
using static Arsenal.ImageMounter.OverlayProtocol;

namespace Arsenal.ImageMounter.Tests;

public sealed class OverlayRemovalTests
{
    private const int DiskFull = unchecked((int)0xC000007F);
    private const ulong Attachment = 0xABCDEF1234;
    private const ulong Attempt = 0x100000002;

    [Fact]
    public void LayoutMatchesFltstats()
    {
        Assert.Equal(0x88443404U, Statistics);
        Assert.Equal(0x8844F418U, Preparation);
        Assert.Equal(0x8844F41CU, ConfirmedRemove);
        Assert.Equal(0x8844F420U, BindOwner);
        Assert.Equal(744, Marshal.SizeOf<WriteFilterStatistics>());
        Assert.Equal(24, Marshal.SizeOf<Binding>());
        Assert.Equal(40, Marshal.SizeOf<Save>());
        Assert.Equal(48, Marshal.SizeOf<Remove>());
        Assert.Equal(16, Marshal.OffsetOf<Binding>(nameof(Binding.DiskHandle)).ToInt32());
        Assert.Equal(16, Marshal.OffsetOf<Save>(nameof(Save.AttachmentId)).ToInt32());
        Assert.Equal(24, Marshal.OffsetOf<Save>(nameof(Save.PreparationId)).ToInt32());
        Assert.Equal(32, Marshal.OffsetOf<Save>(nameof(Save.FailedOperation)).ToInt32());
        Assert.Equal(36, Marshal.OffsetOf<Save>(nameof(Save.Status)).ToInt32());
        Assert.Equal(12, Marshal.OffsetOf<Remove>(nameof(Remove.DeviceNumber)).ToInt32());
        Assert.Equal(16, Marshal.OffsetOf<Remove>(nameof(Remove.AttachmentId)).ToInt32());
        Assert.Equal(24, Marshal.OffsetOf<Remove>(nameof(Remove.PreparationId)).ToInt32());
        Assert.Equal(32, Marshal.OffsetOf<Remove>(nameof(Remove.AdapterHandle)).ToInt32());
        Assert.Equal(40, Marshal.OffsetOf<Remove>(nameof(Remove.Result)).ToInt32());
        Assert.Equal(44, Marshal.OffsetOf<Remove>(nameof(Remove.Status)).ToInt32());
    }

    private sealed class Driver : IOverlayRemovalTransport, IDisposable
    {
        internal readonly AdapterAssignments Assignments = new();
        internal readonly List<string> Calls = [];
        internal string? Name = @"\??\C:\test.diff";
        internal DeviceFlags Flags = DeviceFlags.WriteOverlay;
        internal uint FilterFlags = 0x101;
        internal int LastError;
        internal bool ZeroId;
        internal bool ZeroAttempt;
        internal bool Missing;
        internal bool ChangedDisk;
        internal bool ChangedPath;
        internal bool AccessDenied;
        internal string? Fault;
        internal int Error;
        internal int Length = -1;
        internal int Corrupt = -1;
        internal Result Discovery = Result.Ready;
        internal Result Persistence = Result.Prepared;
        internal Response Capability = Response.Supported;
        internal Response Removal = Response.Accepted;
        internal SafeFileHandle? Owner;
        private SafeFileHandle? disk;
        private uint deviceNumber;
        private ulong nextAttempt = Attempt;
        private (uint Number, ulong Attachment, ulong Attempt)? reservation;

        internal RemovalState WriteState(uint number, RemovalState original)
            => reservation?.Number == number ? RemovalState.ReadOnly : original;

        internal Action<string>? OnControl;
        internal readonly List<uint> Prepared = [];
        internal readonly List<uint> Committed = [];

        public SafeFileHandle Adapter { get; } = new(new IntPtr(-8), false);

        public DeviceProperties? Query(uint number)
            => Missing ? null : new(number, 1048576, 4096, 0, Flags, "image", Name);

        public OverlayDisk OpenDisk(uint number, FileAccess access)
        {
            Assert.True(disk is null || disk.IsClosed);
            var write = access == FileAccess.ReadWrite;
            Calls.Add(write ? "rw" : "inspect");
            if (write && AccessDenied)
            {
                throw new Win32Exception(5);
            }

            disk = new(new IntPtr(write ? 132 : 128), false);
            deviceNumber = number;
            var identity = number == 7
                ? new RemovalDisk(new(1, number), 2, DeviceType.Disk, write && ChangedDisk ? "other" : "original", true)
                : new RemovalDisk(new(1, number), number, DeviceType.Disk, "other", false);
            return new(disk, disk, identity, new(13, write && ChangedPath ? "changed" : "pdo"));
        }

        public SafeFileHandle OpenOwner(string path)
        {
            Assert.Equal(@"\\?\GLOBALROOT\Device\AIMWrFltrOwner-000000ABCDEF1234", path);
            Assert.False(disk!.IsClosed);
            Assert.True(Owner is null || Owner.IsClosed);
            return Owner = new(new IntPtr(136), false);
        }

        public void RemoveLegacy(uint number)
        {
            Assert.Equal(7U, number);
            Calls.Add("legacy");
        }

        public int Control(SafeFileHandle handle, uint code, Span<byte> buffer, out uint bytes)
        {
            Assert.False(handle.IsClosed);
            var words = MemoryMarshal.Cast<byte, uint>(buffer);
            var ids = MemoryMarshal.Cast<byte, ulong>(buffer);
            bytes = (uint)buffer.Length;
            if (code != Statistics)
            {
                Assert.Equal(bytes, words[0]);
                Assert.Equal(1U, words[1]);
            }

            string call;
            switch (code)
            {
                case Statistics:
                    Assert.Same(disk, handle);
                    call = "stats";
                    words[0] = 744;
                    words[1] = FilterFlags;
                    words[2] = unchecked((uint)LastError);
                    break;
                case BindOwner:
                    Assert.Same(Owner, handle);
                    Assert.False(disk!.IsClosed);
                    Assert.Equal(Attachment, ids[1]);
                    Assert.Equal(132UL, ids[2]);
                    ids[2] = 0;
                    call = "bind";
                    break;
                case Preparation:
                    Assert.Equal(0U, words[3]);
                    Assert.Equal(0UL, ids[4]);
                    if (words[2] == 1)
                    {
                        Assert.Same(disk, handle);
                        Assert.Equal(0UL, ids[2]);
                        Assert.Equal(0UL, ids[3]);
                        words[3] = (uint)Discovery;
                        ids[2] = Discovery == Result.Ready && !ZeroId ? Attachment : 0;
                        call = "query";
                    }
                    else
                    {
                        Assert.Same(Owner, handle);
                        Assert.True(disk!.IsClosed);
                        Assert.Equal(Attachment, ids[2]);
                        if (words[2] == 2)
                        {
                            Assert.Equal(0UL, ids[3]);
                            words[3] = (uint)Persistence;
                            if (Persistence == Result.Prepared && !ZeroAttempt)
                            {
                                Assert.Null(reservation);
                                ids[3] = nextAttempt++;
                                reservation = (deviceNumber, ids[2], ids[3]);
                            }

                            if (Persistence == Result.Failed)
                            {
                                words[8] = 6;
                                words[9] = unchecked((uint)DiskFull);
                            }

                            Prepared.Add(deviceNumber);
                            call = "prepare";
                        }
                        else
                        {
                            Assert.Equal(3U, words[2]);
                            Assert.Equal((deviceNumber, ids[2], ids[3]), reservation);
                            words[3] = (uint)Result.Aborted;
                            if (Fault != "abort")
                            {
                                reservation = null;
                            }

                            call = "abort";
                        }
                    }

                    break;
                default:
                    Assert.Equal(ConfirmedRemove, code);
                    Assert.Same(Owner, handle);
                    Assert.True(disk!.IsClosed);
                    Assert.Equal(deviceNumber, words[3]);
                    Assert.Equal(Attachment, ids[2]);
                    Assert.Equal(0xFFFFFFF8UL, ids[4]);
                    Assert.Equal(0UL, ids[5]);
                    ids[4] = 0;
                    var probe = words[2] == 1;
                    Assert.Equal(probe ? 1U : 2U, words[2]);
                    if (probe)
                    {
                        Assert.Equal(0UL, ids[3]);
                    }
                    else
                    {
                        Assert.Equal((deviceNumber, ids[2], ids[3]), reservation);
                        if (Removal == Response.Accepted && Fault != "commit")
                        {
                            reservation = null;
                        }
                    }

                    var result = probe ? Capability : Removal;
                    words[10] = (uint)result;
                    words[11] = result == Response.Refused ? 0xC0000034 : 0;
                    if (!probe)
                    {
                        Committed.Add(words[3]);
                    }

                    call = probe ? "capability" : "commit";
                    break;
            }

            Calls.Add(call);
            OnControl?.Invoke(call);
            if (Fault != call)
            {
                return 0;
            }

            if (Corrupt >= 0)
            {
                buffer[Corrupt] ^= 1;
            }

            if (Length >= 0)
            {
                bytes = (uint)Length;
            }

            return Error;
        }

        internal OverlayRemovalOperation Start() => OverlayRemovalOperation.Prepare(this, Assignments, 7);

        public void Dispose()
        {
            Assert.True(disk is null || disk.IsClosed);
            Assert.True(Owner is null || Owner.IsClosed);
            Adapter.Dispose();
        }
    }

    private static RemovalTests.Devices SafeDisk(Driver driver)
    {
        var devices = new RemovalTests.Devices
        {
            Disk = driver.Query(7)!,
            Transport = driver,
            Reply = driver.Query,
            WriteState = driver.WriteState
        };
        driver.OnControl = call =>
        {
            devices.AssertClosed();
            devices.Calls.Add(call);
        };
        return devices;
    }

    [Fact]
    public void PreparationProtectsOnlyTheReservedDiskUntilWithdrawal()
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        var original = devices.InspectDisk(7);
        Assert.True(original.Writable);

        using (var sibling = OverlayRemovalOperation.Prepare(driver, driver.Assignments, 8))
        {
            Assert.Equal(original, devices.InspectDisk(7));
            sibling.Abort();
            Assert.True(sibling.AbortConfirmed);
        }

        using var attempt = driver.Start();
        Assert.Equal(original with { Writable = false }, devices.InspectDisk(7));
        Assert.Equal(original, devices.Identity);
        attempt.Abort();
        Assert.True(attempt.AbortConfirmed);
        Assert.Equal(original, devices.InspectDisk(7));

        driver.Persistence = Result.Failed;
        Assert.Throws<OverlayPersistenceException>(driver.Start);
        Assert.Equal(original, devices.InspectDisk(7));
    }

    [Theory]
    [InlineData("raw")]
    [InlineData("mounted")]
    [InlineData("unmounted")]
    public void ConfirmedRemovalAllowsOnlyThePreparedWriteTransition(string layout)
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        if (layout == "raw")
        {
            devices.Volumes.Clear();
        }
        else if (layout == "unmounted")
        {
            devices.States["state A"] = RemovalState.Unmounted;
        }

        devices.RemoveDeviceSafe(7);
        if (layout == "unmounted")
        {
            Assert.Equal(3, devices.Calls.Count(call => call == "probe A"));
        }

        Assert.Equal([7U], driver.Prepared);
        Assert.Equal([7U], driver.Committed);
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.DoesNotContain("abort", driver.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("address")]
    [InlineData("number")]
    [InlineData("type")]
    [InlineData("serial")]
    [InlineData("child")]
    [InlineData("path")]
    [InlineData("generation")]
    [InlineData("missing")]
    [InlineData("query")]
    [InlineData("writable")]
    [InlineData("locked")]
    [InlineData("offline")]
    public void PreparedDiskRequiresTheSameProtectedAttachment(string change)
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        devices.Volumes.Clear();
        driver.OnControl += call =>
        {
            if (call != "prepare")
            {
                return;
            }

            var disk = devices.Identity;
            devices.Identity = change switch
            {
                "address" => disk with { Address = new(2, 7) },
                "number" => disk with { Number = 3 },
                "type" => disk with { Type = DeviceType.CdRom },
                "serial" => disk with { Serial = null },
                _ => disk
            };
            switch (change)
            {
                case "child":
                    devices.Target = devices.Target with { Child = 14 };
                    break;
                case "path":
                    devices.Target = devices.Target with { NtPath = "changed" };
                    break;
                case "generation":
                    _ = devices.Table.Submit(() => devices.Disk, default);
                    break;
                case "missing":
                    driver.Missing = true;
                    break;
                case "query":
                    devices.WriteState = (_, _) => throw new IOException("unavailable");
                    break;
                case "writable":
                    devices.WriteState = (_, _) => RemovalState.Writable;
                    break;
                case "locked":
                    devices.WriteState = (_, _) => RemovalState.Locked;
                    break;
                case "offline":
                    devices.WriteState = (_, _) => RemovalState.Offline;
                    break;
            }
        };

        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.Single(driver.Calls, call => call == "abort");
        Assert.Empty(driver.Committed);
        Assert.DoesNotContain("remove 7", devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(1)]
    [InlineData(2)]
    public void SkippedVolumeAndFinalCheckBothRequireProtection(int loseProtectionAt)
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        devices.States["state A"] = RemovalState.Unmounted;
        var checks = 0;
        driver.OnControl += call =>
        {
            if (call == "prepare")
            {
                devices.WriteState = (_, _) => ++checks == loseProtectionAt ? RemovalState.Writable : RemovalState.ReadOnly;
            }
        };

        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal(loseProtectionAt, checks);
        Assert.Equal(loseProtectionAt + 1, devices.Calls.Count(call => call == "probe A"));
        Assert.Single(driver.Calls, call => call == "abort");
        Assert.Empty(driver.Committed);
        devices.AssertClosed();
    }

    private sealed class Service(RemovalTests.Devices devices) : DevioNoneService(4096)
    {
        internal override void RemoveAssignment(AdapterAssignments.Assignment target, bool safe)
            => devices.RemoveAssigned(target, safe);
    }

    [Theory]
    [InlineData("single")]
    [InlineData("assigned")]
    [InlineData("retry")]
    [InlineData("rollback")]
    [InlineData("all")]
    [InlineData("resume")]
    [InlineData("mixed resume")]
    public void SafePathsPrepareOnceAfterOfflineAndCommitOnce(string path)
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        devices.AddSecondVolume();
        switch (path)
        {
            case "resume":
            case "mixed resume":
                var discovery = RemovalTests.InterruptDiscovery(devices, childOpen: path == "mixed resume");
                Assert.Empty(driver.Calls);
                devices.ResumeDeviceRemoval(discovery.Target);
                break;
            case "retry":
                var retry = devices.BlockRemoval();
                Assert.Empty(driver.Calls);
                devices.Transport = null;
                Assert.Throws<InvalidOperationException>(() => devices.RetryDeviceRemoval(retry, force: false));
                devices.Transport = driver;
                devices.RetryDeviceRemoval(retry, force: false);
                break;
            case "rollback":
                var assignment = devices.Table.Submit(() => devices.Disk, default);
                Assert.Equal(DeviceRollbackResult.Removed, devices.RollbackDevice(new(assignment), out _));
                break;
            case "all":
                devices.RemoveAllDevicesSafe([7, 7]);
                break;
            default:
                devices.RemoveSafely(path == "assigned");
                break;
        }

        Assert.Equal(["dismount A", "dismount B", "offline A", "offline B", "stats", "query", "bind", "capability", "prepare", "commit"],
            devices.Calls.SkipWhile(call => call != "dismount A"));
        Assert.True(driver.Owner!.IsClosed);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void DiscoveryCannotResumeWithoutTheOriginalOverlayConfirmation(bool childOpen)
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        devices.AddSecondVolume();
        var discovery = RemovalTests.InterruptDiscovery(devices, childOpen);
        devices.Transport = null;

        var failure = Assert.Throws<IOException>(() => devices.ResumeDeviceRemoval(discovery.Target));
        Assert.IsType<InvalidOperationException>(Assert.IsType<AggregateException>(failure.InnerException).InnerExceptions.Last());
        Assert.Empty(driver.Calls);
        Assert.Equal(["snapshot", "snapshot"], devices.Calls);
        Assert.Empty(devices.Handles);
    }

    [Theory]
    [InlineData(null)]
    [InlineData(RemovalTests.ChildFailure.Property)]
    [InlineData(RemovalTests.ChildFailure.Open)]
    [InlineData(RemovalTests.ChildFailure.Address)]
    public void ServiceKeepsOriginalAssignmentAfterFailedSaveAndCanRetry(RemovalTests.ChildFailure? failure)
    {
        using var driver = new Driver { Persistence = Result.Failed };
        var devices = SafeDisk(driver);
        devices.AddSecondVolume();
        var interrupted = false;
        devices.OnOperation = operation =>
        {
            if (operation == "flush B" && failure is { } cause)
            {
                RemovalTests.InterruptNextInspection(devices, cause, () => interrupted = true);
            }
        };
        using var service = new Service(devices);
        service.AcceptLegacyDevice(devices.Table.Submit(() => devices.Disk, default));
        var error = Assert.Throws<OverlayPersistenceException>(service.RemoveDeviceSafe);
        Assert.Equal(7U, error.DeviceNumber);
        Assert.Equal(OverlaySaveStep.Flush, error.FailedOperation);
        Assert.Equal(DiskFull, error.NativeStatus);
        Assert.Equal(OverlayRemovalResult.NotSubmitted, error.RemovalResult);
        Assert.True(service.HasDiskDevice);
        Assert.True(driver.Owner!.IsClosed);
        Assert.Equal(failure.HasValue, interrupted);
        Assert.Single(devices.Calls, call => call == "flush B");
        Assert.Single(devices.Calls, call => call == "lock B");
        Assert.Single(devices.Calls, call => call == "dismount B");
        Assert.Single(devices.Calls, call => call == "offline B");
        Assert.Single(driver.Calls, call => call == "prepare");
        Assert.Equal(["online B", "online A"], devices.Calls.Where(call => call.StartsWith("online ", StringComparison.Ordinal)));
        Assert.DoesNotContain("commit", driver.Calls);
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.Empty(devices.Offline);
        devices.AssertClosed();

        devices.OnOperation = null;
        driver.Persistence = Result.Prepared;
        service.RemoveDeviceSafe();
        Assert.False(service.HasDiskDevice);
        Assert.Single(driver.Calls, call => call == "commit");
        Assert.DoesNotContain("remove 7", devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void MissingTargetCannotStandInForConfirmation()
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        var original = devices.Table.Submit(() => devices.Disk, default);
        driver.Missing = true;
        Assert.Throws<OverlayPersistenceException>(() => devices.RemoveAssigned(original, safe: true));
        Assert.Throws<OverlayPersistenceException>(() => devices.RemoveDeviceSafe(7));
        var all = Assert.Throws<AggregateException>(() => devices.RemoveAllDevicesSafe([7]));
        var failure = Assert.IsType<OverlayPersistenceException>(Assert.Single(all.InnerExceptions));
        Assert.Equal(7U, failure.DeviceNumber);
        Assert.Equal(OverlayRemovalResult.NotSubmitted, failure.RemovalResult);
        Assert.Empty(driver.Calls);
        Assert.Empty(devices.Calls);
    }

    [Fact]
    public void MixedRemoveAllContinuesWithSecondRetainedDisk()
    {
        using var driver = new Driver { Persistence = Result.Failed };
        var devices = SafeDisk(driver);
        driver.OnControl += call =>
        {
            if (call == "prepare")
            {
                driver.Persistence = Result.Prepared;
            }
        };
        var failures = Assert.Throws<AggregateException>(() => devices.RemoveAllDevicesSafe([7, 8, 7, 8]));
        var failed = Assert.IsType<OverlayPersistenceException>(Assert.Single(failures.InnerExceptions));
        Assert.Equal(7U, failed.DeviceNumber);
        Assert.Equal(DiskFull, failed.NativeStatus);
        Assert.Equal([7U, 8U], driver.Prepared);
        Assert.Equal([8U], driver.Committed);
        Assert.Empty(devices.Offline);
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.DoesNotContain("remove 8", devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("plain")]
    [InlineData("ram")]
    [InlineData("disposable")]
    [InlineData("legacy")]
    [InlineData("force")]
    public void ExistingRemovalPathsDoNotSubmitConfirmedRequests(string kind)
    {
        using var driver = new Driver();
        if (kind == "plain")
        {
            driver.Flags = DeviceFlags.TypeVM;
            driver.Name = null;
        }
        else if (kind == "ram")
        {
            driver.Name = @"\??\awealloc\??\C:\temp\preload.diff";
        }
        else if (kind == "disposable")
        {
            driver.FilterFlags |= 0x10000;
        }

        var devices = SafeDisk(driver);
        if (kind == "legacy")
        {
            devices.Transport = null;
        }

        if (kind == "force")
        {
            devices.RetryDeviceRemoval(devices.BlockRemoval(), force: true);
        }
        else
        {
            devices.RemoveDeviceSafe(7);
        }

        Assert.Single(devices.Calls, call => call == "remove 7");
        Assert.Empty(driver.Prepared);
        Assert.Empty(driver.Committed);
        Assert.DoesNotContain("rw", driver.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void ConfirmationCannotDowngradeToLegacy(bool unsupported)
    {
        using var driver = new Driver { Discovery = unsupported ? Result.Ready : Result.Unavailable, Capability = Response.Unsupported };
        var devices = SafeDisk(driver);
        var failure = Assert.Throws<OverlayPersistenceException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal(unsupported ? OverlaySaveResult.Unsupported : OverlaySaveResult.Unavailable, failure.SaveResult);
        Assert.Equal(OverlayRemovalResult.NotSubmitted, failure.RemovalResult);
        Assert.Empty(driver.Prepared);
        Assert.Empty(driver.Committed);
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.Empty(devices.Offline);
        devices.AssertClosed();
    }

    [Fact]
    public void PartialOfflineFailurePrecedesOverlayAndRestoresOnlyFirstVolume()
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        devices.AddSecondVolume();
        devices.Failure = "offline B";
        Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.Empty(driver.Calls);
        Assert.Equal("online A", devices.Calls.Last());
        Assert.Empty(devices.Offline);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void RemountDuringSaveAbortsBeforeRestoringEvenWithoutEarlierLocks(bool locked)
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        if (locked)
        {
            devices.AddSecondVolume();
        }

        devices.States["state A"] = RemovalState.Unmounted;
        driver.OnControl += call =>
        {
            if (call == "prepare")
            {
                devices.States.Clear();
            }
            else if (call == "abort")
            {
                devices.OnInspect = () => devices.Calls.Add("revalidate");
            }
        };
        var error = Assert.Throws<IOException>(() => devices.RemoveDeviceSafe(7));
        Assert.Contains("mounted during removal", error.Message);
        Assert.Equal(3, devices.Calls.Count(call => call == "probe A"));
        Assert.True(devices.Calls.IndexOf("prepare") < devices.Calls.LastIndexOf("probe A"));
        Assert.True(devices.Calls.IndexOf("abort") > devices.Calls.LastIndexOf("probe A"));
        Assert.Equal("revalidate", devices.Calls[devices.Calls.IndexOf("abort") + 1]);
        Assert.Equal(locked ? "online B" : "revalidate", devices.Calls.Last());
        Assert.Empty(driver.Committed);
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.True(driver.Owner!.IsClosed);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("prepare")]
    [InlineData("commit")]
    public void CancellationRespectsDecisionBoundaryOnRawDisk(string boundary)
    {
        using var driver = new Driver();
        using var cancel = new CancellationTokenSource();
        var devices = SafeDisk(driver);
        devices.Volumes.Clear();
        driver.OnControl += call =>
        {
            if (call == boundary)
            {
                cancel.Cancel();
            }
        };
        if (boundary == "prepare")
        {
            Assert.Throws<OperationCanceledException>(() => devices.RemoveDeviceSafe(7, cancel.Token));
            Assert.Empty(driver.Committed);
            Assert.Single(driver.Calls, call => call == "abort");
        }
        else
        {
            devices.RemoveDeviceSafe(7, cancel.Token);
            Assert.Equal([7U], driver.Committed);
            Assert.DoesNotContain("abort", driver.Calls);
        }

        Assert.True(driver.Owner!.IsClosed);
        Assert.Equal([7U], driver.Prepared);
        Assert.DoesNotContain("remove 7", devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("cancel")]
    [InlineData("refused")]
    [InlineData("lost")]
    public void RawDiskIsRevalidatedAfterEveryConfirmedWithdrawal(string reason)
    {
        using var driver = new Driver
        {
            Removal = reason == "refused" ? Response.Refused : Response.Accepted,
            Fault = reason == "lost" ? "commit" : null,
            Length = 0
        };
        using var cancel = new CancellationTokenSource();
        var devices = SafeDisk(driver);
        devices.Volumes.Clear();
        driver.OnControl += call =>
        {
            if (call == "prepare" && reason == "cancel")
            {
                cancel.Cancel();
            }
            else if (call == "abort")
            {
                devices.OnInspect = () => devices.Calls.Add("revalidate");
            }
        };

        if (reason == "cancel")
        {
            Assert.Throws<OperationCanceledException>(() => devices.RemoveDeviceSafe(7, cancel.Token));
            Assert.Empty(driver.Committed);
        }
        else
        {
            var error = Assert.Throws<OverlayPersistenceException>(() => devices.RemoveDeviceSafe(7));
            Assert.True(error.AbortConfirmed);
            Assert.Equal([7U], driver.Committed);
        }

        Assert.Equal(["abort", "revalidate"], devices.Calls.SkipWhile(call => call != "abort"));
        Assert.DoesNotContain("remove 7", devices.Calls);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("protected")]
    [InlineData("child")]
    [InlineData("path")]
    [InlineData("extents")]
    [InlineData("reused")]
    [InlineData("serial")]
    public void WithdrawalCannotAuthorizeRestorationOnChangedDisk(string change)
    {
        using var driver = new Driver();
        using var cancel = new CancellationTokenSource();
        var devices = SafeDisk(driver);
        driver.OnControl += call =>
        {
            if (call == "prepare")
            {
                cancel.Cancel();
            }
            else if (call == "abort")
            {
                switch (change)
                {
                    case "protected":
                        devices.WriteState = (_, _) => RemovalState.ReadOnly;
                        break;
                    case "child":
                        devices.Target = devices.Target with { Child = 14 };
                        break;
                    case "path":
                        devices.Target = devices.Target with { NtPath = "changed" };
                        break;
                    case "extents":
                        devices.ReadExtents = _ => [];
                        break;
                    case "reused":
                        _ = devices.Table.Submit(() => devices.Disk, default);
                        break;
                    case "serial":
                        devices.Identity = devices.Identity with { Serial = "replacement" };
                        break;
                }
            }
        };

        var errors = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7, cancel.Token));
        Assert.IsType<OperationCanceledException>(errors.InnerExceptions[0]);
        Assert.IsType<IOException>(errors.InnerExceptions[1]);
        Assert.Single(driver.Calls, call => call == "abort");
        Assert.Empty(driver.Committed);
        Assert.Equal("A", Assert.Single(devices.Offline));
        Assert.DoesNotContain("online A", devices.Calls);
        Assert.DoesNotContain("remove 7", devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void WithdrawalRequiresOriginalWriteStateEvenForReadOnlyDisk()
    {
        using var driver = new Driver();
        using var cancel = new CancellationTokenSource();
        var devices = SafeDisk(driver);
        driver.OnControl += call =>
        {
            if (call == "prepare")
            {
                cancel.Cancel();
            }
            else if (call == "abort")
            {
                devices.WriteState = (_, _) => RemovalState.Locked;
            }
        };

        var errors = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(8, cancel.Token));
        Assert.IsType<OperationCanceledException>(errors.InnerExceptions[0]);
        Assert.IsType<IOException>(errors.InnerExceptions[1]);
        Assert.Single(driver.Calls, call => call == "abort");
        Assert.Empty(driver.Committed);
        Assert.DoesNotContain("remove 8", devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void CancellationAtFinalCheckAbortsBeforeRollback()
    {
        using var driver = new Driver();
        using var cancel = new CancellationTokenSource();
        var devices = SafeDisk(driver);
        driver.OnControl += call =>
        {
            if (call == "prepare")
            {
                devices.OnInspect = cancel.Cancel;
            }
        };
        Assert.Throws<OperationCanceledException>(() => devices.RemoveDeviceSafe(7, cancel.Token));
        Assert.Equal("online A", devices.Calls.Last());
        Assert.Single(driver.Calls, call => call == "abort");
        Assert.Empty(driver.Committed);
        Assert.Empty(devices.Offline);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void RefusalOrLostReplyRequiresAbortBeforeRestoration(bool refused)
    {
        using var driver = new Driver
        {
            Removal = refused ? Response.Refused : Response.Accepted,
            Fault = refused ? null : "commit",
            Length = 0
        };
        var devices = SafeDisk(driver);
        devices.AddSecondVolume();
        var error = Assert.Throws<OverlayPersistenceException>(() => devices.RemoveDeviceSafe(7));
        Assert.Equal(OverlaySaveResult.Prepared, error.SaveResult);
        Assert.Equal(refused ? OverlayRemovalResult.Refused : OverlayRemovalResult.Indeterminate, error.RemovalResult);
        Assert.True(error.AbortConfirmed);
        Assert.Equal(["commit", "abort", "online B", "online A"],
            devices.Calls.Where(call => call is "commit" or "abort" or "online A" or "online B"));
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.Empty(devices.Offline);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void UncertainCommitAndFailedAbortPreserveBothErrorsAndNeverRestore(bool raw)
    {
        using var driver = new Driver { Removal = Response.Indeterminate, Fault = "abort", Corrupt = 24 };
        var devices = SafeDisk(driver);
        if (raw)
        {
            devices.Volumes.Clear();
        }

        var errors = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7));
        var error = Assert.IsType<OverlayPersistenceException>(errors.InnerExceptions[0]);
        Assert.Equal(OverlayRemovalResult.Indeterminate, error.RemovalResult);
        Assert.False(error.AbortConfirmed);
        Assert.IsType<OverlayPersistenceException>(errors.InnerExceptions[1]);
        Assert.Equal(raw ? 0 : 1, devices.Offline.Count);
        Assert.Equal("abort", devices.Calls.Last());
        Assert.Equal([7U], driver.Committed);
        Assert.True(driver.Owner!.IsClosed);
        devices.AssertClosed();
    }

    [Theory]
    [InlineData("before")]
    [InlineData("prepare")]
    [InlineData("path")]
    [InlineData("abort")]
    [InlineData("transient")]
    public void IdentityChangesPreventRollbackToReplacement(string when)
    {
        using var driver = new Driver { Removal = Response.Indeterminate };
        var devices = SafeDisk(driver);
        if (when == "before")
        {
            devices.Identity = devices.Identity with { Serial = "different" };
        }

        var original = devices.Target;
        driver.OnControl += call =>
        {
            if (call == when)
            {
                _ = devices.Table.Submit(() => devices.Disk, default);
            }
            else if (call == "prepare" && when is "path" or "transient")
            {
                devices.Target = new(25, "replacement");
            }
            else if (call == "abort" && when == "transient")
            {
                devices.Target = original;
            }
        };
        var error = Assert.Throws<AggregateException>(() => devices.RemoveDeviceSafe(7));
        Assert.NotEmpty(error.InnerExceptions);
        Assert.Equal("A", Assert.Single(devices.Offline));
        Assert.DoesNotContain("online A", devices.Calls);
        Assert.DoesNotContain("remove 7", devices.Calls);
        Assert.Equal(when == "abort" ? 1 : 0, driver.Committed.Count);
        Assert.Equal(when == "before" ? 0 : 1, driver.Calls.Count(call => call == "abort"));
        devices.AssertClosed();
    }

    [Fact]
    public void CancellationBetweenDisksLeavesAcceptedDiskAlone()
    {
        using var driver = new Driver();
        using var cancel = new CancellationTokenSource();
        var devices = SafeDisk(driver);
        driver.OnControl += call =>
        {
            if (call == "commit")
            {
                cancel.Cancel();
            }
        };
        Assert.Throws<OperationCanceledException>(() => devices.RemoveAllDevicesSafe([7, 8], cancel.Token));
        Assert.Equal([7U], driver.Prepared);
        Assert.Equal([7U], driver.Committed);
        Assert.DoesNotContain("abort", driver.Calls);
        Assert.DoesNotContain("online A", devices.Calls);
        devices.AssertClosed();
    }

    [Fact]
    public void CancellationAfterFailedSavePreservesPrimaryAndOnlineErrors()
    {
        using var driver = new Driver { Persistence = Result.Failed };
        using var cancel = new CancellationTokenSource();
        var devices = SafeDisk(driver);
        devices.AddSecondVolume();
        devices.Failure = "online B";
        devices.OnOperation = call =>
        {
            if (call == "online A")
            {
                cancel.Cancel();
            }
        };
        var errors = Assert.Throws<AggregateException>(() => devices.RemoveAllDevicesSafe([7, 8], cancel.Token));
        Assert.Collection(errors.Flatten().InnerExceptions,
            save => Assert.Equal(DiskFull, Assert.IsType<OverlayPersistenceException>(save).NativeStatus),
            online => Assert.Equal("online B", online.GetBaseException().Message));
        Assert.Equal("B", Assert.Single(devices.Offline));
        Assert.Equal([7U], driver.Prepared);
        Assert.Empty(driver.Committed);
        devices.AssertClosed();
    }

    [Fact]
    public void SaveDoesNotHoldAssignmentGate()
    {
        using var driver = new Driver();
        var devices = SafeDisk(driver);
        driver.OnControl += call =>
        {
            if (call == "prepare")
            {
                var worker = new Thread(() => devices.Table.Capture(8, driver.Query)) { IsBackground = true };
                worker.Start();
                Assert.True(worker.Join(TimeSpan.FromSeconds(5)));
            }
        };
        devices.RemoveDeviceSafe(7);
        Assert.Equal([7U], driver.Committed);
    }

    [Fact]
    public void AcceptanceClosesOwnerImmediatelyAndCannotBeRetriedOrAborted()
    {
        using var driver = new Driver();
        using var attempt = driver.Start();
        Assert.Equal(OverlaySaveResult.Prepared, attempt.SaveResult);
        Assert.Equal(OverlayRemovalResult.NotSubmitted, attempt.RemovalResult);
        Assert.False(driver.Owner!.IsClosed);
        Assert.Throws<InvalidOperationException>(attempt.RemoveUnverified);
        attempt.Remove();
        Assert.True(driver.Owner.IsClosed);
        Assert.Equal(OverlayRemovalResult.Accepted, attempt.RemovalResult);
        Assert.Throws<InvalidOperationException>(attempt.Abort);
        Assert.Throws<InvalidOperationException>(attempt.Remove);
        attempt.Dispose();
        Assert.Equal(["inspect", "stats", "rw", "query", "bind", "capability", "prepare", "commit"], driver.Calls);
    }

    [Theory]
    [InlineData(null)]
    [InlineData(@"\??\AWEAlloc")]
    [InlineData(@"\\?\awealloc\??\C:\temp\preload.diff")]
    [InlineData(@"\Device\AweAlloc")]
    public void PlainAndRamDisksSkipFilterAccess(string? name)
    {
        using var driver = new Driver { Name = name, Flags = name is null ? 0 : DeviceFlags.WriteOverlay };
        using var attempt = driver.Start();
        Assert.Equal(OverlaySaveResult.NotRequired, attempt.SaveResult);
        Assert.Throws<InvalidOperationException>(attempt.RemoveUnverified);
        Assert.Empty(driver.Calls);
    }

    [Fact]
    public void DeleteOnCloseUsesOnlyInspection()
    {
        using var driver = new Driver { FilterFlags = 0x10101, Name = @"\??\awealloc.diff" };
        using var attempt = driver.Start();
        Assert.Equal(OverlaySaveResult.NotRequired, attempt.SaveResult);
        Assert.Equal(["inspect", "stats"], driver.Calls);
    }

    [Fact]
    public void IncompleteOrChangedIdentityCannotBind()
    {
        using var driver = new Driver { Name = null };
        Assert.Throws<OverlayPersistenceException>(driver.Start);
        driver.Name = @"\??\C:\awealloc\file";
        driver.FilterFlags = 0;
        Assert.Throws<OverlayPersistenceException>(driver.Start);
        driver.FilterFlags = 0x101;
        driver.ChangedDisk = true;
        Assert.Throws<OverlayPersistenceException>(driver.Start);
        driver.ChangedDisk = false;
        driver.ChangedPath = true;
        Assert.Throws<OverlayPersistenceException>(driver.Start);
        driver.ChangedPath = false;
        driver.AccessDenied = true;
        var error = Assert.Throws<OverlayPersistenceException>(driver.Start);
        Assert.Equal(5, Assert.IsType<Win32Exception>(error.InnerException).NativeErrorCode);
        Assert.DoesNotContain("query", driver.Calls);
    }

    [Theory]
    [InlineData("query", 1)]
    [InlineData("query", 50)]
    [InlineData("capability", 1)]
    [InlineData("capability", 50)]
    [InlineData("unsupported", 0)]
    public void LegacyRequiresExplicitChoice(string fault, int error)
    {
        using var driver = new Driver { Fault = fault, Error = error, Length = 0 };
        driver.Capability = fault == "unsupported" ? Response.Unsupported : Response.Supported;
        using var attempt = driver.Start();
        Assert.Equal(OverlaySaveResult.Unsupported, attempt.SaveResult);
        Assert.True(driver.Owner is null || driver.Owner.IsClosed);
        Assert.Throws<InvalidOperationException>(attempt.Remove);
        Assert.DoesNotContain("prepare", driver.Calls);
        Assert.DoesNotContain("legacy", driver.Calls);
        attempt.RemoveUnverified();
        Assert.Equal(OverlayRemovalResult.LegacyUnverified, attempt.RemovalResult);
        Assert.Throws<InvalidOperationException>(attempt.RemoveUnverified);
    }

    [Fact]
    public void UnavailableBindingCannotAuthorizeLegacyRemoval()
    {
        using var driver = new Driver { Discovery = Result.Unavailable };
        using var attempt = driver.Start();
        Assert.Equal(OverlaySaveResult.Unavailable, attempt.SaveResult);
        Assert.Throws<InvalidOperationException>(attempt.Remove);
        Assert.Throws<InvalidOperationException>(attempt.RemoveUnverified);
        Assert.DoesNotContain("legacy", driver.Calls);
    }

    [Fact]
    public void EarlierFilterFailuresDoNotBecomeLegacyFallback()
    {
        using var driver = new Driver { FilterFlags = 1, LastError = DiskFull };
        var failure = Assert.Throws<OverlayPersistenceException>(driver.Start);
        Assert.Equal(DiskFull, failure.NativeStatus);
        Assert.Equal(OverlaySaveStep.Initialize, failure.FailedOperation);
        driver.FilterFlags = 0x301;
        driver.LastError = 0;
        failure = Assert.Throws<OverlayPersistenceException>(driver.Start);
        Assert.Null(failure.NativeStatus);
        Assert.Equal(OverlaySaveStep.DelayedWrite, failure.FailedOperation);
        Assert.DoesNotContain("rw", driver.Calls);
    }

    [Fact]
    public void ReadyRequiresNonzeroAttachment()
    {
        using var driver = new Driver { ZeroId = true };
        Assert.IsType<InvalidDataException>(Assert.Throws<OverlayPersistenceException>(driver.Start).InnerException);
        Assert.DoesNotContain("bind", driver.Calls);
    }

    [Fact]
    public void PreparedRequiresNonzeroAttempt()
    {
        using var driver = new Driver { ZeroAttempt = true };
        Assert.IsType<InvalidDataException>(Assert.Throws<OverlayPersistenceException>(driver.Start).InnerException);
        Assert.True(driver.Owner!.IsClosed);
        Assert.DoesNotContain("commit", driver.Calls);
    }

    [Fact]
    public void NoRequestForMissingOrWildcardTarget()
    {
        using var driver = new Driver { Missing = true };
        Assert.Throws<OverlayPersistenceException>(driver.Start);
        Assert.Throws<ArgumentOutOfRangeException>(() => OverlayRemovalOperation.Prepare(driver, driver.Assignments, ScsiAdapter.AutoDeviceNumber));
        Assert.Empty(driver.Calls);
    }

    [Theory]
    [InlineData("stats", 1, 0)]
    [InlineData("stats", 0, 743)]
    [InlineData("query", 5, 0)]
    [InlineData("query", 1, 1)]
    [InlineData("query", 0, 39)]
    [InlineData("bind", 1, 0)]
    [InlineData("bind", 0, 23)]
    [InlineData("capability", 0, 47)]
    [InlineData("capability", 50, 1)]
    [InlineData("prepare", 50, 0)]
    [InlineData("prepare", 0, 39)]
    [InlineData("prepare", 0, 41)]
    public void FailedExchangeNeverGrantsLegacyChoice(string fault, int error, int length)
    {
        using var driver = new Driver { Fault = fault, Error = error, Length = length };
        var failure = Assert.Throws<OverlayPersistenceException>(driver.Start);
        if (error != 0)
        {
            Assert.Equal(error, Assert.IsType<Win32Exception>(failure.InnerException).NativeErrorCode);
        }
        else
        {
            Assert.IsType<InvalidDataException>(failure.InnerException);
        }

        Assert.DoesNotContain("legacy", driver.Calls);
    }

    [Theory]
    [InlineData("query", 4)]
    [InlineData("query", 24)]
    [InlineData("bind", 8)]
    [InlineData("bind", 16)]
    [InlineData("capability", 12)]
    [InlineData("prepare", 8)]
    [InlineData("prepare", 16)]
    [InlineData("prepare", 32)]
    [InlineData("prepare", 36)]
    public void BadReceiptCannotPrepare(string fault, int offset)
    {
        using var driver = new Driver { Fault = fault, Corrupt = offset };
        Assert.IsType<InvalidDataException>(Assert.Throws<OverlayPersistenceException>(driver.Start).InnerException);
        Assert.DoesNotContain("commit", driver.Calls);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void BusyAndDisposableAreDistinctAtBothChecks(bool discovery)
    {
        using var driver = new Driver();
        driver.Discovery = discovery ? Result.Busy : Result.Ready;
        driver.Persistence = discovery ? Result.Prepared : Result.Busy;
        Assert.Throws<OverlayPersistenceException>(driver.Start);
        driver.Discovery = discovery ? Result.Disposable : Result.Ready;
        driver.Persistence = discovery ? Result.Prepared : Result.Disposable;
        using var attempt = driver.Start();
        Assert.Equal(OverlaySaveResult.NotRequired, attempt.SaveResult);
        Assert.Throws<InvalidOperationException>(attempt.Remove);
    }

    [Fact]
    public void SaveFailurePreservesStepAndStatusAndAllowsFreshRetry()
    {
        using var driver = new Driver { Persistence = Result.Failed };
        var error = Assert.Throws<OverlayPersistenceException>(driver.Start);
        Assert.Equal(DiskFull, error.NativeStatus);
        Assert.Equal(OverlaySaveStep.Flush, error.FailedOperation);
        Assert.True(driver.Owner!.IsClosed);
        Assert.DoesNotContain("legacy", driver.Calls);
        Assert.DoesNotContain("commit", driver.Calls);
        driver.Persistence = Result.Prepared;
        using var retry = driver.Start();
        retry.Remove();
        Assert.Equal(OverlayRemovalResult.Accepted, retry.RemovalResult);
    }

    [Fact]
    public void RefusalIsNotAcceptanceEvenForObjectNameNotFound()
    {
        using var driver = new Driver { Capability = Response.Refused };
        var status = unchecked((int)0xC0000034);
        Assert.Equal(status, Assert.Throws<OverlayPersistenceException>(driver.Start).NativeStatus);
        Assert.DoesNotContain("prepare", driver.Calls);
        driver.Capability = Response.Supported;
        driver.Removal = Response.Refused;
        using var attempt = driver.Start();
        Assert.Equal(status, Assert.Throws<OverlayPersistenceException>(attempt.Remove).NativeStatus);
        Assert.Equal(OverlayRemovalResult.Refused, attempt.RemovalResult);
        Assert.Equal(OverlaySaveResult.Prepared, attempt.SaveResult);
        Assert.Throws<InvalidOperationException>(attempt.Remove);
        attempt.Abort();
        Assert.True(attempt.AbortConfirmed);
        Assert.True(driver.Owner!.IsClosed);
    }

    [Theory]
    [InlineData(2, 0, -1)]
    [InlineData(1, 0, -1)]
    [InlineData(50, 0, -1)]
    [InlineData(995, 48, -1)]
    [InlineData(0, 0, -1)]
    [InlineData(0, 47, -1)]
    [InlineData(0, 48, 0)]
    [InlineData(0, 48, 4)]
    [InlineData(0, 48, 8)]
    [InlineData(0, 48, 12)]
    [InlineData(0, 48, 16)]
    [InlineData(0, 48, 24)]
    [InlineData(0, 48, 32)]
    [InlineData(0, 48, 40)]
    [InlineData(0, 48, 44)]
    public void LostOrMismatchedCommitRequiresSameAttemptAbort(int error, int length, int offset)
    {
        using var driver = new Driver { Fault = "commit", Error = error, Length = length, Corrupt = offset };
        using var attempt = driver.Start();
        Assert.Throws<OverlayPersistenceException>(attempt.Remove);
        Assert.Equal(OverlayRemovalResult.Indeterminate, attempt.RemovalResult);
        Assert.False(driver.Owner!.IsClosed);
        Assert.Throws<InvalidOperationException>(attempt.Remove);
        Assert.Throws<InvalidOperationException>(attempt.RemoveUnverified);
        attempt.Abort();
        Assert.True(attempt.AbortConfirmed);
        Assert.Equal(OverlayRemovalResult.Indeterminate, attempt.RemovalResult);
        Assert.Equal("abort", driver.Calls[^1]);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void MissingOrReplacedLunDoesNotSubmit(bool missing)
    {
        using var driver = new Driver();
        using var attempt = driver.Start();
        driver.Missing = missing;
        driver.Name = "other.diff";
        Assert.Throws<OverlayPersistenceException>(attempt.Remove);
        Assert.Equal(OverlayRemovalResult.NotSubmitted, attempt.RemovalResult);
        Assert.DoesNotContain("commit", driver.Calls);
        attempt.Dispose();
        attempt.Dispose();
        Assert.True(attempt.AbortConfirmed);
        Assert.Single(driver.Calls, item => item == "abort");
    }

    [Theory]
    [InlineData(0, 39, -1)]
    [InlineData(5, 0, -1)]
    [InlineData(0, 40, 16)]
    [InlineData(0, 40, 24)]
    [InlineData(0, 40, 32)]
    [InlineData(0, 40, 36)]
    public void FailedAbortPreservesUncertainty(int error, int length, int offset)
    {
        using var driver = new Driver { Removal = Response.Indeterminate, Fault = "abort", Error = error, Length = length, Corrupt = offset };
        using var attempt = driver.Start();
        Assert.Throws<OverlayPersistenceException>(attempt.Remove);
        Assert.Same(Assert.Throws<OverlayPersistenceException>(attempt.Abort), attempt.AbortError);
        Assert.False(attempt.AbortConfirmed);
        Assert.Equal(OverlayRemovalResult.Indeterminate, attempt.RemovalResult);
        Assert.True(driver.Owner!.IsClosed);
    }

    [Fact]
    public void DisposalRecordsUnconfirmedAbortWithoutThrowing()
    {
        using var driver = new Driver { Fault = "abort", Length = 0 };
        var attempt = driver.Start();
        attempt.Dispose();
        Assert.NotNull(attempt.AbortError);
        Assert.False(attempt.AbortConfirmed);
        Assert.True(driver.Owner!.IsClosed);
        Assert.Throws<InvalidOperationException>(attempt.Remove);
    }
}