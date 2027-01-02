//  DevioDrvService.cs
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
using Arsenal.ImageMounter.Extensions;
using Arsenal.ImageMounter.IO.Native;
using LTRData.Extensions.Async;
using LTRData.Extensions.Buffers;
using LTRData.Extensions.Formatting;
using Microsoft.Win32.SafeHandles;
using System;
using System.Buffers;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Security.AccessControl;
using System.Threading;
using System.Threading.Tasks;
using static Arsenal.ImageMounter.Devio.IMDPROXY_CONSTANTS;

#pragma warning disable IDE0079 // Remove unnecessary suppression
// #pragma warning disable IDE0057 // Use range operator
#pragma warning disable CS9191 // The 'ref' modifier for an argument corresponding to 'in' parameter is equivalent to 'in'. Consider using 'in' instead.

namespace Arsenal.ImageMounter.Devio.Server.Services;

/// <summary>
/// Class that implements server end of Devio Driver based communication
/// protocol. It uses an object implementing <see>IDevioProvider</see> interface as
/// storage backend for I/O requests received from client.
/// </summary>
/// <remarks>
/// Creates a new service instance with enough data to later run a service that acts as server end in Devio
/// Driver based communication.
/// </remarks>
/// <param name="objectName">Object name of Devio Driver communication object created by this instance.</param>
/// <param name="devioProvider">IDevioProvider object to that serves as storage backend for this service.</param>
/// <param name="ownsProvider">Indicates whether DevioProvider object will be automatically closed when this
/// instance is disposed.</param>
/// <param name="initialBufferSize">Initial buffer size to use for I/O communication between driver and this service.
/// This will be automatically increased later if needed.</param>
[SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
public partial class DevioDrvService(string objectName, IDevioProvider devioProvider, bool ownsProvider, long initialBufferSize) : DevioServiceBase(devioProvider, ownsProvider)
{
    /// <summary>
    /// Object name of Devio Driver communication object created by this instance.
    /// </summary>
    public string ObjectName { get; } = objectName;

    /// <summary>
    /// Size of the initial memory blocks that is shared between driver and this service.
    /// This will automatically be increased when needed.
    /// </summary>
    private readonly long initialBufferSize = initialBufferSize;

    /// <summary>
    /// Initial buffer size that will be automatically selected on this platform when
    /// an instance is created by a constructor without a InitialBufferSize argument.
    /// 
    /// Buffer sizes will be automatically increased when needed.
    /// </summary>
    public const long DefaultInitialBufferSize = (64 << 10) + IMDPROXY_HEADER_SIZE;

    /// <summary>
    /// Limit for number of simultaneously dispatched I/O requests. Higher number consumes
    /// more memory, but could I/O response performance. Default value is 3/4 of number of
    /// CPU cores.
    /// </summary>
    public int ParallelIoLimit { get; set; } = Environment.ProcessorCount * 3 / 4;

    private int isConnected;

    private static Guid GetNextRandomValue() => NativeCalls.GenRandomGuid();

    private readonly CancellationTokenSource cancellation = new();

    /// <summary>
    /// Creates a new service instance with enough data to later run a service that acts as server end in Devio
    /// Driver based communication. A default buffer size will be used.
    /// </summary>
    /// <param name="objectName">Object name of Devio Driver communication object created by this instance.</param>
    /// <param name="devioProvider">IDevioProvider object to that serves as storage backend for this service.</param>
    /// <param name="ownsProvider">Indicates whether DevioProvider object will be automatically closed when this
    /// instance is disposed.</param>
    public DevioDrvService(string objectName, IDevioProvider devioProvider, bool ownsProvider)
        : this(objectName, devioProvider, ownsProvider, DefaultInitialBufferSize)
    {
    }

    /// <summary>
    /// Creates a new service instance with enough data to later run a service that acts as server end in Devio
    /// Driver based communication. A default buffer size and a random object name will be used.
    /// </summary>
    /// <param name="devioProvider">IDevioProvider object to that serves as storage backend for this service.</param>
    /// <param name="ownsProvider">Indicates whether DevioProvider object will be automatically closed when this
    /// instance is disposed.</param>
    public DevioDrvService(IDevioProvider devioProvider, bool ownsProvider)
        : this(devioProvider, ownsProvider, DefaultInitialBufferSize)
    {
    }

    /// <summary>
    /// Creates a new service instance with enough data to later run a service that acts as server end in Devio
    /// Driver based communication. A random object name will be used.
    /// </summary>
    /// <param name="devioProvider">IDevioProvider object to that serves as storage backend for this service.</param>
    /// <param name="ownsProvider">Indicates whether DevioProvider object will be automatically closed when this
    /// instance is disposed.</param>
    /// <param name="initialBufferSize">Initial buffer size to use for I/O communication between driver and this service.
    /// This will be automatically increased later if needed.</param>
    public DevioDrvService(IDevioProvider devioProvider, bool ownsProvider, long initialBufferSize)
        : this(GetNextRandomValue().ToString(), devioProvider, ownsProvider, initialBufferSize)
    {
    }

    internal static partial class DevioDrvServiceInterop
    {
        public static readonly int SizeOfNativeOverlapped = Unsafe.SizeOf<NativeOverlapped>();

#if NET7_0_OR_GREATER
        [LibraryImport("kernel32", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static partial bool DeviceIoControl(SafeFileHandle hDevice,
                                                   uint dwIoControlCode,
                                                   in nint lpBufferId,
                                                   int nBufferIdSize,
                                                   nint lpDataBuffer,
                                                   int nDataBufferSize,
                                                   nint lpBytesReturned,
                                                   nint lpOverlapped);

        [LibraryImport("kernel32", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static partial bool GetOverlappedResult(SafeFileHandle hDevice,
                                                       nint lpOverlapped,
                                                       out uint lpNumberOfBytesTransferred,
                                                       [MarshalAs(UnmanagedType.Bool)] bool bWait);


        [LibraryImport("kernel32", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static partial bool CancelIo(SafeFileHandle device);
#else
        [DllImport("kernel32", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool DeviceIoControl(SafeFileHandle hDevice,
                                                  uint dwIoControlCode,
                                                  in nint lpBufferId,
                                                  int nBufferIdSize,
                                                  nint lpDataBuffer,
                                                  int nDataBufferSize,
                                                  nint lpBytesReturned,
                                                  nint lpOverlapped);

        [DllImport("kernel32", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool GetOverlappedResult(SafeFileHandle hDevice,
                                                      nint lpOverlapped,
                                                      out uint lpNumberOfBytesTransferred,
                                                      [MarshalAs(UnmanagedType.Bool)] bool bWait);

        [DllImport("kernel32", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool CancelIo(SafeFileHandle device);
#endif
    }

    private readonly object exchangeGate = new();
    private readonly AsyncLocal<bool> inExchange = new();
    private bool stopping;
    private bool started;

    internal bool QueueExchange(Func<CancellationToken, Task> run, bool first = false)
    {
        lock (exchangeGate)
        {
            if (stopping || (first ? started : ioExchangeBufferCounter >= ParallelIoLimit))
            {
                return false;
            }

            started = true;
            closedEvent.Reset();
            ioExchangeBufferCounter++;
        }

        try
        {
            _ = Task.Run(async () =>
            {
                inExchange.Value = true;
                try
                {
                    await run(cancellation.Token).ConfigureAwait(false);
                }
                catch (Exception ex)
                {
                    Trace.WriteLine(ex);
                    EmergencyStopServiceThread();
                }
                finally
                {
                    inExchange.Value = false;
                    ReleaseExchange();
                }
            });
            return true;
        }
        catch
        {
            EmergencyStopServiceThread();
            ReleaseExchange();
            throw;
        }
    }

    private void ReleaseExchange()
    {
        lock (exchangeGate)
        {
            if (--ioExchangeBufferCounter != 0 || !stopping)
            {
                return;
            }

            closedEvent.Set();
        }

        if (Interlocked.Exchange(ref isConnected, 0) != 0)
        {
            try
            {
                OnClientDisconnected(EventArgs.Empty);
            }
            catch (Exception ex)
            {
                Trace.WriteLine(ex);
            }
        }
    }

    private int Submit(uint code, nint id, int size, nint overlapped, EventWaitHandle completion)
    {
        lock (exchangeGate)
        {
            if (stopping)
            {
                throw new OperationCanceledException();
            }

            completion.Reset();
            unsafe
            {
                *(NativeOverlapped*)overlapped = new NativeOverlapped
                {
                    EventHandle = completion.SafeWaitHandle.DangerousGetHandle()
                };
            }

            return DevioDrvServiceInterop.DeviceIoControl(device!, code, id, IntPtr.Size,
                                                         size == 0 ? 0 : id, size, 0, overlapped)
                ? NativeConstants.NO_ERROR : Marshal.GetLastWin32Error();
        }
    }

    private async Task RunExchangeAsync(CancellationToken cancellationToken, TaskCompletionSource<bool>? startup = null)
    {
        const uint IOCTL_DEVIODRV_LOCK_MEMORY = unchecked((uint)(((0x8372) << 16) | (((0x0001) | (0x0002)) << 14) | ((0x8D1) << 2) | (2)));
        const uint IOCTL_DEVIODRV_EXCHANGE_IO = unchecked((uint)(((0x8372) << 16) | (((0x0001) | (0x0002)) << 14) | ((0x8D0) << 2) | (2)));

        var bufferSize = initialBufferSize;
        var sendInfo = startup is not null;
        using var memoryEvent = new ManualResetEvent(false);
        using var requestEvent = new ManualResetEvent(false);
        using var memory = new HGlobalBuffer(DevioDrvServiceInterop.SizeOfNativeOverlapped);
        using var request = new HGlobalBuffer(DevioDrvServiceInterop.SizeOfNativeOverlapped);

        while (true)
        {
            cancellationToken.ThrowIfCancellationRequested();
            using var mapping = MemoryMappedFile.CreateNew(null, bufferSize, MemoryMappedFileAccess.ReadWrite,
                                                          MemoryMappedFileOptions.None, HandleInheritability.None);
            using var view = mapping.CreateViewAccessor();
            using var manager = view.SafeMemoryMappedViewHandle.GetMemoryManager(ownsBuffer: false);
            var mapMemory = manager.Memory;
            var id = view.SafeMemoryMappedViewHandle.DangerousGetHandle();
            var status = Submit(IOCTL_DEVIODRV_LOCK_MEMORY, id, mapMemory.Length, memory.DangerousGetHandle(), memoryEvent);
            if (status != NativeConstants.ERROR_IO_PENDING)
            {
                throw new IOException("Driver did not retain the memory lock.", new Win32Exception(status));
            }

            var pending = false;
            try
            {
                if (sendInfo)
                {
                    view.SafeMemoryMappedViewHandle.Write(0, IMDPROXY_REQ.IMDPROXY_REQ_INFO);
                    SendInfo(mapMemory.Span);
                    sendInfo = false;
                }
                else
                {
                    view.SafeMemoryMappedViewHandle.Write(0, IMDPROXY_REQ.IMDPROXY_REQ_NULL);
                }

                while (true)
                {
                    var err = Submit(IOCTL_DEVIODRV_EXCHANGE_IO, id, 0, request.DangerousGetHandle(), requestEvent);
                    pending = err == NativeConstants.ERROR_IO_PENDING;
                    if (pending || err == NativeConstants.NO_ERROR)
                    {
                        startup?.TrySetResult(true);
                    }

                    if (pending)
                    {
                        await requestEvent.WaitAsync(Timeout.InfiniteTimeSpan).ConfigureAwait(false);
                        pending = false;
                        cancellationToken.ThrowIfCancellationRequested();
                        if (!DevioDrvServiceInterop.GetOverlappedResult(device!, request.DangerousGetHandle(), out _, false))
                        {
                            err = Marshal.GetLastWin32Error();
                        }
                        else
                        {
                            err = NativeConstants.NO_ERROR;
                        }
                    }

                    if (err == NativeConstants.ERROR_INSUFFICIENT_BUFFER)
                    {
                        bufferSize = checked(bufferSize * 2);
                        break;
                    }

                    if (err != NativeConstants.NO_ERROR)
                    {
                        throw new IOException("I/O exchange failed.", new Win32Exception(err));
                    }

                    cancellationToken.ThrowIfCancellationRequested();
                    if (Interlocked.Exchange(ref isConnected, 1) == 0)
                    {
                        OnClientConnected(EventArgs.Empty);
                    }

                    if (Interlocked.Increment(ref concurrentRequestsCounter) >= Volatile.Read(ref ioExchangeBufferCounter)
                        && DevioProvider.SupportsParallel && !DevioProvider.ForceSingleThread)
                    {
                        QueueExchange(token => RunExchangeAsync(token));
                    }

                    try
                    {
                        var requestCode = MemoryMarshal.Read<IMDPROXY_REQ>(mapMemory.Span[headerOffset..]);

                        switch (requestCode)
                        {
                            case IMDPROXY_REQ.IMDPROXY_REQ_INFO:
                                SendInfo(mapMemory.Span);
                                break;

                            case IMDPROXY_REQ.IMDPROXY_REQ_READ:
                                await ReadDataAsync(mapMemory, cancellationToken).ConfigureAwait(false);
                                break;

                            case IMDPROXY_REQ.IMDPROXY_REQ_WRITE:
                                await WriteDataAsync(mapMemory, cancellationToken).ConfigureAwait(false);
                                break;

                            case IMDPROXY_REQ.IMDPROXY_REQ_CLOSE:
                                EmergencyStopServiceThread();
                                return;

                            case IMDPROXY_REQ.IMDPROXY_REQ_SHARED:
                                SharedKeys(mapMemory.Span);
                                break;

                            default:
                                Trace.WriteLine($"Unsupported request code: {requestCode}");
                                err = NativeConstants.ERROR_INVALID_FUNCTION;
                                MemoryMarshal.Write(mapMemory.Span[headerOffset..], ref err);
                                break;
                        }
                    }
                    finally
                    {
                        Interlocked.Decrement(ref concurrentRequestsCounter);
                    }
                }
            }
            catch
            {
                // IRP_MJ_CLEANUP disconnects the server and completes both outstanding IRPs.
                EmergencyStopServiceThread();
                throw;
            }
            finally
            {
                if (pending)
                {
                    requestEvent.WaitOne();
                }

                await memoryEvent.WaitAsync(Timeout.InfiniteTimeSpan).ConfigureAwait(false);
            }
        }
    }

    private static readonly int headerOffset = IMDPROXY_DEVIODRV_BUFFER_HEADER.SizeOf;

    private SafeFileHandle? device = null;

    private readonly ManualResetEvent closedEvent = new(initialState: true);

    /// <summary>
    /// Optional host notification with the endpoint name and immutable provider evidence,
    /// before the endpoint becomes visible. No ownership passes to the observer.
    /// </summary>
    public static event Action<string, ProviderStorage>? StorageObserved;

    /// <summary>
    /// Runs service that acts as server end in Devio Driver based communication. It will first wait for
    /// a client to connect, then serve client I/O requests and when client finally requests service to terminate, this
    /// method returns to caller. To run service in a worker thread that automatically disposes this object after client
    /// disconnection, call StartServiceThread() instead.
    /// </summary>
    public override bool StartServiceThread()
    {
        try
        {
            StorageObserved?.Invoke(ObjectName, ProviderStorage.FromProvider(DevioProvider));
        }
        catch (Exception ex)
        {
            Trace.WriteLine(ex);
        }

        Trace.WriteLine($"Creating Devio Driver communication object '{ObjectName}'.");

        try
        {
            var startup = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
            if (!QueueExchange(async token =>
            {
                try
                {
                    lock (exchangeGate)
                    {
                        if (stopping)
                        {
                            throw new OperationCanceledException();
                        }

                        device = NativeFileIO.CreateFile(ProxyObjectName,
                                                         FileSystemRights.FullControl,
                                                         FileShare.ReadWrite,
                                                         SecurityAttributes: 0,
                                                         NativeConstants.CREATE_NEW,
                                                         FileOptions.Asynchronous,
                                                         TemplateFile: 0);
                    }

                    await RunExchangeAsync(token, startup).ConfigureAwait(false);
                }
                catch (Exception ex)
                {
                    startup.TrySetException(ex);
                    throw;
                }
            }, first: true))
            {
                throw new InvalidOperationException("Service already started or stopped.");
            }

            startup.Task.GetAwaiter().GetResult();

            lock (exchangeGate)
            {
                if (stopping)
                {
                    throw new OperationCanceledException();
                }
            }

            OnServiceReady(EventArgs.Empty);

            return true;
        }
        catch (Exception ex)
        {
            EmergencyStopServiceThread();

            if (ex is Win32Exception win32Exception
                && win32Exception.NativeErrorCode == NativeConstants.ERROR_ALREADY_EXISTS)
            {
                Exception = new InvalidOperationException($"Service name '{ObjectName}' already in use or not accessible.", ex);
            }
            else
            {
                Exception = ex;
            }

            var message = $"Service thread initialization failed: {Exception}.";
            Trace.WriteLine(message);
            OnServiceInitFailed(EventArgs.Empty);

            return false;
        }
    }

    public override bool WaitForExit(TimeSpan timeout)
        => closedEvent.WaitOne(inExchange.Value ? TimeSpan.Zero : timeout);

    public override ValueTask<bool> WaitForExitAsync(TimeSpan timeout)
        => closedEvent.WaitAsync(inExchange.Value ? TimeSpan.Zero : timeout);

    protected override void Dispose(bool disposing)
    {
        if (disposing && inExchange.Value)
        {
            QueueDisposal();
            return;
        }

        base.Dispose(disposing);
    }

    public override ValueTask DisposeAsync()
    {
        if (!inExchange.Value)
        {
            return base.DisposeAsync();
        }

        QueueDisposal();
        return default;
    }

    // A provider or event handler cannot join its own request. Other callers
    // still join the single disposal task and observe the full drain.
    private int disposalQueued;

    private void QueueDisposal()
    {
        if (Interlocked.Exchange(ref disposalQueued, 1) == 0)
        {
            _ = Task.Run(DisposeAfterExchangeAsync);
        }
    }

    protected override void OnStopServiceThread(EventArgs e)
    {
        EmergencyStopServiceThread();
        base.OnStopServiceThread(e);
    }

    private async Task DisposeAfterExchangeAsync()
    {
        try
        {
            inExchange.Value = false;
            await base.DisposeAsync().ConfigureAwait(false);
        }
        catch (Exception ex)
        {
            Trace.WriteLine(ex);
        }
    }

    internal override async ValueTask DrainAsync()
    {
        EmergencyStopServiceThread();
        await closedEvent.WaitAsync(Timeout.InfiniteTimeSpan).ConfigureAwait(false);
    }

    public override void RunService()
        => throw new NotImplementedException();

    private int ioExchangeBufferCounter;

    private int concurrentRequestsCounter;

    private void SendInfo(Span<byte> mapView)
    {
        var info = new IMDPROXY_INFO_RESP
        {
            file_size = (ulong)DevioProvider.Length,
            req_alignment = DevioProvider.SectorSize,
            flags = (DevioProvider.CanWrite ? 0 : IMDPROXY_FLAGS.IMDPROXY_FLAG_RO)
                | (DevioProvider.SupportsShared ? IMDPROXY_FLAGS.IMDPROXY_FLAG_SUPPORTS_SHARED : 0)
                | (Persistent ? IMDPROXY_FLAGS.IMDPROXY_FLAG_KEEP_OPEN : 0)
        };

        MemoryMarshal.Write(mapView[headerOffset..], ref info);
    }

    private int readData_largest_request = default;

    private async ValueTask ReadDataAsync(Memory<byte> mapView, CancellationToken cancellationToken)
    {
        ref readonly var request = ref mapView.Span[headerOffset..].CastRef<IMDPROXY_READ_REQ>();

        var offset = (long)request.offset;
        var readLength = (int)request.length;

        if (readLength > readData_largest_request)
        {
            readData_largest_request = readLength;
            Trace.WriteLine($"Largest requested read size is now: {readData_largest_request} bytes");
        }

        try
        {
            var maxTransferSize = mapView.Length - IMDPROXY_HEADER_SIZE;

            if (readLength > maxTransferSize)
            {
#if DEBUG
                Trace.WriteLine($"Requested read length {readLength}, lowered to {maxTransferSize} bytes.");
#endif

                readLength = maxTransferSize;
            }

            var length = await DevioProvider.ReadAsync(mapView.Slice(IMDPROXY_HEADER_SIZE, readLength), offset, cancellationToken).ConfigureAwait(false);

            ref var response = ref mapView.Span[headerOffset..].CastRef<IMDPROXY_READ_RESP>();

            response.length = (ulong)length;
            response.errorno = 0UL;
        }
        catch (Exception ex)
        {
            Trace.WriteLine(ex.ToString());
            Trace.WriteLine($"Read request at 0x{offset:X8} for {readLength} bytes.");

            ref var response = ref mapView.Span[headerOffset..].CastRef<IMDPROXY_READ_RESP>();

            response.errorno = 1UL;
            response.length = 0UL;
        }
    }

    private int writeData_largest_request = default;

    private async ValueTask WriteDataAsync(Memory<byte> mapView, CancellationToken cancellationToken)
    {
        ref readonly var request = ref mapView.Span[headerOffset..].CastRef<IMDPROXY_WRITE_REQ>();

        var offset = (long)request.offset;
        var writeLength = (int)request.length;
        if (writeLength > writeData_largest_request)
        {
            writeData_largest_request = writeLength;
            Trace.WriteLine($"Largest requested write size is now: {writeData_largest_request} bytes");
        }

        try
        {
            var maxTransferSize = mapView.Length - IMDPROXY_HEADER_SIZE;

            if (writeLength > maxTransferSize)
            {
                throw new Exception($"Requested write length {writeLength}. Buffer size is {maxTransferSize} bytes.");
            }

            var writtenLength = await DevioProvider.WriteAsync(mapView.Slice(IMDPROXY_HEADER_SIZE, writeLength), offset, cancellationToken).ConfigureAwait(false);

            ref var response = ref mapView.Span[headerOffset..].CastRef<IMDPROXY_WRITE_RESP>();

            if (writtenLength < 0)
            {
                Trace.WriteLine($"Write request at 0x{offset:X8} for {writeLength} bytes, returned {writtenLength}.");

                response.errorno = 1UL;
                response.length = 0UL;
            }
            else
            {
                response.length = (ulong)writtenLength;
                response.errorno = 0UL;
            }
        }
        catch (Exception ex)
        {
            Trace.WriteLine(ex.ToString());
            Trace.WriteLine($"Write request at 0x{offset:X8} for {writeLength} bytes.");

            ref var response = ref mapView.Span[headerOffset..].CastRef<IMDPROXY_WRITE_RESP>();

            response.errorno = 1UL;
            response.length = 0UL;
        }
    }

    private void SharedKeys(Span<byte> mapView)
    {
        ref readonly var request = ref mapView[headerOffset..].CastRef<IMDPROXY_SHARED_REQ>();

        ref var response = ref mapView[headerOffset..].CastRef<IMDPROXY_SHARED_RESP>();

        try
        {
            DevioProvider.SharedKeys(request, out response, out var keys);

            if (keys is null)
            {
                response.length = 0UL;
            }
            else
            {
                response.length = (ulong)(keys.Length * sizeof(ulong));
                MemoryMarshal.AsBytes(keys.AsSpan()).CopyTo(mapView[IMDPROXY_HEADER_SIZE..]);
            }
        }
        catch (Exception ex)
        {
            Trace.WriteLine(ex.ToString());
            response.errorno = IMDPROXY_SHARED_RESP_CODE.IOError;
            response.length = 0UL;
        }
    }

    public override string ProxyObjectName
        => $@"\\?\DevIoDrv\{ObjectName}";

    public override DeviceFlags ProxyModeFlags
        => DeviceFlags.FileTypeParallel
        | (DevioProvider.CanWrite ? DeviceFlags.None : DeviceFlags.ReadOnly);

    protected override void EmergencyStopServiceThread()
    {
        lock (exchangeGate)
        {
            if (stopping)
            {
                return;
            }

            stopping = true;
            ioExchangeBufferCounter++;
        }

        device?.Dispose();
        _ = Task.Run(() =>
        {
            inExchange.Value = true;
            try
            {
                cancellation.Cancel();
            }
            catch (Exception ex)
            {
                Trace.WriteLine(ex);
            }
            finally
            {
                inExchange.Value = false;
                ReleaseExchange();
            }
        });
    }
}
