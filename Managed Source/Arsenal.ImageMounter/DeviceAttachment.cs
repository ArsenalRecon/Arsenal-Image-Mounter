//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using System;
using System.Diagnostics;
using System.Threading;

namespace Arsenal.ImageMounter;

/// <summary>
/// Coordinates a synchronous create request with its owner. Callbacks run on the
/// mounting thread and must not wait for service exit, UI work or another mount.
/// The caller owns rollback once the driver has assigned a device, including
/// when cancellation or a readiness check subsequently fails.
/// </summary>
public abstract class DeviceAttachment
{
    /// <summary>
    /// Enter a short operation scope before submission or a readiness change.
    /// For an assigned device, verify it still belongs to this request.
    /// </summary>
    public abstract IDisposable Enter(bool assigned, CancellationToken cancellationToken);

    /// <summary>Release any exclusive overlay reservation immediately before submission.</summary>
    public virtual void BeforeSubmit() { }

    /// <summary>
    /// Record the successful create reply and normalized paths before leaving the submission scope.
    /// The adapter has accepted the logical unit. Windows disk discovery may still be pending.
    /// </summary>
    public abstract void Assigned(DeviceProperties device);

    /// <summary>
    /// Called in the submission scope before cancellation is observed. The default
    /// implementation calls <see cref="Assigned"/>. Override to save the rollback
    /// target alongside the ownership record for an unpublished attachment.
    /// </summary>
    /// <param name="device">The successful create reply.</param>
    /// <param name="target">The original assignment for <see cref="ScsiAdapter.RollbackDevice"/>.</param>
    protected virtual void OnAssigned(DeviceProperties device, DeviceRollbackTarget target)
        => Assigned(device);

    internal AdapterAssignments.Assignment Submit(AdapterAssignments table, Func<DeviceProperties> create,
                                                  ref uint number, CancellationToken token)
    {
        AdapterAssignments.Assignment assignment;
        using (Enter(false, token))
        {
            token.ThrowIfCancellationRequested();
            assignment = table.Submit(create, token, BeforeSubmit);
            number = assignment.Reply.DeviceNumber;
            OnAssigned(assignment.Reply, new(assignment));
        }

        token.ThrowIfCancellationRequested();
        return assignment;
    }

    internal static void Pause(TimeSpan delay, CancellationToken token)
    {
        if (!token.CanBeCanceled)
        {
            Thread.Sleep(delay);
        }
        else if (token.WaitHandle.WaitOne(delay))
        {
            token.ThrowIfCancellationRequested();
        }
    }
}

// Only serialize the native submission and ownership decisions for one adapter.
// Keep opaque generation markers, never paths or service references, in the table.
internal sealed class AdapterAssignments
{
    private readonly System.Collections.Generic.Dictionary<uint, object> current = new();

    // A caller removing by number did not necessarily receive the creation
    // assignment. Share its generation if present, without superseding it.
    internal Assignment? Capture(uint number, Func<uint, DeviceProperties?> query)
    {
        if (number >= ScsiAdapter.AutoDeviceNumber)
        {
            throw new ArgumentOutOfRangeException(nameof(number));
        }

        lock (current)
        {
            if (query(number) is not { } device)
            {
                current.Remove(number);
                return null;
            }

            if (device.DeviceNumber != number || device.DiskSize <= 0 || device.BytesPerSector == 0)
            {
                throw new System.IO.IOException($"Incomplete identity for device {number:X6}.");
            }

            if (!current.TryGetValue(number, out var generation))
            {
                generation = new object();
                current.Add(number, generation);
            }

            return new(this, device, generation, existing: true);
        }
    }

    internal sealed class Assignment(AdapterAssignments owner, DeviceProperties reply, object generation, bool existing = false)
    {
        internal DeviceProperties Reply => reply;

        internal bool BelongsTo(AdapterAssignments adapter) => ReferenceEquals(owner, adapter);

        // The attachment callback can edit DeviceProperties.Filename before the first identity check.
        private readonly DeviceProperties initial = existing ? reply : reply.Snapshot();
        private DeviceProperties? verified = existing ? reply : null;

        private bool? Matches(Func<uint, DeviceProperties?> query)
        {
            if (!owner.current.TryGetValue(reply.DeviceNumber, out var latest) || !ReferenceEquals(latest, generation))
            {
                return false;
            }

            if (query(reply.DeviceNumber) is not { } actual)
            {
                owner.current.Remove(reply.DeviceNumber);
                return false;
            }

            if (actual.DiskSize == 0)
            {
                return null;
            }

            if (actual.DeviceNumber != reply.DeviceNumber || actual.DiskSize < 0 || actual.BytesPerSector == 0)
            {
                throw new System.IO.IOException($"Incomplete identity for device {reply.DeviceNumber:X6}.");
            }

            if (!SameDevice(verified ?? initial, actual, verified is null))
            {
                owner.current.Remove(reply.DeviceNumber);
                return false;
            }

            verified = actual;
            return true;
        }

        private void VerifyReadOnly()
        {
            if (reply.Flags.HasFlag(DeviceFlags.ReadOnly) && !verified!.Flags.HasFlag(DeviceFlags.ReadOnly))
            {
                throw new System.IO.IOException($"Device {reply.DeviceNumber:X6} is unexpectedly writable.");
            }
        }

        private System.IO.IOException MissingDevice()
            => new($"Device {reply.DeviceNumber:X6} disappeared or was replaced during creation.");

        private System.IO.IOException IncompleteResponse(int attempts)
            => new($"Incomplete adapter response for device {reply.DeviceNumber:X6} after {attempts} queries.");

        // Windows may still be retiring the previous disk at this address. Only the first
        // identity check may wait for discovery. Mutations and rollback keep their short checks.
        internal void VerifyInitial(Func<uint, DeviceProperties?> query, CancellationToken token,
                                    Action<TimeSpan, CancellationToken>? pause = null, Func<TimeSpan>? elapsed = null)
        {
            var timer = elapsed is null ? Stopwatch.StartNew() : null;
            TimeSpan Remaining() => TimeSpan.FromSeconds(10) - (elapsed?.Invoke() ?? timer!.Elapsed);

            var attempts = 0;
            while (true)
            {
                token.ThrowIfCancellationRequested();
                var remaining = Remaining();
                if (remaining < TimeSpan.Zero)
                {
                    break;
                }

                // Another submission may hold the adapter lock while calling the driver.
                if (!Monitor.TryEnter(owner.current, (int)Math.Min(50, remaining.TotalMilliseconds)))
                {
                    continue;
                }

                try
                {
                    token.ThrowIfCancellationRequested();
                    if (Remaining() < TimeSpan.Zero)
                    {
                        break;
                    }

                    attempts++;
                    var match = Matches(query);
                    token.ThrowIfCancellationRequested();
                    if (match is false)
                    {
                        throw MissingDevice();
                    }

                    if (match is true)
                    {
                        VerifyReadOnly();
                        return;
                    }
                }
                finally
                {
                    Monitor.Exit(owner.current);
                }

                remaining = Remaining();
                if (remaining < TimeSpan.FromMilliseconds(1))
                {
                    break;
                }

                var delay = TimeSpan.FromMilliseconds(attempts switch
                {
                    <= 3 => 50,
                    4 => 100,
                    5 => 200,
                    _ => 250
                });
                (pause ?? DeviceAttachment.Pause)(delay > remaining ? remaining : delay, token);
            }

            throw IncompleteResponse(attempts);
        }

        internal void Verify(Func<uint, DeviceProperties?> query, Action? change = null,
                             CancellationToken token = default, DeviceAttachment? attachment = null,
                             Action<TimeSpan, CancellationToken>? pause = null)
        {
            if (!Decide(query, () =>
            {
                VerifyReadOnly();
                change?.Invoke();
            }, token, attachment, pause))
            {
                throw MissingDevice();
            }
        }

        internal bool IsCurrent(Func<uint, DeviceProperties?> query) => Decide(query, null);

        // Never hold the generation lock while walking the device tree.
        // Null means the device is still listed but its identity is pending.
        internal bool? CheckCurrentOnce(Func<uint, DeviceProperties?> query)
        {
            lock (owner.current)
            {
                return Matches(query);
            }
        }

        // A post-flush recheck may only use a complete, immediate reply.
        internal bool IsCurrentOnce(Func<uint, DeviceProperties?> query)
            => CheckCurrentOnce(query) ?? throw IncompleteResponse(1);

        // A null match means listed but not ready. Release both scopes before a new decision.
        private bool Decide(Func<uint, DeviceProperties?> query, Action? change, CancellationToken token = default,
                            DeviceAttachment? attachment = null, Action<TimeSpan, CancellationToken>? pause = null)
        {
            for (var attempt = 1; ; attempt++)
            {
                token.ThrowIfCancellationRequested();
                using (attachment?.Enter(true, token))
                {
                    lock (owner.current)
                    {
                        if (Matches(query) is bool matches)
                        {
                            if (matches)
                            {
                                token.ThrowIfCancellationRequested();
                                change?.Invoke();
                            }

                            return matches;
                        }
                    }
                }

                if (attempt == 4)
                {
                    throw IncompleteResponse(attempt);
                }

                (pause ?? DeviceAttachment.Pause)(TimeSpan.FromMilliseconds(50), token);
            }
        }

        private void CompleteRemoval(Action<uint> remove)
        {
            remove(reply.DeviceNumber);
            owner.current.Remove(reply.DeviceNumber);
        }

        // Safe removal must see the original failure even if the device
        // disappears. Its caller owns any volumes already taken offline.
        internal void RemoveVerified(Func<uint, DeviceProperties?> query, Action<uint> remove)
        {
            if (!Decide(query, () => CompleteRemoval(remove)))
            {
                throw new System.IO.IOException($"Device {reply.DeviceNumber:X6} disappeared or was replaced during removal.");
            }
        }

        internal void Rollback(Func<uint, DeviceProperties?> query, Action<uint> remove)
        {
            Exception? failure = null;
            Decide(query, () =>
            {
                try
                {
                    CompleteRemoval(remove);
                }
                catch (Exception ex)
                {
                    failure = ex;
                }
            });

            if (failure is null)
            {
                return;
            }

            // Revalidate the generation independently. Never repeat the failed removal.
            bool remains;
            try
            {
                remains = IsCurrent(query);
            }
            catch (Exception verification)
            {
                throw new AggregateException(failure, verification);
            }

            if (remains)
            {
                System.Runtime.ExceptionServices.ExceptionDispatchInfo.Capture(failure).Throw();
            }
        }
    }

    internal Assignment Submit(Func<DeviceProperties> create, CancellationToken token, Action? before = null)
    {
        while (!Monitor.TryEnter(current, 50))
        {
            token.ThrowIfCancellationRequested();
        }

        try
        {
            token.ThrowIfCancellationRequested();
            before?.Invoke();
            var reply = create();
            var generation = new object();
            current[reply.DeviceNumber] = generation;
            return new(this, reply, generation);
        }
        finally
        {
            Monitor.Exit(current);
        }
    }

    private static DeviceFlags StableFlags(DeviceFlags flags)
    {
        var backing = flags & (DeviceFlags.TypeFile | DeviceFlags.TypeVM);
        var media = (flags & DeviceFlags.DeviceTypeCD) == DeviceFlags.DeviceTypeCD
            ? DeviceFlags.DeviceTypeCD : DeviceFlags.DeviceTypeHD;
        var mode = backing == DeviceFlags.TypeFile ? flags & DeviceFlags.FileTypeBuffered : default;
        return backing | media | (flags & DeviceFlags.WriteOverlay)
            | (mode == DeviceFlags.FileTypeBuffered ? default : mode);
    }

    internal static bool SameDevice(DeviceProperties expected, DeviceProperties actual, bool initial = false)
        => expected.DeviceNumber == actual.DeviceNumber && expected.DiskSize == actual.DiskSize
        && expected.BytesPerSector == actual.BytesPerSector && expected.ImageOffset == actual.ImageOffset
        && (StableFlags(expected.Flags) == StableFlags(actual.Flags)
            || initial && (expected.Flags & (DeviceFlags.TypeFile | DeviceFlags.TypeVM)) == DeviceFlags.TypeFile
            && (expected.Flags & DeviceFlags.FileTypeBuffered) == DeviceFlags.FileTypeParallel
            && (actual.Flags & DeviceFlags.FileTypeBuffered) == 0
            && StableFlags(expected.Flags & ~DeviceFlags.FileTypeParallel) == StableFlags(actual.Flags))
        && StringComparer.OrdinalIgnoreCase.Equals(expected.Filename ?? "", actual.Filename ?? "")
        && StringComparer.OrdinalIgnoreCase.Equals(expected.WriteOverlayImageFile ?? "", actual.WriteOverlayImageFile ?? "");
}