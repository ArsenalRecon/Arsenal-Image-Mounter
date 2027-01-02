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
using System.Threading;
using System.Threading.Tasks;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class DismountTests
{
    private sealed class Volume : IDisposable
    {
        internal SafeFileHandle Handle { get; } = new(new IntPtr(1), ownsHandle: false);
        internal VolumeControl Calls { get; }
        internal List<string> Trace { get; } = [];
        internal int Error { get; set; } = NativeConstants.ERROR_ACCESS_DENIED;
        internal string? Failure { get; set; }
        internal int Elapsed { get; private set; }

        internal Volume()
        {
            Calls = new(handle => Record(handle, "flush"), (handle, code) => Record(handle, code switch
            {
                NativeConstants.FSCTL_LOCK_VOLUME => "lock",
                NativeConstants.FSCTL_DISMOUNT_VOLUME => "dismount",
                _ => throw new ArgumentOutOfRangeException(nameof(code))
            }), () => Error);
        }

        private bool Record(SafeFileHandle handle, string action)
        {
            Assert.Same(Handle, handle);
            Trace.Add(action);
            return Failure != action;
        }

        internal void Pause(int milliseconds)
        {
            Trace.Add("wait");
            Elapsed += milliseconds;
        }

        internal Task PauseAsync(int milliseconds, CancellationToken token)
        {
            token.ThrowIfCancellationRequested();
            Pause(milliseconds);
            return Task.CompletedTask;
        }

        public void Dispose()
        {
            Error = 0;
            Handle.Dispose();
        }
    }

    [Theory]
    [InlineData(null, "flush lock dismount")]
    [InlineData("flush", "flush")]
    [InlineData("lock", "flush lock")]
    [InlineData("dismount", "flush lock dismount")]
    public void CheckedCallsStopAtFirstFailure(string? failure, string expected)
    {
        var volume = new Volume { Failure = failure };
        void Prepare()
        {
            using (volume)
            {
                volume.Calls.Flush(volume.Handle);
                volume.Calls.Lock(volume.Handle);
                volume.Calls.Dismount(volume.Handle);
            }
        }

        if (failure is null)
        {
            Prepare();
        }
        else
        {
            var exception = Assert.Throws<Win32Exception>(Prepare);
            Assert.Equal(NativeConstants.ERROR_ACCESS_DENIED, exception.NativeErrorCode);
            Assert.Contains(failure, exception.Message, StringComparison.OrdinalIgnoreCase);
        }

        Assert.True(volume.Handle.IsClosed);
        Assert.Equal(0, volume.Elapsed);
        Assert.Equal(expected, string.Join(" ", volume.Trace));
    }

    [Theory]
    [InlineData(null, 0, false, 300, true)]
    [InlineData("flush", 5, false, 300, true)]
    [InlineData("lock", 5, false, 3300, false)]
    [InlineData("lock", 5, true, 3300, true)]
    [InlineData("lock", 6, false, 300, false)]
    [InlineData("lock", 6, true, 300, true)]
    [InlineData("dismount", 5, true, 300, false)]
    public async Task StandaloneHelpersKeepRetryAndForcePolicy(string? failure, int error, bool force, int elapsed, bool expected)
    {
        using var sync = new Volume { Failure = failure, Error = error };
        using var asyncVolume = new Volume { Failure = failure, Error = error };
        Assert.Equal(expected, sync.Calls.DismountWithRetry(sync.Handle, force, sync.Pause));
        Assert.Equal(expected, await asyncVolume.Calls.DismountWithRetryAsync(asyncVolume.Handle, force, default, asyncVolume.PauseAsync));
        Assert.Equal(elapsed, sync.Elapsed);
        Assert.Equal(elapsed, asyncVolume.Elapsed);
        Assert.Equal(sync.Trace, asyncVolume.Trace);
        Assert.Equal(elapsed / 300, sync.Trace.FindAll(item => item == "lock").Count);
        Assert.Equal(failure != "lock" || force, sync.Trace.Contains("dismount"));
    }

    [Fact]
    public void WindowsErrorsAreCapturedAtTheFailedOperation()
    {
        using var invalid = new SafeFileHandle(IntPtr.Zero, ownsHandle: false);
        var calls = NativeFileIO.VolumeControls;
        Assert.Equal(6, Assert.Throws<Win32Exception>(() => calls.Flush(invalid)).NativeErrorCode);
        Assert.Equal(6, Assert.Throws<Win32Exception>(() => calls.Lock(invalid)).NativeErrorCode);
        Assert.Equal(6, Assert.Throws<Win32Exception>(() => calls.Dismount(invalid)).NativeErrorCode);
    }

    [Fact]
    public async Task CancellationDuringFirstWaitPreventsForcedDismount()
    {
        using var volume = new Volume();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() =>
            volume.Calls.DismountWithRetryAsync(volume.Handle, true, new(true), volume.PauseAsync));
        Assert.Equal(["flush"], volume.Trace);
    }
}