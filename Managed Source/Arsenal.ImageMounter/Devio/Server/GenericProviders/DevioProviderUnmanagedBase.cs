//  DevioProviderUnmanagedBase.vb
//  
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
// 
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/
// 

using System;
using System.Threading;
using System.Threading.Tasks;

namespace Arsenal.ImageMounter.Devio.Server.GenericProviders;

/// <summary>
/// Base class for implementing <see>IDevioProvider</see> interface with a storage backend where
/// bytes to read from and write to device are provided in an unmanaged memory area.
/// </summary>
public abstract class DevioProviderUnmanagedBase : IDevioProvider
{
    /// <summary>
    /// Event when object is about to be disposed
    /// </summary>
    public event EventHandler? Disposing;

    /// <summary>
    /// Event when object has been disposed
    /// </summary>
    public event EventHandler? Disposed;

    /// <summary>
    /// Determines whether virtual disk is writable or read-only.
    /// </summary>
    /// <value>True if virtual disk can be written to through this instance, or False
    /// if it is opened for reading only.</value>
    /// <returns>True if virtual disk can be written to through this instance, or False
    /// if it is opened for reading only.</returns>
    public abstract bool CanWrite { get; }

    /// <summary>
    /// Indicates whether provider supports dispatching multiple simultaneous I/O requests.
    /// Most implementations do not support this, so by default this implementation returns
    /// false but it can be overridden in derived classes.
    /// </summary>
    public virtual bool SupportsParallel => false;

    /// <summary>
    /// Set to true to force single thread operation even if provider supports multithread
    /// </summary>
    public virtual bool ForceSingleThread { get; set; }

    /// <summary>
    /// Indicates whether provider supports shared image operations with registrations
    /// and reservations.
    /// </summary>
    public virtual bool SupportsShared { get; }

    /// <summary>
    /// Size of virtual disk.
    /// </summary>
    /// <value>Size of virtual disk.</value>
    /// <returns>Size of virtual disk.</returns>
    public abstract long Length { get; }

    /// <summary>
    /// Sector size of virtual disk.
    /// </summary>
    /// <value>Sector size of virtual disk.</value>
    /// <returns>Sector size of virtual disk.</returns>
    public abstract uint SectorSize { get; }

    /// <summary>
    /// Indicates whether lazy writes are used.
    /// </summary>
    public virtual bool UseLazyWrites { get => false; set => throw new NotSupportedException("This provider does not support lazy writing"); }

    unsafe int IDevioProvider.Read(byte[] buffer, int bufferoffset, int count, long fileoffset)
    {
        if (buffer is null)
        {
            throw new ArgumentNullException(nameof(buffer));
        }
        else if (bufferoffset + count > buffer.Length)
        {
            throw new ArgumentException("buffer too small");
        }

        fixed (byte* pinptr = buffer)
        {
            return Read((nint)pinptr, bufferoffset, count, fileoffset);
        }
    }

    unsafe ValueTask<int> IDevioProvider.ReadAsync(Memory<byte> buffer, long fileoffset, CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();

        fixed (void* pinptr = buffer.Span)
        {
            return new(Read((nint)pinptr, 0, buffer.Length, fileoffset));
        }
    }

    unsafe int IDevioProvider.Read(Span<byte> buffer, long fileoffset)
    {
        fixed (void* pinptr = buffer)
        {
            return Read((nint)pinptr, 0, buffer.Length, fileoffset);
        }
    }

    /// <summary>
    /// Reads bytes from virtual disk to a memory area specified by a pointer to unmanaged memory.
    /// </summary>
    /// <param name="buffer">Pointer to unmanaged memory where read bytes are stored.</param>
    /// <param name="bufferoffset">Offset in unmanaged memory buffer where bytes are stored.</param>
    /// <param name="count">Number of bytes to read from virtual disk device.</param>
    /// <param name="fileoffset">Offset at virtual disk device where read starts.</param>
    /// <returns>Returns number of bytes read from device that were stored at specified memory position.</returns>
    public abstract int Read(nint buffer, int bufferoffset, int count, long fileoffset);

    unsafe int IDevioProvider.Write(byte[] buffer, int bufferoffset, int count, long fileoffset)
    {
        if (buffer is null)
        {
            throw new ArgumentNullException(nameof(buffer));
        }
        else if (bufferoffset + count > buffer.Length)
        {
            throw new ArgumentException("buffer too small");
        }

        fixed (byte* pinptr = buffer)
        {
            return Write((nint)pinptr, bufferoffset, count, fileoffset);
        }
    }

    unsafe ValueTask<int> IDevioProvider.WriteAsync(ReadOnlyMemory<byte> buffer, long fileoffset, CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();

        fixed (void* pinptr = buffer.Span)
        {
            return new(Write((nint)pinptr, 0, buffer.Length, fileoffset));
        }
    }

    unsafe int IDevioProvider.Write(ReadOnlySpan<byte> buffer, long fileoffset)
    {
        fixed (void* pinptr = buffer)
        {
            return Write((nint)pinptr, 0, buffer.Length, fileoffset);
        }
    }

    /// <summary>
    /// Writes out bytes to virtual disk device from a memory area specified by a pointer to unmanaged memory.
    /// </summary>
    /// <param name="buffer">Pointer to unmanaged memory area containing bytes to write out to device.</param>
    /// <param name="bufferoffset">Offset in unmanaged memory buffer where bytes to write are located.</param>
    /// <param name="count">Number of bytes to write to virtual disk device.</param>
    /// <param name="fileoffset">Offset at virtual disk device where write starts.</param>
    /// <returns>Returns number of bytes written to device.</returns>
    public abstract int Write(nint buffer, int bufferoffset, int count, long fileoffset);

    /// <summary>
    /// Manage registrations and reservation keys for shared images.
    /// </summary>
    /// <param name="Request">Request data</param>
    /// <param name="Response">Response data</param>
    /// <param name="Keys">List of currently registered keys</param>
    public virtual void SharedKeys(IMDPROXY_SHARED_REQ Request, out IMDPROXY_SHARED_RESP Response, out ulong[] Keys)
        => throw new NotImplementedException();

    private readonly TaskCompletionSource<bool> disposal = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private readonly AsyncLocal<bool?> inDisposal = new();
    private int disposalStarted;

    /// <summary>
    /// Gets whether the provider has reached the end of its disposal path.
    /// </summary>
    public bool IsDisposed { get; private set; }

    /// <summary>
    /// Releases provider resources and raises the disposal notifications.
    /// </summary>
    /// <param name="disposing">True for explicit disposal, false for finalization.</param>
    protected virtual void Dispose(bool disposing)
    {
        try
        {
            OnDisposing(EventArgs.Empty);
        }
        finally
        {
            IsDisposed = true;
            OnDisposed(EventArgs.Empty);
        }
    }

    private Task DisposeOnce()
    {
        // Claim cleanup before entering derived code. A notification can reenter
        // either entry point and must not wait for its own callback to return.
        if (Interlocked.Exchange(ref disposalStarted, 1) != 0)
        {
            return inDisposal.Value == true && !disposal.Task.IsCompleted ? Task.CompletedTask : disposal.Task;
        }

        inDisposal.Value = true;
        try
        {
            Dispose(true);
            GC.SuppressFinalize(this);
            disposal.SetResult(true);
        }
        catch (Exception ex)
        {
            disposal.SetException(ex);
        }
        finally
        {
            // A non-null value, even false, keeps this provider's key in the caller's execution context.
            inDisposal.Value = null;
        }

        return disposal.Task;
    }

    /// <summary>
    /// Releases resources through the same virtual cleanup hook as <see cref="Dispose()"/>.
    /// Providers with asynchronous cleanup can override this method.
    /// </summary>
    public virtual ValueTask DisposeAsync() => new(DisposeOnce());

    ~DevioProviderUnmanagedBase()
    {
        if (!IsDisposed)
        {
            Dispose(false);
        }
    }

    /// <summary>
    /// Releases all resources used by this instance.
    /// </summary>
    public void Dispose() => DisposeOnce().GetAwaiter().GetResult();

    /// <summary>
    /// Raises Disposing event.
    /// </summary>
    /// <param name="e">Event arguments</param>
    protected virtual void OnDisposing(EventArgs e) => Disposing?.Invoke(this, e);

    /// <summary>
    /// Raises Disposed event.
    /// </summary>
    /// <param name="e">Event arguments</param>
    protected virtual void OnDisposed(EventArgs e) => Disposed?.Invoke(this, e);
}