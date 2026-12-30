//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.ExceptionServices;
using System.Runtime.InteropServices;

namespace Arsenal.ImageMounter.Devio.Server.SpecializedProviders;

/// <summary>
/// Shared libyal ownership rules. Each native call that supplies an error
/// transfers a separate object, including when both close and free fail.
/// </summary>
internal static class LibYalCleanup
{
    internal delegate int Close(nint handle, out nint error);
    internal delegate int Free(ref nint handle, out nint error);
    internal delegate void FreeError(ref nint error);

    internal static IOException CreateError(SafeHandle error, string message)
    {
        using (error)
        {
            if (error.IsInvalid)
            {
                return new IOException(message);
            }

            try
            {
                return new IOException($"{message}: {error}");
            }
            catch (Exception ex)
            {
                // Formatting a native backtrace must not replace the operation failure.
                return new IOException(message, ex);
            }
        }
    }

    internal static bool ReleaseError(ref nint error, FreeError free)
    {
        try
        {
            free(ref error);
            return true;
        }
        catch (Exception ex)
        {
            Report(ex);
            return false;
        }
    }

    internal static Exception? Release(nint handle, Close? close, Free free, Func<nint, string, IOException> createError)
    {
        void CloseFile()
        {
            nint error = 0;
            if (close is not null && (close(handle, out error) != 0 || error != 0))
            {
                throw createError(error, $"{close.Method.Name} failed");
            }
        }

        void FreeFile()
        {
            // Free consumes a pointer slot even on failure. Never retry it.
            var slot = handle;
            nint error = 0;
            if (free(ref slot, out error) != 1 || error != 0)
            {
                throw createError(error, $"{free.Method.Name} failed");
            }
        }

        try
        {
            ProviderCleanup.Run(CloseFile, FreeFile);
            return null;
        }
        catch (Exception ex)
        {
            // A held reference can defer release beyond explicit disposal.
            Report(ex);
            return ex;
        }
    }

    internal static void CheckRelease(Exception? failure, Exception? primary)
    {
        if (failure is null)
        {
            return;
        }

        if (primary is null)
        {
            ExceptionDispatchInfo.Capture(failure).Throw();
        }
        else
        {
            ProviderCleanup.Attach(primary, [failure]);
        }
    }

    private static void Report(Exception failure)
    {
        try
        {
            Trace.TraceError("{0}", failure);
            if (failure.Data["ProviderCleanup"] is AggregateException secondary)
            {
                Trace.TraceError("{0}", secondary);
            }
        }
        catch (Exception)
        {
            // Trace listeners must not throw from SafeHandle.ReleaseHandle.
        }
    }
}