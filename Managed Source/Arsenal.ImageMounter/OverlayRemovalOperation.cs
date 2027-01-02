// Copyright (c) 2012-2022, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <https://www.ArsenalRecon.com>
// This source code and API are available under the terms of the Affero General Public
// License v3.
//
// Please see LICENSE.txt for full license terms, including the availability of
// proprietary exceptions.
// Questions, comments, or requests for clarification: https://ArsenalRecon.com/contact/
//

using Arsenal.ImageMounter.IO.Native;
using Microsoft.Win32.SafeHandles;
using System;
using System.IO;
using static Arsenal.ImageMounter.OverlayProtocol;

namespace Arsenal.ImageMounter;

/// <summary>Step reported by the write filter when saving a retained overlay.</summary>
public enum OverlaySaveStep : uint
{
    /// <summary>No specific metadata operation was reported.</summary>
    None,
    /// <summary>Initialize the overlay.</summary>
    Initialize,
    /// <summary>Check previously deferred writes.</summary>
    DelayedWrite,
    /// <summary>Read the original header.</summary>
    ReadHeader,
    /// <summary>Write the updated header.</summary>
    WriteHeader,
    /// <summary>Write the allocation table.</summary>
    WriteTable,
    /// <summary>Flush the overlay.</summary>
    Flush
}

/// <summary>Failure to establish, persist or remove a retained overlay. This is separate from volume lock failures.</summary>
public sealed class OverlayPersistenceException : IOException
{
    internal OverlayPersistenceException(string message, Exception? inner = null) : base(message, inner)
    {
    }

    internal OverlayPersistenceException(string message, int? status, OverlaySaveStep step = OverlaySaveStep.None)
        : base(status.HasValue ? $"{message} NTSTATUS 0x{status:X8}, step {step}." : $"{message} Step {step}.")
    {
        NativeStatus = status;
        FailedOperation = step;
    }

    /// <summary>Original NTSTATUS when reported by the driver. Transport exceptions are preserved in InnerException.</summary>
    public int? NativeStatus { get; }

    /// <summary>Native save step, if supplied.</summary>
    public OverlaySaveStep FailedOperation { get; }

    /// <summary>Original device number when reported by orderly removal.</summary>
    public uint? DeviceNumber { get; private set; }

    /// <summary>Save receipt or compatibility result, if negotiation completed.</summary>
    public OverlaySaveResult? SaveResult { get; private set; }

    /// <summary>Removal evidence at the point of failure.</summary>
    public OverlayRemovalResult RemovalResult { get; private set; }

    /// <summary>True only when orderly removal positively withdrew the same reservation.</summary>
    public bool AbortConfirmed { get; private set; }

    internal bool IdentityChanged { get; init; }

    internal OverlayPersistenceException ForAttempt(uint number, OverlayRemovalOperation? attempt)
    {
        DeviceNumber = number;
        SaveResult = attempt?.SaveResult;
        RemovalResult = attempt?.RemovalResult ?? OverlayRemovalResult.NotSubmitted;
        AbortConfirmed = attempt?.AbortConfirmed == true;
        return this;
    }
}

/// <summary>Result of negotiating and saving the overlay before a removal decision.</summary>
public enum OverlaySaveResult
{
    /// <summary>No retained overlay. Use the existing removal path.</summary>
    NotRequired,
    /// <summary>The driver stack explicitly lacks a required control.</summary>
    Unsupported,
    /// <summary>The filter cannot offer confirmed removal for this attachment.</summary>
    Unavailable,
    /// <summary>The filter confirmed the save and reserved the attachment for this attempt.</summary>
    Prepared
}

/// <summary>Evidence received for the removal request, independent of the save receipt.</summary>
public enum OverlayRemovalResult
{
    /// <summary>No removal request was made.</summary>
    NotSubmitted,
    /// <summary>The driver accepted this exact attempt. Physical detach may still be pending.</summary>
    Accepted,
    /// <summary>The driver explicitly refused this attempt.</summary>
    Refused,
    /// <summary>Acceptance is unknown. Do not retry by device number.</summary>
    Indeterminate,
    /// <summary>Legacy removal returned without confirming either persistence or acceptance.</summary>
    LegacyUnverified
}

/// <summary>
/// Owns one low-level overlay removal attempt. Keep the adapter open and the disk quiescent.
/// A successful save alone does not establish removal. Dispose promptly on all paths.
/// </summary>
public sealed class OverlayRemovalOperation : IDisposable
{
    private readonly object sync = new();
    private readonly IOverlayRemovalTransport transport;
    private readonly AdapterAssignments.Assignment assignment;
    private SafeFileHandle? owner;
    private ulong attachment;
    private ulong preparation;
    private bool disposed;

    private OverlayRemovalOperation(IOverlayRemovalTransport transport, AdapterAssignments.Assignment assignment)
    {
        this.transport = transport;
        this.assignment = assignment;
    }

    /// <summary>Outcome of the original save, including after an abort.</summary>
    public OverlaySaveResult SaveResult { get; private set; }

    /// <summary>Outcome of the single removal decision.</summary>
    public OverlayRemovalResult RemovalResult { get; private set; }

    /// <summary>True only after a matching abort receipt. Revalidate disk and volume ownership before recovery.</summary>
    public bool AbortConfirmed { get; private set; }

    /// <summary>Failure of an explicit abort or best-effort abort during disposal.</summary>
    public OverlayPersistenceException? AbortError { get; private set; }

    internal static OverlayRemovalOperation Prepare(IOverlayRemovalTransport transport, AdapterAssignments assignments, uint number)
    {
        if (number >= ScsiAdapter.AutoDeviceNumber)
        {
            throw new ArgumentOutOfRangeException(nameof(number));
        }

        try
        {
            var assignment = assignments.Capture(number, transport.Query)
                ?? throw new OverlayPersistenceException($"Device {number:X6} is missing.");
            return Prepare(transport, assignment, expected: null);
        }
        catch (Exception ex) when (ex is not OverlayPersistenceException)
        {
            throw new OverlayPersistenceException($"Cannot prepare overlay removal for device {number:X6}.", ex);
        }
    }

    // Orderly removal already owns the original generation. Never capture a fresh one by number.
    internal static OverlayRemovalOperation Prepare(IOverlayRemovalTransport transport, AdapterAssignments.Assignment assignment,
                                                     (RemovalDisk Disk, RemovalPath Path)? expected)
    {
        var operation = new OverlayRemovalOperation(transport, assignment);
        try
        {
            operation.SaveResult = operation.Prepare(assignment.Reply, expected);
            return operation;
        }
        catch (Exception ex) when (ex is not OverlayPersistenceException)
        {
            throw new OverlayPersistenceException($"Cannot prepare overlay removal for device {assignment.Reply.DeviceNumber:X6}.", ex);
        }
        finally
        {
            if (operation.SaveResult != OverlaySaveResult.Prepared)
            {
                operation.CloseOwner();
            }
        }
    }

    private static bool IsRam(string path)
    {
        static bool Matches(string path, string name)
            => path.StartsWith(name, StringComparison.OrdinalIgnoreCase) && (path.Length == name.Length || path[name.Length] == '\\');

        return Matches(path, @"\??\awealloc") || Matches(path, @"\\?\awealloc")
            || Matches(path, @"\\.\awealloc") || Matches(path, @"\Device\awealloc");
    }

    private OverlaySaveResult Prepare(DeviceProperties device, (RemovalDisk Disk, RemovalPath Path)? expected)
    {
        var name = device.WriteOverlayImageFile;
        var overlay = device.Flags.HasFlag(DeviceFlags.WriteOverlay);
        if (!overlay && string.IsNullOrEmpty(name))
        {
            return OverlaySaveResult.NotRequired;
        }

        if (!overlay || name is null || string.IsNullOrWhiteSpace(name))
        {
            throw new OverlayPersistenceException("Incomplete write overlay identity.");
        }

        if (IsRam(name))
        {
            return OverlaySaveResult.NotRequired;
        }

        var number = device.DeviceNumber;
        RemovalDisk identity;
        RemovalPath path;
        using (var inspection = transport.OpenDisk(number, 0))
        {
            identity = inspection.Identity;
            path = inspection.Path;
            if (identity.Type != DeviceType.Disk || expected is { } target && (target.Disk != identity || target.Path != path)
                || !assignment.IsCurrentOnce(transport.Query))
            {
                throw new OverlayPersistenceException("Cannot verify overlay disk identity.") { IdentityChanged = true };
            }

            if (IsDisposable(transport, inspection.Handle))
            {
                return OverlaySaveResult.NotRequired;
            }
        }

        using (var disk = transport.OpenDisk(number, FileAccess.ReadWrite))
        {
            if (disk.Identity != identity || disk.Path != path || !assignment.IsCurrentOnce(transport.Query))
            {
                throw new OverlayPersistenceException("Overlay disk changed before owner binding.") { IdentityChanged = true };
            }

            var query = SaveRequest(transport, disk.Handle, SaveAction.Query);
            switch (query?.Result)
            {
                case null:
                    return OverlaySaveResult.Unsupported;
                case Result.Unavailable:
                    // This can also mean the current attachment lost its binding.
                    return OverlaySaveResult.Unavailable;
                case Result.Disposable:
                    return OverlaySaveResult.NotRequired;
                case Result.Ready:
                    attachment = query.Value.AttachmentId;
                    break;
                default:
                    throw new OverlayPersistenceException("Another owner is preparing this overlay.");
            }

            owner = transport.OpenOwner($@"\\?\GLOBALROOT\Device\AIMWrFltrOwner-{attachment:X16}");
            Bind(transport, owner, disk.Handle, attachment);
        }

        // A physical disk open can delay detach. Only the bound control open survives binding.
        var capability = Decide(transport, owner, number, attachment, 0);
        if (capability.Result == Response.Unsupported)
        {
            return OverlaySaveResult.Unsupported;
        }

        if (capability.Result == Response.Refused)
        {
            throw new OverlayPersistenceException("Confirmed removal query refused.", capability.Status);
        }

        var save = SaveRequest(transport, owner, SaveAction.Prepare, attachment)!.Value;
        if (save.Result == Result.Disposable)
        {
            return OverlaySaveResult.NotRequired;
        }

        if (save.Result != Result.Prepared)
        {
            throw new OverlayPersistenceException("Another owner is preparing this overlay.");
        }

        preparation = save.PreparationId;
        return OverlaySaveResult.Prepared;
    }

    /// <summary>Submit a prepared removal once. Inspect RemovalResult on error and abort before considering recovery.</summary>
    public void Remove() => Submit(legacy: false);

    /// <summary>
    /// Explicitly accept unverified legacy cleanup only when a required control is explicitly unsupported.
    /// No persistence or acceptance guarantee is provided.
    /// </summary>
    public void RemoveUnverified() => Submit(legacy: true);

    private void Submit(bool legacy)
    {
        lock (sync)
        {
            if (disposed || RemovalResult != OverlayRemovalResult.NotSubmitted
                || (legacy ? SaveResult != OverlaySaveResult.Unsupported
                    : SaveResult != OverlaySaveResult.Prepared))
            {
                throw new InvalidOperationException("This removal choice is not available for the current overlay attempt.");
            }

            try
            {
                assignment.RemoveVerified(transport.Query, number =>
                {
                    if (legacy)
                    {
                        RemovalResult = OverlayRemovalResult.Indeterminate;
                        transport.RemoveLegacy(number);
                        RemovalResult = OverlayRemovalResult.LegacyUnverified;
                    }
                    else
                    {
                        CommitVerified(number);
                    }
                });
            }
            catch (Exception ex) when (ex is not OverlayPersistenceException)
            {
                throw new OverlayPersistenceException($"Overlay removal failed ({RemovalResult}).", ex)
                    .ForAttempt(assignment.Reply.DeviceNumber, this);
            }
        }
    }

    // The caller holds the assignment gate and exclusively owns this operation.
    // Mark the decision uncertain before entering the transport, even if it throws.
    internal void CommitVerified(uint number)
    {
        if (owner is null || number != assignment.Reply.DeviceNumber || SaveResult != OverlaySaveResult.Prepared
            || RemovalResult != OverlayRemovalResult.NotSubmitted)
        {
            throw new InvalidOperationException("No matching overlay preparation is pending.");
        }

        RemovalResult = OverlayRemovalResult.Indeterminate;
        try
        {
            var reply = Decide(transport, owner, number, attachment, preparation);
            if (reply.Result == Response.Refused)
            {
                RemovalResult = OverlayRemovalResult.Refused;
                throw new OverlayPersistenceException("Confirmed removal refused.", reply.Status).ForAttempt(number, this);
            }

            if (reply.Result != Response.Accepted)
            {
                throw new OverlayPersistenceException("Removal acceptance could not be established.").ForAttempt(number, this);
            }

            RemovalResult = OverlayRemovalResult.Accepted;
            CloseOwner();
        }
        catch (Exception ex) when (ex is not OverlayPersistenceException)
        {
            throw new OverlayPersistenceException($"Overlay removal failed ({RemovalResult}).", ex).ForAttempt(number, this);
        }
    }

    private void CloseOwner()
    {
        var handle = owner;
        owner = null;
        handle?.Dispose();
    }

    /// <summary>
    /// Abort a pending reservation and release the owner. Throws on an unconfirmed abort.
    /// An accepted removal cannot be undone.
    /// </summary>
    public void Abort()
    {
        lock (sync)
        {
            if (disposed || owner is null)
            {
                throw new InvalidOperationException("No overlay preparation is pending.");
            }

            AbortPending();
            if (AbortError is not null)
            {
                throw AbortError;
            }
        }
    }

    private void AbortPending()
    {
        disposed = true;
        try
        {
            _ = SaveRequest(transport, owner!, SaveAction.Abort, attachment, preparation);
            AbortConfirmed = true;
        }
        catch (Exception ex)
        {
            AbortError = new OverlayPersistenceException("Could not confirm withdrawal of the overlay preparation.", ex)
                .ForAttempt(assignment.Reply.DeviceNumber, this);
        }
        finally
        {
            CloseOwner();
        }
    }

    /// <summary>Attempts to abort any outstanding reservation without masking a primary failure. Check AbortError on recovery.</summary>
    public void Dispose()
    {
        lock (sync)
        {
            if (owner is not null)
            {
                AbortPending();
            }

            disposed = true;
        }
    }
}