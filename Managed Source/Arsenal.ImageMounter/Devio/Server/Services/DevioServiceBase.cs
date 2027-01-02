//  DevioServiceBase.cs
//  
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
// 
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/
// 

using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using Arsenal.ImageMounter.IO.Devices;
using Arsenal.ImageMounter.IO.Native;
using LTRData.Extensions.Formatting;
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Threading;
using System.Threading.Tasks;

namespace Arsenal.ImageMounter.Devio.Server.Services;

/// <summary>
/// Base class for classes that implement functionality for acting as server end of
/// Devio communication. Derived classes implement communication mechanisms and
/// use an object implementing <see>IDevioProvider</see> interface as storage backend
/// for I/O requests received from client.
/// </summary>
/// <remarks>
/// Creates a new service instance with enough data to later run a service that acts as server end in Devio
/// communication.
/// </remarks>
/// <param name="devioProvider">IDevioProvider object to that serves as storage backend for this service.</param>
/// <param name="ownsProvider">Indicates whether DevioProvider object will be automatically closed when this
/// instance is disposed.</param>
public abstract class DevioServiceBase(IDevioProvider devioProvider, bool ownsProvider) : IVirtualDiskService
{
    public Exception? Exception { get; set; }

    protected Thread? ServiceThread { get; private set; }

    /// <summary>
    /// IDevioProvider object used by this instance.
    /// </summary>
    public IDevioProvider DevioProvider { get; private set; } = devioProvider
        ?? throw new ArgumentNullException(nameof(devioProvider));

    /// <summary>
    /// ScsiAdapter object used when StartServiceThreadAndMount was called. This object
    /// is used to remove the device when DismountAndStopServiceThread is called.
    /// </summary>
    /// <returns></returns>
    public ScsiAdapter? ScsiAdapter { get; private set; }

    /// <summary>
    /// Indicates whether DevioProvider will be automatically closed when this instance
    /// is disposed.
    /// </summary>
    public bool OwnsProvider { get; } = ownsProvider;

    /// <summary>
    /// Size of virtual disk device.
    /// </summary>
    /// <value>Size of virtual disk device.</value>
    /// <returns>Size of virtual disk device.</returns>
    public virtual long DiskSize { get; set; } = devioProvider.Length;

    /// <summary>
    /// Offset in disk image where this virtual disk device begins.
    /// </summary>
    /// <value>Offset in disk image where this virtual disk device begins.</value>
    /// <returns>Offset in disk image where this virtual disk device begins.</returns>
    public virtual long Offset { get; set; }

    /// <summary>
    /// Sector size of virtual disk device.
    /// </summary>
    /// <value>Sector size of virtual disk device.</value>
    /// <returns>Sector size of virtual disk device.</returns>
    public virtual uint SectorSize { get; set; } = devioProvider.SectorSize;

    /// <summary>
    /// Create a persistent virtual file at client side that can be reopened again
    /// after being closed, without dropping connection to the server side. Currently
    /// only implemented for deviodrv services.
    /// </summary>
    public virtual bool Persistent { get; set; }

    /// <summary>
    /// Description of service.
    /// </summary>
    public virtual string? Description { get; set; }

    /// <summary>
    /// When overridden in an implementing class, returns name of or path to a client connected
    /// to this server instance. For example, a computer name and port, IP address or pipe path.
    /// </summary>
    public virtual string? ClientName => ProxyObjectName;

    /// <summary>
    /// Event raised when service thread is ready to start accepting connection from a client.
    /// </summary>
    public event EventHandler? ServiceReady;

    protected virtual void OnServiceReady(EventArgs e)
        => ServiceReady?.Invoke(this, e);

    /// <summary>
    /// Event raised when service initialization fails.
    /// </summary>
    public event EventHandler? ServiceInitFailed;

    protected virtual void OnServiceInitFailed(EventArgs e)
        => ServiceInitFailed?.Invoke(this, e);

    /// <summary>
    /// Event raised when client is connected to this server object.
    /// </summary>
    public EventHandler? ClientConnected;

    protected virtual void OnClientConnected(EventArgs e)
        => ClientConnected?.Invoke(this, e);

    /// <summary>
    /// Event raised when client is disconnected from this server object.
    /// </summary>
    public EventHandler? ClientDisconnected;

    protected virtual void OnClientDisconnected(EventArgs e)
        => ClientDisconnected?.Invoke(this, e);

    /// <summary>
    /// Event raised when an Arsenal Image Mounter Disk Device is created by with this instance.
    /// </summary>
    public event EventHandler? DiskDeviceCreated;

    protected virtual void OnDiskDeviceCreated(EventArgs e)
        => DiskDeviceCreated?.Invoke(this, e);

    /// <summary>
    /// Event raised when any of the DismountAndStopServiceThread methods are called, before
    /// disk device object is removed. Note that this event is not raised if device is directly
    /// removed by some other method.
    /// </summary>
    public event EventHandler? ServiceStopping;

    protected virtual void OnServiceStopping(EventArgs e)
        => ServiceStopping?.Invoke(this, e);

    /// <summary>
    /// Event raised when service thread exits.
    /// </summary>
    public event EventHandler? ServiceShutdown;

    protected virtual void OnServiceShutdown(EventArgs e)
    {
        if (this is not DevioTcpService)
        {
            ServiceShutdown?.Invoke(this, e);
            return;
        }

        foreach (EventHandler handler in ServiceShutdown?.GetInvocationList() ?? [])
        {
            try
            {
                handler(this, e);
            }
            catch (Exception ex)
            {
                Trace.WriteLine(ex);
            }
        }
    }

    /// <summary>
    /// Event raised when an unhandled exception occurs in service thread and thread is about to terminate,
    /// but before associated virtual disk device is forcefully removed, as specified by ForceRemoveDiskDeviceOnCrash
    /// property.
    /// </summary>
    public event ThreadExceptionEventHandler? ServiceUnhandledException;

    protected virtual void OnServiceUnhandledException(ThreadExceptionEventArgs e)
    {
        if (this is DevioTcpService)
        {
            foreach (ThreadExceptionEventHandler handler in ServiceUnhandledException?.GetInvocationList() ?? [])
            {
                try
                {
                    handler(this, e);
                }
                catch (Exception ex)
                {
                    Trace.WriteLine(ex);
                }
            }
        }
        else
        {
            ServiceUnhandledException?.Invoke(this, e);
        }

        if (RuntimeInformation.IsOSPlatform(OSPlatform.Windows)
            && HasDiskDevice
            && ForceRemoveDiskDeviceOnCrash
            && ScsiAdapter is not null)
        {
            RemoveDevice();
        }
    }

    /// <summary>
    /// Event raised to stop service thread. Service thread handle this event by preparing communication for
    /// disconnection.
    /// </summary>
    protected event EventHandler? StopServiceThread;

    protected virtual void OnStopServiceThread(EventArgs e)
        => StopServiceThread?.Invoke(this, e);

    /// <summary>
    /// When overridden in a derived class, runs service that acts as server end in Devio communication. It will
    /// first wait for a client to connect, then serve client I/O requests and when client finally requests service to
    /// terminate, this method returns to caller. To run service in a worker thread that automatically disposes this
    /// object after client disconnection, call StartServiceThread() instead.
    /// </summary>
    public abstract void RunService();

    /// <summary>
    /// When overridden in a derived class, immediately stop service thread. This method will be called internally when
    /// service base class methods for example detect that the device object no longer exists in the driver, or similar
    /// scenarios where the driver cannot be requested to request service thread to shut down.
    /// </summary>
    protected abstract void EmergencyStopServiceThread();

    /// <summary>
    /// Creates a worker thread where RunService() method is called. After that method exits, this instance is automatically
    /// disposed.
    /// </summary>
    public virtual bool StartServiceThread()
    {
        var startup = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        void ServiceReadyHandler(object? sender, EventArgs e) => startup.TrySetResult(true);
        void ServiceInitFailedHandler(object? sender, EventArgs e) => startup.TrySetResult(false);

        ServiceReady += ServiceReadyHandler;
        ServiceInitFailed += ServiceInitFailedHandler;
        try
        {
            ServiceThread = new Thread(() => ServiceThreadProcedure(startup));
            ServiceThread.Start();
            startup.Task.Wait(startupCancellation);
            return startup.Task.GetAwaiter().GetResult();
        }
        finally
        {
            ServiceReady -= ServiceReadyHandler;
            ServiceInitFailed -= ServiceInitFailedHandler;
        }
    }

    private void ServiceThreadProcedure(TaskCompletionSource<bool> startup)
    {
        try
        {
            RunService();
        }
        catch (Exception ex) when (!startup.Task.IsCompleted)
        {
            Exception = ex;
        }
        finally
        {
            startup.TrySetResult(false);
            Dispose();
        }
    }

    /// <summary>
    /// Waits for service thread created by StartServiceThread() to exit. If no service thread
    /// has been created or if it has already exit, this method returns immediately with a
    /// value of True.
    /// </summary>
    /// <param name="timeout">Timeout value, or Timeout.Infinite to wait infinitely.</param>
    /// <returns>Returns True if service thread has exit or no service thread has been
    /// created, or False if timeout occurred.</returns>
    public virtual bool WaitForExit(TimeSpan timeout)
    {
        if (ServiceThread is not null
            && ServiceThread.ManagedThreadId != Environment.CurrentManagedThreadId
            && ServiceThread.IsAlive)
        {
            Trace.WriteLine($"Waiting for service thread to terminate.");

            if (timeout == Timeout.InfiniteTimeSpan)
            {
                ServiceThread.Join();
                return true;
            }
            else
            {
                return ServiceThread.Join(timeout);
            }
        }
        else
        {
            return true;
        }
    }

    /// <summary>
    /// Waits for service thread created by StartServiceThread() to exit. If no service thread
    /// has been created or if it has already exit, this method returns immediately with a
    /// value of True.
    /// </summary>
    /// <param name="timeout">Timeout value, or Timeout.Infinite to wait infinitely.</param>
    /// <returns>Returns True if service thread has exit or no service thread has been
    /// created, or False if timeout occurred.</returns>
    public virtual async ValueTask<bool> WaitForExitAsync(TimeSpan timeout)
    {
        if (ServiceThread is not null
            && ServiceThread.ManagedThreadId != Environment.CurrentManagedThreadId
            && ServiceThread.IsAlive)
        {
            Trace.WriteLine($"Waiting for service thread to terminate.");

            if (timeout == Timeout.InfiniteTimeSpan)
            {
                await Task.Run(ServiceThread.Join).ConfigureAwait(false);
                return true;
            }
            else
            {
                return await Task.Run(() => ServiceThread.Join(timeout)).ConfigureAwait(false);
            }
        }
        else
        {
            return true;
        }
    }

    /// <summary>
    /// Combines a call to StartServiceThread() with a call to API to create a proxy type
    /// Arsenal Image Mounter Disk Device that uses the started service as storage backend.
    /// </summary>
    /// <param name="scsiAdapter"></param>
    /// <param name="flags">Flags to pass to API.CreateDevice() combined with fixed flag
    /// values specific to this instance. Example of such fixed flag values are flags specifying
    /// proxy operation and which proxy communication protocol to use, which therefore do not
    /// need to be specified in this parameter. A common value to pass however, is DeviceFlags.ReadOnly
    /// to create a read-only virtual disk device.</param>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual void StartServiceThreadAndMount(ScsiAdapter scsiAdapter, DeviceFlags flags)
        => Mount(scsiAdapter, flags, null, default);

    /// <summary>
    /// Starts this service and mounts on the calling thread. Cancellation interrupts managed
    /// waits, never an in-flight driver call. The attachment owner must undo any assigned
    /// device on failure. Use once per service instance, from a worker thread.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual void StartServiceThreadAndMount(ScsiAdapter scsiAdapter, DeviceFlags flags,
                                                  DeviceAttachment attachment, CancellationToken cancellationToken)
        => Mount(scsiAdapter, flags, attachment ?? throw new ArgumentNullException(nameof(attachment)), cancellationToken);

    private readonly object assignmentGate = new();
    private bool releaseStarted;

    private AdapterAssignments.Assignment? assignment;
    private Task? removal;

    internal void AcceptLegacyDevice(AdapterAssignments.Assignment device)
    {
        lock (assignmentGate)
        {
            if (releaseStarted)
            {
                throw new ObjectDisposedException(GetType().Name);
            }

            assignment = device;
            diskDeviceNumber = device.Reply.DeviceNumber;
        }
    }

    private void BeginRelease()
    {
        lock (assignmentGate)
        {
            releaseStarted = true;
        }
    }

    private CancellationToken startupCancellation;

    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    private void Mount(ScsiAdapter scsiAdapter, DeviceFlags flags,
                       DeviceAttachment? attachment, CancellationToken cancellationToken)
    {
#if NET7_0_OR_GREATER
        ArgumentNullException.ThrowIfNull(scsiAdapter);
        ScsiAdapter = scsiAdapter;
#else
        ScsiAdapter = scsiAdapter
            ?? throw new ArgumentNullException(nameof(scsiAdapter));
#endif

        cancellationToken.ThrowIfCancellationRequested();
        bool started;
        try
        {
            // Keep dispatch to service-specific implementations of StartServiceThread.
            startupCancellation = cancellationToken;
            started = StartServiceThread();
        }
        catch (OperationCanceledException)
        {
            OnStopServiceThread(EventArgs.Empty);
            throw;
        }
        finally
        {
            startupCancellation = default;
        }

        if (!started)
        {
            if (Exception is null)
            {
                throw new Exception("Service initialization failed");
            }
            else
            {
                throw new Exception("Service initialization failed", Exception);
            }
        }

        try
        {
            scsiAdapter.CreateDevice(DiskSize: DiskSize,
                                     BytesPerSector: SectorSize,
                                     ImageOffset: Offset,
                                     Flags: flags | AdditionalFlags | ProxyModeFlags,
                                     Filename: ProxyObjectName,
                                     NativePath: false,
                                     WriteOverlayFilename: WriteOverlayImageName,
                                     WriteOverlayNativePath: false,
                                     DeviceNumber: ref diskDeviceNumber,
                                     attachment: attachment,
                                     token: cancellationToken,
                                     accept: AcceptLegacyDevice);

            cancellationToken.ThrowIfCancellationRequested();

            OnDiskDeviceCreated(EventArgs.Empty);

            if (!string.IsNullOrWhiteSpace(WriteOverlayImageName))
            {
                // Register handler for diff device full etc failures
                AIMWrFltrDiffFullEvent = new(new SystemNotificationEvent(SystemNotificationEvent.AIMWrFltrDiffFullEvent), ownsHandle: true);
                
                AIMWrFltrDiffFullEvent.Signalled += AIMWrFltrDiffFullEventSignalled;

                // In case it already happened before event handler was registered
                AIMWrFltrDiffFullEventSignalled(null, EventArgs.Empty);
            }
        }
        catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
        {
            OnStopServiceThread(EventArgs.Empty);
            throw;
        }
        catch (Exception ex)
        {
            OnStopServiceThread(EventArgs.Empty);

            throw new Exception($"Error when starting service thread or mounting {ProxyObjectName}", ex);
        }
    }

    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    private void AIMWrFltrDiffFullEventSignalled(object? sender, EventArgs e)
    {
        try
        {
            using var device = OpenDiskDevice(0);

            if (device is null
                || API.GetWriteOverlayStatus(device.SafeFileHandle, out var writeFilterStatistics) != 0
                || !writeFilterStatistics.DelayWriteFailed)
            {
                return;
            }

            Trace.WriteLine($"Write filter failed for device {DiskDeviceNumber:X6}, further device writes will fail.");

            OnDiffDeviceFailed(EventArgs.Empty);
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"Failed to check write filter statistics for device {DiskDeviceNumber:X6}: {ex.JoinMessages()}");
        }
    }

    /// <summary>
    /// Event when write overlay is used and the diff file volume is full. In
    /// this case, further write requests to the mounted virtual disk will fail.
    /// </summary>
    public event EventHandler? DiffDeviceFailed;

    protected virtual void OnDiffDeviceFailed(EventArgs e)
        => DiffDeviceFailed?.Invoke(this, e);

    /// <summary>
    /// Dismounts an Arsenal Image Mounter Disk Device created by StartServiceThreadAndMount() and waits
    /// for service thread of this instance to exit.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual void DismountAndStopServiceThread()
    {
        RemoveDeviceAndStopServiceThread();

        WaitForExit(Timeout.InfiniteTimeSpan);
    }

    /// <summary>
    /// Dismounts an Arsenal Image Mounter Disk Device created by StartServiceThreadAndMount() and waits
    /// for service thread of this instance to exit.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual async ValueTask DismountAndStopServiceThreadAsync()
    {
        await RemoveDeviceAndStopServiceThreadAsync(CancellationToken.None).ConfigureAwait(false);

        await WaitForExitAsync(Timeout.InfiniteTimeSpan).ConfigureAwait(false);
    }

    /// <summary>
    /// Dismounts an Arsenal Image Mounter Disk Device created by StartServiceThreadAndMount() and waits
    /// for service thread of this instance to exit.
    /// </summary>
    /// <param name="timeout">Timeout value to wait for service thread exit, or Timeout.Infinite to wait infinitely.</param>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual bool DismountAndStopServiceThread(TimeSpan timeout)
    {
        RemoveDeviceAndStopServiceThread();

        var rc = WaitForExit(timeout);

        if (rc)
        {
            Trace.WriteLine($"Service for device {diskDeviceNumber:X6} shut down successfully.");
        }
        else
        {
            Trace.WriteLine($"Service for device {diskDeviceNumber:X6} shut down timed out.");
        }

        return rc;
    }

    /// <summary>
    /// Dismounts an Arsenal Image Mounter Disk Device created by StartServiceThreadAndMount(). If device
    /// was already removed, it calls EmergencyStopServiceThread() to notify service thread.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    protected void RemoveDeviceAndStopServiceThread()
        => RemoveDeviceAndStopServiceThreadAsync(default).GetAwaiter().GetResult();

    /// <summary>
    /// Dismounts an Arsenal Image Mounter Disk Device created by StartServiceThreadAndMount(). If device
    /// was already removed, it calls EmergencyStopServiceThread() to notify service thread.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    protected async Task RemoveDeviceAndStopServiceThreadAsync(CancellationToken cancellationToken)
    {
        BeginRelease();
        OnServiceStopping(EventArgs.Empty);
        if (assignment is null)
        {
            EmergencyStopServiceThread();
            return;
        }

        for (var attempt = 1; ; attempt++)
        {
            try
            {
                await RemoveAssignedAsync(false).ConfigureAwait(false);
                return;
            }
            catch (Win32Exception ex) when (attempt < 40 && ex.NativeErrorCode == NativeConstants.ERROR_ACCESS_DENIED)
            {
                await Task.Delay(100, cancellationToken).ConfigureAwait(false);
            }
        }
    }

    /// <summary>
    /// Additional flags that will be passed to API.CreateDevice() in StartServiceThreadAndMount()
    /// method. Default value of this property depends on derived class and which parameters are normally
    /// needed for driver to start communication with this service.
    /// </summary>
    /// <value>Default value of this property depends on derived class and which parameters are normally
    /// needed for driver to start communication with this service.</value>
    /// <returns>Default value of this property depends on derived class and which parameters are normally
    /// needed for driver to start communication with this service.</returns>
    public virtual DeviceFlags AdditionalFlags { get; set; }

    /// <summary>
    /// When overridden in a derived class, indicates additional flags that will be passed to
    /// API.CreateDevice() in StartServiceThreadAndMount() method. Value of this property depends
    /// on derived class and which parameters are normally needed for driver to start communication with this
    /// service.
    /// </summary>
    /// <value>Default value of this property depends on derived class and which parameters are normally
    /// needed for driver to start communication with this service.</value>
    /// <returns>Default value of this property depends on derived class and which parameters are normally
    /// needed for driver to start communication with this service.</returns>
    public abstract DeviceFlags ProxyModeFlags { get; }

    /// <summary>
    /// Object name that Arsenal Image Mounter can use to connect to this service.
    /// </summary>
    /// <value>Object name string.</value>
    /// <returns>Object name that Arsenal Image Mounter can use to connect to this service.</returns>
    public abstract string? ProxyObjectName { get; }

    /// <summary>
    /// Path to write overlay image to pass to driver when a virtual disk is created for this service.
    /// </summary>
    /// <value>Path to write overlay image to pass to driver.</value>
    /// <returns>Path to write overlay image to pass to driver.</returns>
    /// <remarks>
    /// This path is ignored unless <see cref="DeviceFlags.WriteOverlay"/> is also set, either in <see cref="AdditionalFlags"/>
    /// or in the flags for <see cref="StartServiceThreadAndMount(ScsiAdapter, DeviceFlags)"/>. The image itself needs to be
    /// opened read-only. Without the flag there is no overlay, and changes go to the image itself if it is open for writing.
    /// </remarks>
    public string? WriteOverlayImageName { get; set; }

    private uint diskDeviceNumber = uint.MaxValue;
    
    private WaitEventHandler? AIMWrFltrDiffFullEvent;

    /// <summary>
    /// After successful call to StartServiceThreadAndMount(), this property returns disk device
    /// number for created Arsenal Image Mounter Disk Device. This number can be used when calling API
    /// functions. If no Arsenal Image Mounter Disk Device has been created by this instance, an exception is
    /// thrown. Use HasDiskDevice property to find out if a disk device has been created.
    /// </summary>
    /// <value>Disk device
    /// number for created Arsenal Image Mounter Disk Device.</value>
    /// <returns>Disk device
    /// number for created Arsenal Image Mounter Disk Device.</returns>
    /// <remarks></remarks>
    public uint DiskDeviceNumber => diskDeviceNumber == uint.MaxValue
                ? throw new InvalidOperationException("No Arsenal Image Mounter Disk Device currently associated with this instance.")
                : diskDeviceNumber;

    /// <summary>
    /// Use HasDiskDevice property to find out if a disk device has been created in a call to
    /// StartServiceThreadAndMount() method. Use DiskDeviceNumber property to find out disk
    /// device number for created device.
    /// </summary>
    /// <value>Returns True if an Arsenal Image Mounter Disk Device has been created, False otherwise.</value>
    /// <returns>Returns True if an Arsenal Image Mounter Disk Device has been created, False otherwise.</returns>
    public virtual bool HasDiskDevice => diskDeviceNumber != uint.MaxValue;

    /// <summary>
    /// Opens a DiskDevice object for direct access to a mounted device provided by
    /// this service instance.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual DiskDevice? OpenDiskDevice(FileAccess access)
        => ScsiAdapter?.OpenDevice(DiskDeviceNumber, access);

    /// <summary>
    /// Opens a Stream object for direct access to a mounted device provided by
    /// this service instance.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual Stream? OpenDiskStream(FileAccess access)
        => OpenDiskDevice(access)?.GetRawDiskStream();

    /// <summary>
    /// Opens a Stream object for direct access to a disk volume.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual Stream? OpenVolumeStream(string volumeName, FileAccess access)
        => new DiskDevice(volumeName, access).GetRawDiskStream();

    /// <summary>
    /// Returns a PhysicalDrive or CdRom device name for a mounted device provided by
    /// this service instance.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual string? GetDiskDeviceName()
        => ScsiAdapter?.GetDeviceName(DiskDeviceNumber);

    /// <summary>
    /// Deletes the write overlay image file after use. Also sets this filter driver to
    /// silently ignore flush requests to improve performance when integrity of the write
    /// overlay image is not needed for future sessions.
    /// </summary>
    /// <returns>Returns 0 on success or Win32 error code on failure</returns>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public int SetWriteOverlayDeleteOnClose()
    {
        using var disk = OpenDiskDevice(FileAccess.ReadWrite)
            ?? throw new NotSupportedException("No disk device associated with this service object");

        return API.SetWriteOverlayDeleteOnClose(disk.SafeFileHandle);
    }

    /// <summary>
    /// Indicates whether Arsenal Image Mounter Disk Device created by this instance will be automatically
    /// forcefully removed if a crash occurs in service thread of this instance. Default is True.
    /// </summary>
    /// <value>Indicates whether Arsenal Image Mounter Disk Device created by this instance will be automatically
    /// forcefully removed if a crash occurs in service thread of this instance. Default is True.</value>
    /// <returns>Indicates whether Arsenal Image Mounter Disk Device created by this instance will be automatically
    /// forcefully removed if a crash occurs in service thread of this instance. Default is True.</returns>
    public virtual bool ForceRemoveDiskDeviceOnCrash { get; set; } = true;

    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual void RemoveDevice()
        => RemoveAssignedAsync(false).GetAwaiter().GetResult();

    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public virtual void RemoveDeviceSafe()
        => RemoveAssignedAsync(true).GetAwaiter().GetResult();

    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    private Task RemoveAssignedAsync(bool safe)
    {
        lock (assignmentGate)
        {
            if (removal is { IsCompleted: false })
            {
                return removal;
            }

            if (assignment is not { } target)
            {
                return Task.CompletedTask;
            }

            releaseStarted = true;
            return removal = Task.Run(() =>
            {
                RemoveAssignment(target, safe);
                lock (assignmentGate)
                {
                    if (ReferenceEquals(target, assignment))
                    {
                        assignment = null;
                        diskDeviceNumber = uint.MaxValue;
                    }
                }

                EmergencyStopServiceThread();
            });
        }
    }

    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    internal virtual void RemoveAssignment(AdapterAssignments.Assignment target, bool safe)
        => (ScsiAdapter ?? throw new InvalidOperationException()).RemoveAssigned(target, safe);

    #region IDisposable Support
    public bool IsDisposed { get; private set; } // To detect redundant calls

    // IDisposable
    internal virtual ValueTask DrainAsync() => default;

    private readonly TaskCompletionSource<bool> disposed = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private int disposingStarted;
    private readonly AsyncLocal<bool> inDisposal = new();

    protected virtual void Dispose(bool disposing)
    {
        if (disposing)
        {
            DisposeOnceAsync(false).GetAwaiter().GetResult();
        }
    }

    private async Task DisposeOnceAsync(bool asynchronous)
    {
        BeginRelease();
        if (Interlocked.Exchange(ref disposingStarted, 1) != 0)
        {
            if (!inDisposal.Value && ServiceThread != Thread.CurrentThread)
            {
                await disposed.Task.ConfigureAwait(false);
            }

            return;
        }

        inDisposal.Value = true;
        try
        {
            AIMWrFltrDiffFullEvent?.Dispose();
            try
            {
                if (RuntimeInformation.IsOSPlatform(OSPlatform.Windows) && HasDiskDevice)
                {
                    if (asynchronous)
                    {
                        await DismountAndStopServiceThreadAsync().ConfigureAwait(false);
                    }
                    else
                    {
                        DismountAndStopServiceThread();
                    }
                }
                else
                {
                    OnStopServiceThread(EventArgs.Empty);
                }
            }
            catch (Exception ex)
            {
                Trace.WriteLine(ex);
            }

            await DrainAsync().ConfigureAwait(false);
            if (OwnsProvider && DevioProvider is not null)
            {
                if (asynchronous)
                {
                    await DevioProvider.DisposeAsync().ConfigureAwait(false);
                }
                else
                {
                    DevioProvider.Dispose();
                }
            }
        }
        finally
        {
            DevioProvider = null!;
            IsDisposed = true;
            disposed.TrySetResult(true);
            GC.SuppressFinalize(this);
        }
    }

    public virtual ValueTask DisposeAsync() => new(DisposeOnceAsync(true));

    // TODO: override Finalize() only if Dispose(ByVal disposing As Boolean) above has code to free unmanaged resources.
    ~DevioServiceBase()
    {
        // Do not change this code.  Put cleanup code in Dispose(ByVal disposing As Boolean) above.
        Dispose(false);
    }

    /// <summary>
    /// Releases all resources used by this instance.
    /// </summary>
    public void Dispose()
    {
        // Do not change this code.  Put cleanup code in Dispose(ByVal disposing As Boolean) above.
        Dispose(true);
        GC.SuppressFinalize(this);
    }
    #endregion

}