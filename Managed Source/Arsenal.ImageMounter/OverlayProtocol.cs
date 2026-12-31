// Copyright (c) 2012-2022, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <https://www.ArsenalRecon.com>
// This source code and API are available under the terms of the Affero General Public
// License v3.
//
// Please see LICENSE.txt for full license terms, including the availability of
// proprietary exceptions.
// Questions, comments, or requests for clarification: https://ArsenalRecon.com/contact/
//

using Arsenal.ImageMounter.IO.Devices;
using Microsoft.Win32.SafeHandles;
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Arsenal.ImageMounter;

internal readonly record struct OverlayDisk(IDisposable Lease, SafeFileHandle Handle, RemovalDisk Identity, RemovalPath Path) : IDisposable
{
    public void Dispose() => Lease.Dispose();
}

internal interface IOverlayRemovalTransport
{
    SafeFileHandle Adapter { get; }
    DeviceProperties? Query(uint number);
    OverlayDisk OpenDisk(uint number, FileAccess access);
    SafeFileHandle OpenOwner(string path);
    int Control(SafeFileHandle handle, uint code, Span<byte> buffer, out uint bytes);
    void RemoveLegacy(uint number);
}

// Mirrors aimwrfltr/inc/fltstats.h. The handle fields are always 64 bits, including on WOW64.
internal static class OverlayProtocol
{
    internal const uint Statistics = 0x88443404;
    internal const uint Preparation = 0x8844F418;
    internal const uint ConfirmedRemove = 0x8844F41C;
    internal const uint BindOwner = 0x8844F420;
    private const uint Version = 1;

    internal enum SaveAction : uint
    {
        Query = 1,
        Prepare = 2,
        Abort = 3
    }

    internal enum Result : uint
    {
        Unavailable = 1,
        Disposable = 2,
        Ready = 3,
        Busy = 4,
        Prepared = 5,
        Aborted = 6,
        Failed = 7
    }

    internal enum Decision : uint
    {
        Query = 1,
        Commit = 2
    }

    internal enum Response : uint
    {
        Unsupported = 1,
        Supported = 2,
        Refused = 3,
        Accepted = 4,
        Indeterminate = 5
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Save
    {
        internal uint Size;
        internal uint Version;
        internal SaveAction Operation;
        internal Result Result;
        internal ulong AttachmentId;
        internal ulong PreparationId;
        internal OverlaySaveStep FailedOperation;
        internal int Status;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Binding
    {
        internal uint Size;
        internal uint Version;
        internal ulong AttachmentId;
        internal ulong DiskHandle;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Remove
    {
        internal uint Size;
        internal uint Version;
        internal Decision Operation;
        internal uint DeviceNumber;
        internal ulong AttachmentId;
        internal ulong PreparationId;
        internal ulong AdapterHandle;
        internal Response Result;
        internal int Status;
    }

    // Only the two capability probes may interpret these no-output errors as legacy.
    private static unsafe bool Exchange<T>(IOverlayRemovalTransport transport, SafeFileHandle handle, uint code,
                                           ref T value, bool probe = false) where T : unmanaged
    {
        int error;
        uint bytes;
        fixed (T* pointer = &value)
        {
            error = transport.Control(handle, code, new(pointer, sizeof(T)), out bytes);
        }

        if (probe && bytes == 0 && error is 1 or 50)
        {
            return false;
        }

        if (error != 0)
        {
            throw new Win32Exception(error);
        }

        if (bytes != sizeof(T))
        {
            throw new InvalidDataException($"Overlay control 0x{code:X8} returned {bytes} of {sizeof(T)} bytes.");
        }

        return true;
    }

    internal static bool IsDisposable(IOverlayRemovalTransport transport, SafeFileHandle disk)
    {
        var stats = default(WriteFilterStatistics);
        _ = Exchange(transport, disk, Statistics, ref stats);
        if (stats.Version != Unsafe.SizeOf<WriteFilterStatistics>() || !stats.IsProtected)
        {
            throw new InvalidDataException("Cannot verify overlay filter state.");
        }

        if (stats.IgnoreFlushBuffers)
        {
            return true;
        }

        if (stats.DelayWriteFailed || !stats.Initialized && stats.LastErrorCode < 0)
        {
            throw new OverlayPersistenceException("Overlay filter reported a write or initialization failure.",
                stats.LastErrorCode < 0 ? stats.LastErrorCode : null,
                stats.DelayWriteFailed ? OverlaySaveStep.DelayedWrite : OverlaySaveStep.Initialize);
        }

        return false;
    }

    internal static Save? SaveRequest(IOverlayRemovalTransport transport, SafeFileHandle handle, SaveAction operation,
                                      ulong attachment = 0, ulong preparation = 0)
    {
        var size = (uint)Unsafe.SizeOf<Save>();
        var reply = new Save
        {
            Size = size,
            Version = Version,
            Operation = operation,
            AttachmentId = attachment,
            PreparationId = preparation
        };
        if (!Exchange(transport, handle, Preparation, ref reply, probe: operation == SaveAction.Query))
        {
            return null;
        }

        if (reply.Size != size || reply.Version != Version || reply.Operation != operation)
        {
            throw new InvalidDataException($"Invalid overlay {operation} header.");
        }

        if (operation == SaveAction.Prepare && reply.AttachmentId == attachment && reply.Result == Result.Failed && reply.Status < 0)
        {
            throw new OverlayPersistenceException("Overlay save failed.", reply.Status, reply.FailedOperation);
        }

        var valid = operation switch
        {
            SaveAction.Query => reply.PreparationId == 0 && (reply.Result == Result.Ready
                ? reply.AttachmentId != 0
                : reply.AttachmentId == 0 && reply.Result is Result.Unavailable or Result.Disposable or Result.Busy),
            SaveAction.Prepare => reply.AttachmentId == attachment && (reply.Result == Result.Prepared
                ? reply.PreparationId != 0
                : reply.PreparationId == 0 && reply.Result is Result.Disposable or Result.Busy),
            SaveAction.Abort => reply.Result == Result.Aborted && reply.AttachmentId == attachment && reply.PreparationId == preparation,
            _ => false
        };
        return valid && reply.Status == 0 && reply.FailedOperation == OverlaySaveStep.None
            ? reply : throw new InvalidDataException($"Invalid overlay {operation} receipt.");
    }

    // DeviceIoControl pins only its target handle. Keep the handle embedded in
    // the input alive independently until the synchronous exchange completes.
    private static T WithHandle<T>(SafeFileHandle handle, Func<ulong, T> action)
    {
        var held = false;
        try
        {
            handle.DangerousAddRef(ref held);
            var value = unchecked((uint)handle.DangerousGetHandle().ToInt64());
            return value is 0 or uint.MaxValue ? throw new IOException("Invalid overlay control handle.") : action(value);
        }
        finally
        {
            if (held)
            {
                handle.DangerousRelease();
            }
        }
    }

    internal static void Bind(IOverlayRemovalTransport transport, SafeFileHandle owner, SafeFileHandle disk, ulong attachment)
    {
        var size = (uint)Unsafe.SizeOf<Binding>();
        var reply = new Binding { Size = size, Version = Version, AttachmentId = attachment };
        _ = WithHandle(disk, value =>
        {
            reply.DiskHandle = value;
            return Exchange(transport, owner, BindOwner, ref reply);
        });

        if (reply.Size != size || reply.Version != Version || reply.AttachmentId != attachment || reply.DiskHandle != 0)
        {
            throw new InvalidDataException("Invalid overlay owner binding receipt.");
        }
    }

    internal static Remove Decide(IOverlayRemovalTransport transport, SafeFileHandle owner, uint number,
                                  ulong attachment, ulong preparation)
    {
        var operation = preparation == 0 ? Decision.Query : Decision.Commit;
        var size = (uint)Unsafe.SizeOf<Remove>();
        var reply = new Remove
        {
            Size = size,
            Version = Version,
            Operation = operation,
            DeviceNumber = number,
            AttachmentId = attachment,
            PreparationId = preparation
        };
        var received = WithHandle(transport.Adapter, value =>
        {
            reply.AdapterHandle = value;
            return Exchange(transport, owner, ConfirmedRemove, ref reply, probe: operation == Decision.Query);
        });

        if (!received)
        {
            return new() { Result = Response.Unsupported };
        }

        if (reply.Size == size && reply.Version == Version && reply.Operation == operation
            && reply.DeviceNumber == number && reply.AttachmentId == attachment
            && reply.PreparationId == preparation && reply.AdapterHandle == 0
            && (reply.Result == Response.Refused && reply.Status < 0
                || reply.Status == 0 && (operation == Decision.Query
                    ? reply.Result is Response.Supported or Response.Unsupported
                    : reply.Result == Response.Accepted)))
        {
            return reply;
        }

        throw new InvalidDataException($"Invalid confirmed removal {operation} receipt.");
    }
}