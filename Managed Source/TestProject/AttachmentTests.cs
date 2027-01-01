//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using Arsenal.ImageMounter.Devio.Server.Services;
using Arsenal.ImageMounter.IO.Devices;
using Arsenal.ImageMounter.IO.Native;
using Microsoft.Win32.SafeHandles;
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

internal sealed class TestVolume(string name) : IDisposable
{
    internal string Name { get; } = name;
    internal bool Closed { get; private set; }

    public void Dispose() => Closed = true;

    internal static IReadOnlyDictionary<string, DiskExtent[]> CollectDiskVolumes(uint diskNumber, IEnumerable<string> names,
        Func<string, DiskExtent[]?> query, CancellationToken token)
        => NativeFileIO.CollectDiskVolumes(diskNumber, names, static name => new TestVolume(name),
                                           volume => query(volume.Name), token);
}

public sealed class AttachmentTests
{
    [Theory]
    [InlineData(0, 8, DeviceType.Disk, 0x105, true)]
    [InlineData(0, 8, DeviceType.Disk, 0x24, true)]
    [InlineData(0, 8, DeviceType.Disk, 0x20020, false)]
    [InlineData(0, 8, DeviceType.Disk, 0x101, false)]
    [InlineData(0, 8, DeviceType.CdRom, 0x105, false)]
    [InlineData(-1, 8, DeviceType.Disk, 0x105, false)]
    [InlineData(0x103, 8, DeviceType.Disk, 0x105, false)]
    [InlineData(0, 7, DeviceType.Disk, 0x105, false)]
    [InlineData(0, 9, DeviceType.Disk, 0x105, false)]
    public void FloppyRequiresCompleteDeviceInformation(int status, int length, DeviceType type, int flags, bool expected)
    {
        Assert.Equal(expected, NativeFileIO.IsFloppyDisk(status, length, type, flags));
    }

    [Fact]
    public void FloppyQueryLeavesBorrowedHandleOpen()
    {
        using var file = File.OpenRead(typeof(AttachmentTests).Assembly.Location);
        Assert.False(NativeFileIO.IsFloppyDisk(file.SafeFileHandle));
        Assert.False(file.SafeFileHandle.IsClosed);
        Assert.Equal('M', file.ReadByte());
    }

    [Fact]
    public void DiscoveryReturnsVerifiedExtentsAndLeavesTheVolumeOpen()
    {
        var name = Assert.IsType<string>(NativeFileIO.SystemVolume);
        using var volume = new DiskDevice(name.TrimEnd('\\'), 0);
        var handle = volume.SafeFileHandle;
        var expected = NativeFileIO.GetVerifiedVolumeExtents(handle);

        Assert.Equal(expected, volume.GetVolumeExtentsForDiscovery());
        Assert.False(handle.IsClosed);
        Assert.Equal(expected, NativeFileIO.GetVerifiedVolumeExtents(handle));
    }

    [Fact]
    public void DiscoveryRejectsIncompleteExtentsEvenWithoutAStorageNumber()
    {
        using var handle = new SafeFileHandle(new IntPtr(1), ownsHandle: false);
        var reply = new byte[32];
        reply[0] = 2;
        Assert.Throws<InvalidDataException>(() => NativeFileIO.GetSnapshotExtents(handle, null,
            _ => NativeFileIO.ParseVolumeExtents(reply), _ => true));
    }

    [Fact]
    public void StrictSnapshotKeepsAllExtentsWithFloppyBeforeOrAfterMatch()
    {
        var reply = new byte[56];
        reply[0] = 2;
        reply[8] = 1;
        reply[32] = 2;
        var extents = NativeFileIO.ParseVolumeExtents(reply);
        var probes = 0;

        DiskExtent[]? Query(string name)
        {
            using var handle = new SafeFileHandle(new IntPtr(1), ownsHandle: false);
            return NativeFileIO.GetSnapshotExtents(handle, name == "optical" ? DeviceType.CdRom : null,
                _ => name switch
                {
                    "spanned" => extents,
                    "floppy" => throw new Win32Exception(NativeConstants.ERROR_INVALID_FUNCTION),
                    _ => throw new InvalidOperationException("Unexpected extent query.")
                },
                h =>
                {
                    probes++;
                    return h == handle && !h.IsClosed && name == "floppy";
                });
        }

        var first = TestVolume.CollectDiskVolumes(2, ["floppy", "optical", "spanned"], Query, default);
        var second = TestVolume.CollectDiskVolumes(2, ["spanned", "optical", "floppy"], Query, default);
        Assert.Same(extents, Assert.Single(first).Value);
        Assert.Same(extents, Assert.Single(second).Value);
        Assert.Equal(2, probes);
    }

    [Fact]
    public void FloppyFallbackPreservesOtherDiscoveryFailures()
    {
        using var handle = new SafeFileHandle(new IntPtr(1), ownsHandle: false);
        var probes = 0;
        foreach (var failure in new Exception[]
        {
            new Win32Exception(NativeConstants.ERROR_ACCESS_DENIED),
            new Win32Exception(NativeConstants.ERROR_NO_SUCH_DEVICE),
            new InvalidDataException(),
            new OperationCanceledException()
        })
        {
            var error = Record.Exception(() => NativeFileIO.GetSnapshotExtents(handle, DeviceType.Disk,
                _ => throw failure, _ =>
                {
                    probes++;
                    return true;
                }));
            Assert.Same(failure, error);
        }

        Assert.Equal(0, probes);
    }

    [Fact]
    public void FailedFloppyQueryPreservesExtentError()
    {
        using var handle = new SafeFileHandle(new IntPtr(1), ownsHandle: false);
        var failure = new Win32Exception(NativeConstants.ERROR_INVALID_FUNCTION);
        var error = Assert.Throws<Win32Exception>(() => NativeFileIO.GetSnapshotExtents(handle, null,
            _ => throw failure, _ => throw new IOException("Device query failed.")));
        Assert.Same(failure, error);
    }

    [Fact]
    public void StrictSnapshotRejectsPartialDiscovery()
    {
        var reply = new byte[56];
        reply[0] = 2;
        reply[8] = 1;
        reply[32] = 2;
        var extents = NativeFileIO.ParseVolumeExtents(reply);
        Assert.Throws<InvalidDataException>(() => NativeFileIO.ParseVolumeExtents(new byte[32]));
        Assert.Throws<InvalidDataException>(() => NativeFileIO.ParseVolumeExtents(new byte[9]));
        var snapshot = TestVolume.CollectDiskVolumes(2, ["A", "a", "C"], name => name == "C" ? null : extents, default);
        Assert.Equal(2, Assert.Single(snapshot).Value.Length);
        Assert.Empty(TestVolume.CollectDiskVolumes(3, ["A"], _ => extents, default));
        Assert.Throws<IOException>(() => TestVolume.CollectDiskVolumes(2, ["A", "B"],
            name => name == "B" ? throw new UnauthorizedAccessException() : extents, default));
        Assert.Throws<IOException>(() => TestVolume.CollectDiskVolumes(2, ["A"], _ => [], default));
        Assert.Throws<OperationCanceledException>(() => TestVolume.CollectDiskVolumes(2, [], _ => extents, new(true)));
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task TcpStopFromSynchronousDispatchDoesNotJoinWorker(bool threaded)
    {
        using var service = new DevioTcpService(0, new DummyProvider(4096), true);
        using var dispatched = new ManualResetEventSlim();
        using var resume = new ManualResetEventSlim();
        service.ServiceReady += (_, _) =>
        {
            dispatched.Set();
            resume.Wait(TimeSpan.FromSeconds(10));
        };

        var worker = Task.Run(() =>
        {
            if (threaded)
            {
                return service.StartServiceThread();
            }

            service.RunService();
            return false;
        });
        try
        {
            Assert.True(dispatched.Wait(5000));
            service.RequestStop();
            service.RequestStop();
            var dispose = service.DisposeAsync().AsTask();
            Assert.False(dispose.IsCompleted);
            resume.Set();
            Assert.False(await worker);
            await dispose;
            Assert.False(service.StartServiceThread());
        }
        finally
        {
            resume.Set();
        }
    }

    [Fact]
    public async Task TcpTerminalSubscribersCannotSuppressLaterCleanup()
    {
        using var service = new DevioTcpService(System.Net.IPAddress.Loopback, 0, new DummyProvider(4096), true);
        var errors = 0;
        var shutdowns = 0;
        service.ClientConnected += (_, _) => throw new ApplicationException();
        service.ServiceUnhandledException += (_, _) => throw new ApplicationException();
        service.ServiceUnhandledException += (_, _) => errors++;
        service.ServiceShutdown += (_, _) => throw new ApplicationException();
        service.ServiceShutdown += (_, _) => shutdowns++;
        service.ServiceShutdown += (_, _) => throw new ApplicationException();
        Assert.True(service.StartServiceThread());
        using var client = new System.Net.Sockets.TcpClient();
        await client.ConnectAsync(service.ListenEndPoint.Address, service.ListenEndPoint.Port);
        Assert.True(await service.WaitForExitAsync(TimeSpan.FromSeconds(5)));
        Assert.Equal(1, errors);
        Assert.Equal(1, shutdowns);
        Assert.True(service.IsDisposed);
    }

    private sealed class Owner : DeviceAttachment, IDisposable
    {
        public bool Held { get; private set; }
        public bool Submitted { get; private set; }
        public DeviceProperties? Reply { get; private set; }
        public DeviceRollbackTarget? Target { get; private set; }

        protected override void OnAssigned(DeviceProperties device, DeviceRollbackTarget target)
        {
            Target = target;
            base.OnAssigned(device, target);
        }

        public override IDisposable Enter(bool assigned, CancellationToken cancellationToken)
        {
            Assert.False(Held);
            Held = true;
            return this;
        }

        public override void BeforeSubmit()
        {
            Assert.True(Held);
            Submitted = true;
        }

        public override void Assigned(DeviceProperties device)
        {
            Assert.True(Held);
            Assert.True(Submitted);
            Assert.Null(Reply);
            Assert.Equal(device.DeviceNumber, Assert.IsType<DeviceRollbackTarget>(Target).DeviceNumber);
            Reply = device;
        }

        public void Dispose() => Held = false;
    }

    [Fact]
    public void CancellationBeforeSubmissionPreservesReservation()
    {
        using var owner = new Owner();
        var number = uint.MaxValue;
        Assert.Throws<OperationCanceledException>(() =>
            owner.Submit(new(), () => throw new IOException(), ref number, new CancellationToken(true)));
        Assert.Null(owner.Target);
        Assert.False(owner.Submitted);
        Assert.False(owner.Held);
        Assert.Null(owner.Reply);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void AssignmentPrecedesCancellationAndScopeExit(bool cancel)
    {
        using var owner = new Owner();
        using var source = new CancellationTokenSource();
        var number = uint.MaxValue;
        var reply = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeVM, null, null);
        DeviceProperties Create()
        {
            Assert.True(owner.Submitted);
            if (cancel)
            {
                source.Cancel();
            }

            return reply;
        }

        var table = new AdapterAssignments();
        var error = Record.Exception(() => owner.Submit(table, Create, ref number, source.Token));
        if (cancel)
        {
            Assert.IsType<OperationCanceledException>(error);
        }
        else
        {
            Assert.Null(error);
        }

        Assert.False(owner.Held);
        Assert.Same(reply, owner.Reply);
        var original = Assert.IsType<DeviceRollbackTarget>(owner.Target).BeginAttempt(table);
        reply.Filename = "edited by caller";
        Assert.True(original.IsCurrentOnce(_ => new(7, 8192, 512, 0, DeviceFlags.TypeVM, null, null)));
        _ = table.Submit(() => new(7, 8192, 512, 0, DeviceFlags.TypeVM, null, null), default);
        Assert.False(original.IsCurrentOnce(_ => throw new InvalidOperationException()));
        Assert.Equal(7U, number);
    }

    [Fact]
    public void FailedSubmissionReleasesScopeWithoutAssignment()
    {
        using var owner = new Owner();
        var number = uint.MaxValue;
        Assert.Throws<IOException>(() => owner.Submit(new(), () => throw new IOException(), ref number, default));
        Assert.Null(owner.Target);
        Assert.False(owner.Held);
        Assert.True(owner.Submitted);
        Assert.Null(owner.Reply);
    }

    [Fact]
    public async Task ReadinessWaitCanBeInterrupted()
    {
        using var source = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        var waiting = Task.Run(() => DeviceAttachment.Pause(Timeout.InfiniteTimeSpan, source.Token));
        source.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => waiting);
    }

    [Fact]
    public void GlobalMutexWaitCanBeCanceledAndReacquired()
    {
        using var source = new CancellationTokenSource(TimeSpan.FromSeconds(10));
        using var entered = new ManualResetEventSlim();
        using var release = new ManualResetEventSlim();
        var thread = new Thread(() =>
        {
            using var held = new GlobalCriticalMutex(source.Token);
            entered.Set();
            release.Wait(TimeSpan.FromSeconds(10));
        });
        thread.Start();
        try
        {
            Assert.True(entered.Wait(TimeSpan.FromSeconds(5)));
            using var queued = new CancellationTokenSource(TimeSpan.FromMilliseconds(100));
            Assert.Throws<OperationCanceledException>(() => new GlobalCriticalMutex(queued.Token));
        }
        finally
        {
            release.Set();
            Assert.True(thread.Join(TimeSpan.FromSeconds(5)));
        }

        using var next = new GlobalCriticalMutex(source.Token);
    }

    [Fact]
    public void LegacySharedMemoryWarnsAndNamesTheReplacement()
    {
        var type = typeof(DevioServiceBase).Assembly.GetType("Arsenal.ImageMounter.Devio.Server.Services.DevioShmService", throwOnError: true)!;
        var warning = Assert.IsType<ObsoleteAttribute>(Attribute.GetCustomAttribute(type, typeof(ObsoleteAttribute)));
        Assert.False(warning.IsError);
        Assert.Contains(nameof(DevioDrvService), warning.Message!);
    }

#pragma warning disable CS0618 // Exercise the compatibility service
    private sealed class StartupService(DummyProvider provider, bool stopEarly)
        : DevioShmService(provider, ownsProvider: true)
    {
#pragma warning restore CS0618
        public bool Woken { get; private set; }

        public override void RunService()
        {
            using var request = new AutoResetEvent(false);
            if (stopEarly)
            {
                OnStopServiceThread(EventArgs.Empty);
            }

            try
            {
                if (AnnounceReady(request))
                {
                    Woken = request.WaitOne(TimeSpan.FromSeconds(5));
                }
            }
            finally
            {
                ClearRequest();
            }
        }
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task StopBeforeReadinessOrFirstRequestCannotStrandWorker(bool stopEarly)
    {
        var provider = new DummyProvider(4096);
        var releases = 0;
        provider.Disposed += (_, _) => Interlocked.Increment(ref releases);
        using var service = new StartupService(provider, stopEarly);
        var startup = Task.Run(service.StartServiceThread);
        Assert.Same(startup, await Task.WhenAny(startup, Task.Delay(5000)));
        Assert.Equal(!stopEarly, await startup);
        await service.DisposeAsync();
        Assert.True(service.WaitForExit(TimeSpan.Zero));
        Assert.Equal(!stopEarly, service.Woken);
        Assert.Equal(1, releases);
    }

    [Fact]
    public void AdapterListRequiresCompleteReply()
    {
        Assert.Empty(ScsiAdapter.ParseDeviceList(new byte[4]));
        Assert.Equal(new uint[] { 5 }, ScsiAdapter.ParseDeviceList([1, 0, 0, 0, 5, 0, 0, 0]));
        Assert.Throws<InvalidDataException>(() => ScsiAdapter.ParseDeviceList([]));
        Assert.Throws<InvalidDataException>(() => ScsiAdapter.ParseDeviceList(BitConverter.GetBytes(-1)));
        Assert.Throws<InvalidDataException>(() => ScsiAdapter.ParseDeviceList(BitConverter.GetBytes(int.MaxValue)));
        Assert.Throws<InvalidDataException>(() => ScsiAdapter.ParseDeviceList(new byte[8] { 1, 0, 0, 0, 5, 0, 0, 0 }.AsSpan(0, 7)));
    }

    [Fact]
    public void AnAttachedFilterMustActuallyProtectTheDisk()
    {
        Assert.Throws<IOException>(() => ScsiAdapter.OverlayReady(false, false, 0));
        Assert.False(ScsiAdapter.OverlayReady(true, false, 0));
        Assert.Throws<IOException>(() => ScsiAdapter.OverlayReady(true, false, unchecked((int)0xC0000001)));
        Assert.True(ScsiAdapter.OverlayReady(true, true, 0));
    }

    [Theory]
    [InlineData("ab")]
    [InlineData("fab")]
    [InlineData("afb")]
    public void TemporaryRegistrationAlsoCleansUpStaleClassEntries(string initial)
    {
        var filters = initial;
        using (ScsiAdapter.InstallTemporaryFilter(() =>
        {
            filters = "f" + filters.Replace("f", "");
            return initial != filters;
        }, () => filters = filters.Replace("f", "")))
        {
            Assert.Equal("fab", filters);
        }

        Assert.Equal("ab", filters);
    }

    private sealed class Discovery(int readyAt, bool listed = true)
    {
        public DeviceProperties Disk { get; } = new(7, 34 << 20, 4096, 0,
            DeviceFlags.TypeProxy | DeviceFlags.ReadOnly | DeviceFlags.WriteOverlay, "endpoint", "disk.diff");

        public AdapterAssignments Table { get; } = new();
        public int Submissions { get; private set; }
        public TimeSpan Elapsed { get; private set; }
        public List<TimeSpan> Delays { get; } = [];
        public List<(TimeSpan Time, long Size, bool Listed)> Probes { get; } = [];

        public AdapterAssignments.Assignment Submit() => Table.Submit(() =>
        {
            Submissions++;
            return Disk;
        }, default);

        public DeviceProperties? Query(uint number)
        {
            Assert.Equal(Disk.DeviceNumber, number);
            var result = listed && Elapsed >= TimeSpan.FromMilliseconds(readyAt)
                ? Disk : new DeviceProperties(number, 0, 0, 0, default, null, null);
            Probes.Add((Elapsed, result.DiskSize, listed));
            return listed ? result : null;
        }

        public void Pause(TimeSpan delay, CancellationToken token)
        {
            token.ThrowIfCancellationRequested();
            Delays.Add(delay);
            Elapsed += delay;
        }
    }

    [Theory]
    [InlineData(0, 0)]
    [InlineData(100, 100)]
    [InlineData(4000, 4200)]
    [InlineData(9999, 10000)]
    public void InitialIdentityBeforeDiskOpen(int readyAt, int verifiedAt)
    {
        var discovery = new Discovery(readyAt);
        var assigned = discovery.Submit();
        assigned.VerifyInitial(discovery.Query, default, discovery.Pause, () => discovery.Elapsed);

        Assert.Equal(1, discovery.Submissions);
        Assert.Equal(TimeSpan.FromMilliseconds(verifiedAt), discovery.Elapsed);
        Assert.Equal(discovery.Delays.Count + 1, discovery.Probes.Count);
        Assert.Equal(TimeSpan.Zero, discovery.Probes[0].Time);
        for (var i = 0; i < discovery.Delays.Count; i++)
        {
            var (time, size, listed) = discovery.Probes[i];
            Assert.Equal(0L, size);
            Assert.True(listed);
            Assert.True(time < TimeSpan.FromMilliseconds(readyAt));
            Assert.InRange(discovery.Delays[i], TimeSpan.FromMilliseconds(1), TimeSpan.FromMilliseconds(250));
            Assert.Equal(time + discovery.Delays[i], discovery.Probes[i + 1].Time);
        }

        Assert.Equal((discovery.Elapsed, discovery.Disk.DiskSize, true), discovery.Probes[^1]);
    }

    [Fact]
    public void InitialIdentityStopsOnConfirmedAbsence()
    {
        var discovery = new Discovery(0, listed: false);
        var assigned = discovery.Submit();
        var error = Assert.Throws<IOException>(() =>
            assigned.VerifyInitial(discovery.Query, default, discovery.Pause, () => discovery.Elapsed));

        Assert.Contains("disappeared or was replaced", error.Message);
        Assert.Equal((TimeSpan.Zero, 0L, false), Assert.Single(discovery.Probes));
        Assert.Empty(discovery.Delays);
        Assert.Equal(1, discovery.Submissions);
    }

    [Theory]
    [InlineData(0)]
    [InlineData(1)]
    [InlineData(2)]
    [InlineData(3)]
    [InlineData(4)]
    public void ListedZeroSizeRetriesOnlyTheQuery(int zeros)
    {
        var table = new AdapterAssignments();
        var disk = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeVM, null, null);
        var pending = new DeviceProperties(7, 0, 0, 0, DeviceFlags.TypeVM, null, null);
        var owner = table.Submit(() => disk, default);
        var probes = 0;
        var pauses = 0;
        var changes = 0;
        void Verify() => owner.Verify(_ => probes++ < zeros ? pending : disk, () => changes++, pause: (delay, _) =>
        {
            Assert.Equal(TimeSpan.FromMilliseconds(50), delay);
            pauses++;
        });

        if (zeros == 4)
        {
            Assert.Throws<IOException>(Verify);
        }
        else
        {
            Verify();
        }

        Assert.Equal(Math.Min(zeros, 3), pauses);
        Assert.Equal(pauses + 1, probes);
        Assert.Equal(zeros == 4 ? 0 : 1, changes);
    }

    [Fact]
    public void DiscoveryTimeoutLeavesTheAssignmentAvailableForRollback()
    {
        var discovery = new Discovery(int.MaxValue);
        var assigned = discovery.Submit();
        var error = Assert.Throws<IOException>(() =>
            assigned.VerifyInitial(discovery.Query, default, discovery.Pause, () => discovery.Elapsed));

        Assert.Contains("after 45 queries", error.Message);
        Assert.Equal(1, discovery.Submissions);
        Assert.Equal(TimeSpan.FromSeconds(10), discovery.Elapsed);
        Assert.Equal(45, discovery.Probes.Count);
        Assert.Equal(44, discovery.Delays.Count);
        Assert.Equal(TimeSpan.FromMilliseconds(50), discovery.Delays[^1]);
        var removals = 0;
        assigned.Rollback(_ => discovery.Disk, _ => removals++);
        assigned.Rollback(_ => discovery.Disk, _ => removals++);
        Assert.Equal(1, removals);
    }

    [Theory]
    [InlineData(9990, 10)]
    [InlineData(10001, 0)]
    public void DiscoveryIncludesQueryTimeAndDoesNotProbeAfterOversleep(int queryTime, int expectedWait)
    {
        var discovery = new Discovery(int.MaxValue);
        var assigned = discovery.Submit();
        var elapsed = TimeSpan.Zero;
        var scheduled = TimeSpan.Zero;
        Assert.Throws<IOException>(() => assigned.VerifyInitial(number =>
        {
            elapsed += TimeSpan.FromMilliseconds(queryTime);
            return discovery.Query(number);
        }, default, (delay, _) =>
        {
            scheduled += delay;
            elapsed += delay + TimeSpan.FromMilliseconds(1);
        }, () => elapsed));

        Assert.Single(discovery.Probes);
        Assert.Equal(TimeSpan.FromMilliseconds(expectedWait), scheduled);
    }

    [Fact]
    public void CancellationInterruptsEveryDiscoveryDelay()
    {
        for (var cancelAt = 1; cancelAt <= 44; cancelAt++)
        {
            using var source = new CancellationTokenSource();
            var discovery = new Discovery(int.MaxValue);
            var assigned = discovery.Submit();
            Assert.Throws<OperationCanceledException>(() =>
                assigned.VerifyInitial(discovery.Query, source.Token, (delay, token) =>
                {
                    Assert.Equal(source.Token, token);
                    discovery.Pause(delay, token);
                    if (discovery.Delays.Count == cancelAt)
                    {
                        source.Cancel();
                    }
                }, () => discovery.Elapsed));

            Assert.Equal(cancelAt, discovery.Probes.Count);
            Assert.Equal(1, discovery.Submissions);
        }
    }

    [Fact]
    public async Task DiscoveryReleasesTheAdapterAndRejectsAnIdenticalSuccessor()
    {
        var discovery = new Discovery(4000);
        var first = discovery.Submit();
        using var waiting = new ManualResetEventSlim();
        using var resume = new ManualResetEventSlim();
        var worker = Task.Run(() => Assert.Throws<IOException>(() =>
            first.VerifyInitial(discovery.Query, default, (delay, token) =>
            {
                discovery.Pause(delay, token);
                waiting.Set();
                Assert.True(resume.Wait(TimeSpan.FromSeconds(5)));
            }, () => discovery.Elapsed)));
        try
        {
            Assert.True(waiting.Wait(TimeSpan.FromSeconds(5)));
            var next = discovery.Submit();
            Assert.True(next.IsCurrent(_ => discovery.Disk));
        }
        finally
        {
            resume.Set();
            await worker;
        }

        Assert.Single(discovery.Probes);
        first.Rollback(_ => discovery.Disk, _ => throw new InvalidOperationException());
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task DiscoveryCanStopWhileAnotherSubmitHoldsTheAdapter(bool cancel)
    {
        var discovery = new Discovery(0);
        var first = discovery.Submit();
        using var source = new CancellationTokenSource();
        using var entered = new ManualResetEventSlim();
        using var release = new ManualResetEventSlim();
        var other = Task.Run(() => discovery.Table.Submit(() =>
        {
            entered.Set();
            Assert.True(release.Wait(TimeSpan.FromSeconds(5)));
            return discovery.Disk;
        }, default));
        try
        {
            Assert.True(entered.Wait(TimeSpan.FromSeconds(5)));
            var checks = 0;
            var error = Record.Exception(() => first.VerifyInitial(discovery.Query, source.Token, elapsed: () =>
            {
                if (++checks == 1)
                {
                    return TimeSpan.Zero;
                }

                if (cancel)
                {
                    source.Cancel();
                }

                return cancel ? TimeSpan.Zero : TimeSpan.FromSeconds(11);
            }));

            Assert.IsType(cancel ? typeof(OperationCanceledException) : typeof(IOException), error);
            Assert.Empty(discovery.Probes);
        }
        finally
        {
            release.Set();
            await other;
        }
    }

    [Fact]
    public void DiscoveryFailsImmediatelyOnInvalidEvidenceOrAccess()
    {
        var discovery = new Discovery(0);
        var assigned = discovery.Submit();
        var disk = discovery.Disk;
        void Verify(Func<uint, DeviceProperties?> query)
            => assigned.VerifyInitial(query, default, discovery.Pause, () => discovery.Elapsed);

        var failure = new UnauthorizedAccessException();
        Assert.Same(failure, Assert.Throws<UnauthorizedAccessException>(() => Verify(_ => throw failure)));
        Assert.Throws<InvalidDataException>(() => Verify(number =>
        {
            _ = ScsiAdapter.ParseDeviceList([1, 0, 0, 0]);
            return null;
        }));
        Assert.Throws<IOException>(() => Verify(number => new(number, disk.DiskSize, 0, 0, disk.Flags,
                                                             disk.Filename, disk.WriteOverlayImageFile)));
        var error = Assert.Throws<IOException>(() => Verify(number => new(number, disk.DiskSize,
            disk.BytesPerSector, 0, disk.Flags & ~DeviceFlags.ReadOnly, disk.Filename, disk.WriteOverlayImageFile)));
        Assert.Contains("unexpectedly writable", error.Message);
        Assert.Empty(discovery.Delays);
    }

    // Model an existing attachment that independently retries listed zero-size replies
    // before returning its scope. The public verifier must release that scope to wait.
    private sealed class RetryingAttachment(int[] pendingByRound, Action<TimeSpan, CancellationToken> pause)
        : DeviceAttachment, IDisposable
    {
        private int round;

        public int Probes { get; private set; }
        public bool Held { get; private set; }

        public override IDisposable Enter(bool assigned, CancellationToken cancellationToken)
        {
            Assert.True(assigned);
            Assert.False(Held);
            var pending = pendingByRound[round++];
            for (var attempt = 0; ; attempt++)
            {
                cancellationToken.ThrowIfCancellationRequested();
                Probes++;
                if (attempt == pending)
                {
                    Held = true;
                    return this;
                }

                if (attempt == 3)
                {
                    throw new IOException("Attachment identity still pending.");
                }

                pause(TimeSpan.FromMilliseconds(50), cancellationToken);
            }
        }

        public override void Assigned(DeviceProperties device) => throw new InvalidOperationException();

        public void Dispose() => Held = false;
    }

    [Theory]
    [InlineData(new[] { 0 }, 0, 1, 1, 0, 1)]
    [InlineData(new[] { 3 }, 0, 4, 1, 3, 1)]
    [InlineData(new[] { 0, 0, 0, 0 }, 3, 4, 4, 3, 1)]
    [InlineData(new[] { 1, 0, 1 }, 2, 5, 3, 4, 1)]
    [InlineData(new[] { 4 }, 0, 4, 0, 3, 0)]
    [InlineData(new[] { 0, 0, 0, 0 }, 4, 4, 4, 3, 0)]
    [InlineData(new[] { 3, 3, 3, 3 }, 3, 16, 4, 15, 1)]
    [InlineData(new[] { 3, 3, 3, 3 }, 4, 16, 4, 15, 0)]
    public void GuardedChangeCountsBothRetrySchedules(int[] innerPending, int outerPending,
                                                       int innerProbes, int outerProbes, int waits, int mutations)
    {
        var discovery = new Discovery(int.MaxValue);
        var assigned = discovery.Submit();
        using var attachment = new RetryingAttachment(innerPending, discovery.Pause);
        var queries = 0;
        var changes = 0;
        var error = Record.Exception(() => assigned.Verify(number =>
        {
            Assert.True(attachment.Held);
            return ++queries <= outerPending ? discovery.Query(number) : discovery.Disk;
        }, () =>
        {
            Assert.True(attachment.Held);
            changes++;
        }, attachment: attachment, pause: (delay, token) =>
        {
            Assert.False(attachment.Held);
            discovery.Pause(delay, token);
        }));

        if (mutations == 0)
        {
            Assert.IsType<IOException>(error);
        }
        else
        {
            Assert.Null(error);
        }

        Assert.False(attachment.Held);
        Assert.Equal(1, discovery.Submissions);
        Assert.Equal(innerProbes, attachment.Probes);
        Assert.Equal(outerProbes, queries);
        Assert.Equal(waits, discovery.Delays.Count);
        Assert.Equal(TimeSpan.FromMilliseconds(50 * waits), discovery.Elapsed);
        Assert.Equal(mutations, changes);
    }

    [Fact]
    public void GuardedChangeCanBeCanceledAtEveryNestedPause()
    {
        for (var cancelAt = 1; cancelAt <= 15; cancelAt++)
        {
            using var source = new CancellationTokenSource();
            var discovery = new Discovery(int.MaxValue);
            var assigned = discovery.Submit();
            using var attachment = new RetryingAttachment([3, 3, 3, 3], Pause);
            void Pause(TimeSpan delay, CancellationToken token)
            {
                discovery.Pause(delay, token);
                if (discovery.Delays.Count == cancelAt)
                {
                    source.Cancel();
                }
            }

            Assert.Throws<OperationCanceledException>(() => assigned.Verify(discovery.Query,
                () => throw new InvalidOperationException(), source.Token, attachment, Pause));
            Assert.False(attachment.Held);
            Assert.Equal(cancelAt, discovery.Delays.Count);
        }
    }

    [Fact]
    public void DisappearanceAfterNestedRetriesPreventsChangeAndRemoval()
    {
        var discovery = new Discovery(int.MaxValue);
        var assigned = discovery.Submit();
        using var attachment = new RetryingAttachment([1, 1], discovery.Pause);
        var calls = 0;
        Assert.Throws<IOException>(() => assigned.Verify(number =>
            ++calls == 1 ? discovery.Query(number) : null, () => throw new InvalidOperationException(),
            attachment: attachment, pause: discovery.Pause));
        Assert.False(attachment.Held);
        Assert.Equal(2, calls);
        assigned.Rollback(_ => discovery.Disk, _ => throw new InvalidOperationException());
    }

    [Fact]
    public void FailedGuardedActionsAreNotRepeatedWhenIdentityIsPending()
    {
        var discovery = new Discovery(int.MaxValue);
        var assigned = discovery.Submit();
        using var attachment = new RetryingAttachment([1, 0], discovery.Pause);
        var failure = new IOException("Registration failed.");
        var changes = 0;
        var probes = 0;
        Assert.Same(failure, Assert.Throws<IOException>(() => assigned.Verify(number =>
            ++probes == 1 ? discovery.Query(number) : discovery.Disk, () =>
            {
                changes++;
                throw failure;
            }, attachment: attachment, pause: discovery.Pause)));
        Assert.False(attachment.Held);
        Assert.Equal(1, changes);

        // A failed remove gets a fresh identity check. A zero during that check
        // must never cause the removal itself to be retried.
        var removals = 0;
        var removeFailure = new IOException("Removal failed.");
        probes = 0;
        Assert.Same(removeFailure, Assert.Throws<IOException>(() => assigned.Rollback(number =>
            ++probes == 2 ? discovery.Query(number) : discovery.Disk, _ =>
            {
                removals++;
                throw removeFailure;
            })));
        Assert.Equal(3, probes);
        Assert.Equal(1, removals);
    }

    [Fact]
    public void AssignmentRetryHonorsCancellationAndReplacement()
    {
        var table = new AdapterAssignments();
        var disk = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeVM, null, null);
        var pending = new DeviceProperties(7, 0, 0, 0, DeviceFlags.TypeVM, null, null);
        var owner = table.Submit(() => disk, default);
        using var cancel = new CancellationTokenSource();
        Assert.Throws<OperationCanceledException>(() => owner.Verify(_ => pending, token: cancel.Token,
            pause: (_, _) => cancel.Cancel()));
        var calls = 0;
        Assert.Throws<IOException>(() => owner.Verify(_ => ++calls == 1 ? pending : disk,
            pause: (_, _) => table.Submit(() => disk, default)));
        Assert.Equal(1, calls);
        owner.Rollback(_ => disk, _ => throw new InvalidOperationException());
    }

    [Fact]
    public void ReadinessAndRollbackRejectMissingOrReassignedNumbers()
    {
        var table = new AdapterAssignments();
        var disk = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeVM, null, null);
        var first = table.Submit(() => disk, default);
        Assert.Throws<IOException>(() => first.Verify(_ => null));
        first.Rollback(_ => null, _ => throw new InvalidOperationException());
        var next = table.Submit(() => disk, default);
        first.Rollback(_ => disk, _ => throw new InvalidOperationException());
        Assert.Throws<IOException>(() => first.Verify(_ => disk));
        var replaced = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeVM | DeviceFlags.DeviceTypeCD, null, null);
        next.Rollback(_ => replaced, _ => throw new InvalidOperationException());
        Assert.Throws<IOException>(() => next.Verify(_ => replaced));
    }

    [Fact]
    public void CanceledSubmissionAndFailedRollbackRetainExactlyOneOwner()
    {
        var table = new AdapterAssignments();
        using var source = new CancellationTokenSource();
        var disk = new DeviceProperties(3, 4096, 512, 0, DeviceFlags.TypeFile, "path", null);
        var owner = table.Submit(() =>
        {
            source.Cancel();
            return disk;
        }, source.Token);
        Assert.Throws<OperationCanceledException>(() => table.Submit(() => throw new IOException(), source.Token));
        Assert.Throws<IOException>(() => owner.Rollback(_ => throw new IOException(), _ => throw new InvalidOperationException()));
        Assert.Throws<IOException>(() => owner.Rollback(_ => disk, _ => throw new IOException()));
        var count = 0;
        owner.Rollback(_ => disk, _ => count++);
        owner.Rollback(_ => disk, _ => count++);
        Assert.Equal(1, count);
    }

    [Theory]
    [InlineData(DeviceFlags.Modified, true)]
    [InlineData(DeviceFlags.FileTypeBuffered, true)]
    [InlineData(DeviceFlags.FileTypeAwe, false)]
    [InlineData(DeviceFlags.FileTypeParallel, false)]
    [InlineData(DeviceFlags.DeviceTypeCD, false)]
    public void AssignmentComparesOnlyStableFlags(DeviceFlags change, bool matches)
    {
        var disk = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeFile, "disk", null);
        var current = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeFile | change, "DISK", null);
        Assert.Equal(matches, AdapterAssignments.SameDevice(disk, current));
    }

    [Fact]
    public async Task CancelWhileWaitingForSubmissionKeepsReservation()
    {
        var table = new AdapterAssignments();
        using var entered = new ManualResetEventSlim();
        using var release = new ManualResetEventSlim();
        var disk = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeVM, null, null);
        var first = Task.Run(() => table.Submit(() =>
        {
            entered.Set();
            Assert.True(release.Wait(TimeSpan.FromSeconds(5)));
            return disk;
        }, default));
        Assert.True(entered.Wait(TimeSpan.FromSeconds(5)));
        try
        {
            using var cancel = new CancellationTokenSource(100);
            Assert.Throws<OperationCanceledException>(() => table.Submit(() => disk, cancel.Token,
                () => throw new InvalidOperationException()));
        }
        finally
        {
            release.Set();
            await first;
        }
    }

    [Theory]
    [InlineData(0)]
    [InlineData(5)]
    public async Task ImmediateRepairResultDoesNotRegisterCancellation(int status)
    {
        using var completion = new ManualResetEvent(false);
        var result = await NativeFileIO.CompleteRepairAsync(status, completion,
            () => throw new InvalidOperationException(), () => throw new InvalidOperationException(), new(true));
        Assert.Equal(status, result);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task RepairCancellationDrainsNativeCompletion(bool cancelBeforeRegistration)
    {
        using var completion = new ManualResetEvent(false);
        using var token = new CancellationTokenSource();
        var cancels = 0;
        if (cancelBeforeRegistration)
        {
            token.Cancel();
        }

        var wait = NativeFileIO.CompleteRepairAsync(997, completion, () => Interlocked.Increment(ref cancels),
                                                     () => 995, token.Token).AsTask();
        token.Cancel();
        Assert.Equal(1, cancels);
        Assert.False(wait.IsCompleted);
        completion.Set();
        Assert.Same(wait, await Task.WhenAny(wait, Task.Delay(5000)));
        Assert.Equal(995, await wait);
    }

    [Fact]
    public async Task CompletedRepairUnregistersBeforeLateCancellation()
    {
        using var completion = new ManualResetEvent(true);
        using var token = new CancellationTokenSource();
        var calls = 0;
        var result = await NativeFileIO.CompleteRepairAsync(997, completion, () => calls++, () => 0, token.Token);
        Assert.Equal(0, result);
        token.Cancel();
        Assert.Equal(0, calls);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task DisposalDrainsEveryReservedExchange(bool synchronous)
    {
        using var service = new DevioDrvService(new DummyProvider(4096), true) { ParallelIoLimit = 2 };
        using var entered = new CountdownEvent(2);
        var release = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        var exits = 0;
        async Task Run(CancellationToken token)
        {
            using var registration = token.Register(() => entered.Signal());
            await release.Task;
            if (token.IsCancellationRequested && !service.IsDisposed)
            {
                Interlocked.Increment(ref exits);
            }
        }

        Assert.True(service.WaitForExit(TimeSpan.Zero));
        Assert.True(service.QueueExchange(Run, first: true));
        Assert.True(service.QueueExchange(Run));
        var stop = synchronous ? Task.Run(service.Dispose) : service.DisposeAsync().AsTask();
        try
        {
            Assert.True(entered.Wait(TimeSpan.FromSeconds(5)));
            Assert.False(service.QueueExchange(Run));
            Assert.False(await service.WaitForExitAsync(TimeSpan.Zero));
            Assert.False(stop.IsCompleted);
        }
        finally
        {
            release.TrySetResult(true);
        }

        await stop;
        Assert.Equal(2, exits);
        Assert.True(service.WaitForExit(TimeSpan.Zero));
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void QueuedFallbackIsAcceptedOnlyAtHandoffOrInitialRollback(bool handoff)
    {
        Assert.Null(ScsiAdapter.EffectiveOverlay(DeviceFlags.TypeFile, "unused"));
        Assert.Throws<ArgumentException>(() => ScsiAdapter.EffectiveOverlay(DeviceFlags.WriteOverlay, null));
        var parallel = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeFile | DeviceFlags.FileTypeParallel, "disk", null);
        var queued = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeFile, "disk", null);
        var owner = new AdapterAssignments().Submit(() => parallel, default);
        var calls = 0;
        if (handoff)
        {
            owner.Verify(_ => queued);
            Assert.Throws<IOException>(() => owner.Verify(_ => parallel));
        }

        owner.Rollback(_ => queued, _ => calls++);
        Assert.Equal(handoff ? 0 : 1, calls);
    }

    private sealed class LegacyService(Action<AdapterAssignments.Assignment> remove)
        : DevioNoneService(4096)
    {
        internal override void RemoveAssignment(AdapterAssignments.Assignment target, bool safe) => remove(target);
    }

    [Fact]
    public async Task LegacyDisposalRetiresReusedNumberWithoutTouchingReplacement()
    {
        var table = new AdapterAssignments();
        var disk = new DeviceProperties(7, 8192, 512, 0, DeviceFlags.TypeVM, null, null);
        var calls = 0;
        var service = new LegacyService(target => target.Rollback(_ => disk, _ => calls++));
        service.AcceptLegacyDevice(table.Submit(() => disk, default));
        var replacement = table.Submit(() => disk, default);
        await service.DisposeAsync();
        Assert.False(service.HasDiskDevice);
        Assert.Equal(0, calls);
        Assert.Throws<ObjectDisposedException>(() => service.AcceptLegacyDevice(replacement));
        Assert.True(replacement.IsCurrent(_ => disk));
    }

    [Theory]
    [InlineData(0, 0, 13)]
    [InlineData(5, 0, 5)]
    [InlineData(1167, 0, 1167)]
    [InlineData(0, 48, 0)]
    public void LayoutQueryPreservesNativeFailureAndRejectsShortReplies(int status, int bytes, int expected)
    {
        var calls = 0;
        var success = NativeFileIO.TryQueryLayout(buffer =>
        {
            Array.Clear(buffer, 0, buffer.Length);
            buffer[0] = 2;
            return ++calls == 1 ? (122, 0) : (status, bytes);
        }, out var layout, out var error);
        Assert.Equal(2, calls);
        Assert.Equal(expected, error);
        Assert.Equal(expected == 0, success);
        Assert.Equal(success, layout is not null);
    }

    [Fact]
    public void LayoutCountCannotIncludeStalePartitions()
    {
        Assert.False(NativeFileIO.TryQueryLayout(buffer =>
        {
            Array.Clear(buffer, 0, buffer.Length);
            buffer[4] = 1;
            return (0, 48);
        }, out _, out var error));
        Assert.Equal(13, error);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public async Task ReentrantProviderShutdownDoesNotJoinItsOwnExchange(bool synchronous)
    {
        var service = new AttachedDriver();
        var returned = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        Assert.True(service.QueueExchange(async _ =>
        {
            if (synchronous)
            {
                service.Dispose();
            }
            else
            {
                await service.DisposeAsync();
            }

            returned.SetResult(!service.IsDisposed);
        }, first: true));
        Assert.Same(returned.Task, await Task.WhenAny(returned.Task, Task.Delay(5000)));
        Assert.True(await returned.Task);
        await service.DisposeAsync();
        Assert.True(service.IsDisposed);
    }

    [Theory]
    [InlineData(0)]
    [InlineData(1)]
    [InlineData(2)]
    public async Task TcpShutdownInterruptsAcceptAndRead(int connections)
    {
        using var service = new DevioTcpService(System.Net.IPAddress.Loopback, 0, new DummyProvider(4096), true)
        {
            Persistent = connections == 2
        };
        using var connected = new AutoResetEvent(false);
        var disconnected = 0;
        service.ClientDisconnected += (_, _) => Interlocked.Increment(ref disconnected);
        service.ClientConnected += (_, _) => connected.Set();
        Assert.True(service.StartServiceThread());
        using var client = new System.Net.Sockets.TcpClient();
        if (connections == 2)
        {
            using var first = new System.Net.Sockets.TcpClient();
            await first.ConnectAsync(service.ListenEndPoint.Address, service.ListenEndPoint.Port);
            Assert.True(connected.WaitOne(5000));
        }

        if (connections > 0)
        {
            await client.ConnectAsync(service.ListenEndPoint.Address, service.ListenEndPoint.Port);
            Assert.True(connected.WaitOne(5000));
        }

        Assert.True(service.DismountAndStopServiceThread(TimeSpan.FromSeconds(5)));
        Assert.Equal(connections, disconnected);
        await service.DisposeAsync();
        Assert.True(service.IsDisposed);
    }

    [Theory]
    [InlineData(true, true)]
    [InlineData(false, false)]
    [InlineData(false, true)]
    public async Task TcpDisposalWaitsForCallbackReturn(bool threaded, bool owns)
    {
        var provider = new DummyProvider(4096);
        var released = 0;
        provider.Disposed += (_, _) => Interlocked.Increment(ref released);
        var service = new DevioTcpService(System.Net.IPAddress.Loopback, 0, provider, owns);
        using var ready = new ManualResetEventSlim();
        using var callback = new ManualResetEventSlim();
        using var resume = new ManualResetEventSlim();
        service.ServiceReady += (_, _) => ready.Set();
        service.ClientConnected += (_, _) =>
        {
            service.Dispose();
            callback.Set();
            resume.Wait(TimeSpan.FromSeconds(10));
        };

        var run = threaded ? Task.Run(() => { service.StartServiceThread(); }) : Task.Run(service.RunService);
        try
        {
            Assert.True(ready.Wait(5000));
            using var client = new System.Net.Sockets.TcpClient();
            await client.ConnectAsync(service.ListenEndPoint.Address, service.ListenEndPoint.Port);
            Assert.True(callback.Wait(5000));
            var dispose = service.DisposeAsync().AsTask();
            Assert.False(dispose.IsCompleted);
            Assert.Equal(0, released);
            resume.Set();
            await Task.WhenAll(run, dispose);
            Assert.Equal(owns ? 1 : 0, released);
        }
        finally
        {
            resume.Set();
            await service.DisposeAsync();
            if (!owns)
            {
                provider.Dispose();
            }
        }
    }

    [Fact]
    public void TcpStopInsideReadyCannotReportSuccessfulStartup()
    {
        using var service = new DevioTcpService(System.Net.IPAddress.Loopback, 0, new DummyProvider(4096), true);
        service.ServiceReady += (_, _) => service.DismountAndStopServiceThread();
        Assert.False(service.StartServiceThread());
        Assert.True(service.WaitForExit(TimeSpan.FromSeconds(5)));
    }

    private sealed class AttachedDriver() : DevioDrvService(new DummyProvider(4096), true)
    {
        public override bool HasDiskDevice => true;

        public void FailMount() => OnStopServiceThread(EventArgs.Empty);

        public override ValueTask DismountAndStopServiceThreadAsync()
        {
            EmergencyStopServiceThread();
            WaitForExit(Timeout.InfiniteTimeSpan);
            return default;
        }
    }

    [Fact]
    public async Task FailedMountStopsPendingExchangeBeforeDisposal()
    {
        var service = new AttachedDriver();
        Assert.True(service.QueueExchange(token => Task.Delay(Timeout.Infinite, token), first: true));
        service.FailMount();
        Assert.True(await service.WaitForExitAsync(TimeSpan.FromSeconds(5)));
        Assert.False(service.QueueExchange(_ => Task.CompletedTask));
        await service.DisposeAsync();
    }
}