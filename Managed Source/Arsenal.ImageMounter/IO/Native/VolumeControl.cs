//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Microsoft.Win32.SafeHandles;
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Threading;
using System.Threading.Tasks;

namespace Arsenal.ImageMounter.IO.Native;

/// <summary>Single-attempt volume operations and the existing public dismount retry policy.</summary>
internal sealed class VolumeControl(Func<SafeFileHandle, bool> flush, Func<SafeFileHandle, uint, bool> control, Func<int> lastError)
{
    internal void Flush(SafeFileHandle volume) => Check(flush(volume), "FlushFileBuffers");

    internal void Lock(SafeFileHandle volume) => Check(TryLock(volume), "FSCTL_LOCK_VOLUME");

    private bool TryLock(SafeFileHandle volume) => control(volume, NativeConstants.FSCTL_LOCK_VOLUME);

    internal void Dismount(SafeFileHandle volume) => Check(TryDismount(volume), "FSCTL_DISMOUNT_VOLUME");

    private bool TryDismount(SafeFileHandle volume) => control(volume, NativeConstants.FSCTL_DISMOUNT_VOLUME);

    private void Check(bool success, string operation)
    {
        if (!success)
        {
            var error = lastError();
            throw new Win32Exception(error, $"{operation}: {new Win32Exception(error).Message}");
        }
    }

    // Only the standalone dismount helpers retry access denied, tolerate failed
    // flushes and permit an explicit forced dismount without a successful lock.
    private void BeginAttempt(SafeFileHandle volume, int attempt)
    {
        if (attempt > 0)
        {
            Trace.WriteLine("Error locking volume, retrying...");
        }

        _ = flush(volume);
    }

    private bool? FinishAttempt(SafeFileHandle volume, bool force, int attempt)
    {
        if (!TryLock(volume))
        {
            if (lastError() == NativeConstants.ERROR_ACCESS_DENIED && attempt < 10)
            {
                return null;
            }

            if (!force)
            {
                return false;
            }
        }

        return TryDismount(volume);
    }

    internal bool DismountWithRetry(SafeFileHandle volume, bool force, Action<int> pause)
    {
        for (var attempt = 0; ; attempt++)
        {
            BeginAttempt(volume, attempt);
            pause(300);
            if (FinishAttempt(volume, force, attempt) is bool result)
            {
                return result;
            }
        }
    }

    internal async Task<bool> DismountWithRetryAsync(SafeFileHandle volume, bool force, CancellationToken token,
                                                     Func<int, CancellationToken, Task> pause)
    {
        for (var attempt = 0; ; attempt++)
        {
            BeginAttempt(volume, attempt);
            await pause(300, token).ConfigureAwait(false);
            if (FinishAttempt(volume, force, attempt) is bool result)
            {
                return result;
            }
        }
    }
}