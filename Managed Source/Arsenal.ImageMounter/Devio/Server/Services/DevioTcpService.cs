//  DevioTcpService.vb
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
using DiscUtils.Streams;
using System;
using System.Buffers;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Threading;
using System.Threading.Tasks;

namespace Arsenal.ImageMounter.Devio.Server.Services;

/// <summary>
/// Class that implements server end of Devio TCP/IP based communication protocol.
/// It uses an object implementing <see>IDevioProvider</see> interface as storage backend
/// for I/O requests received from client.
/// </summary>
public class DevioTcpService : DevioServiceBase
{
    /// <summary>
    /// Server endpoint where this service listens for client connection.
    /// </summary>
    public IPEndPoint ListenEndPoint { get; }

    private readonly object socketGate = new();
    private TcpListener? accepting;
    private Socket? active;
    private volatile bool stopping;
    private Thread? worker;
    private TaskCompletionSource<bool>? completion;
    private bool disposalQueued;
    private bool starting;

    public override bool StartServiceThread()
    {
        lock (socketGate)
        {
            if (starting || stopping || completion is not null)
            {
                return false;
            }

            starting = true;
        }

        return base.StartServiceThread() && !stopping;
    }

    private string? clientName;

    public override string? ClientName => clientName;

    /// <summary>
    /// Creates a new service instance with enough data to later run a service that acts as server end in Devio
    /// TCP/IP based communication.
    /// </summary>
    /// <param name="listenAddress">IP address where service should listen for client connection.</param>
    /// <param name="listenPort">IP port where service should listen for client connection.</param>
    /// <param name="devioProvider">IDevioProvider object to that serves as storage backend for this service.</param>
    /// <param name="ownsProvider">Indicates whether DevioProvider object will be automatically closed when this
    /// instance is disposed.</param>
    public DevioTcpService(IPAddress listenAddress, int listenPort, IDevioProvider devioProvider, bool ownsProvider)
        : base(devioProvider, ownsProvider)
    {
        ListenEndPoint = new(listenAddress, listenPort);
    }

    /// <summary>
    /// Creates a new service instance with enough data to later run a service that acts as server end in Devio
    /// TCP/IP based communication.
    /// </summary>
    /// <param name="listenPort">IP port where service should listen for client connection. Instance will listen on all
    /// interfaces where this port is available.</param>
    /// <param name="devioProvider">IDevioProvider object to that serves as storage backend for this service.</param>
    /// <param name="ownsProvider">Indicates whether DevioProvider object will be automatically closed when this
    /// instance is disposed.</param>
    public DevioTcpService(int listenPort, IDevioProvider devioProvider, bool ownsProvider)
        : base(devioProvider, ownsProvider)
    {
        ListenEndPoint = new(IPAddress.Any, listenPort);
    }

    /// <summary>
    /// Runs service that acts as server end in Devio TCP/IP based communication. It will first wait for
    /// a client to connect, then serve client I/O requests and when client finally requests service to terminate, this
    /// method returns to caller. To run service in a worker thread that automatically disposes this object after client
    /// disconnection, call StartServiceThread() instead.
    /// </summary>
    public override void RunService()
    {
        lock (socketGate)
        {
            if (stopping)
            {
                return;
            }

            if (completion is not null || starting && Thread.CurrentThread != ServiceThread)
            {
                throw new InvalidOperationException("TCP service already running.");
            }

            worker = Thread.CurrentThread;
            completion = new(TaskCreationOptions.RunContinuationsAsynchronously);
        }

        try
        {
            Serve();
        }
        finally
        {
            lock (socketGate)
            {
                stopping = true;
                worker = null;
                completion.TrySetResult(true);
            }
        }
    }

    private void Serve()
    {
        byte[]? managedBuffer = null;
        TcpListener? listener = null;

        try
        {
            Trace.WriteLine($"Setting up listener at {ListenEndPoint}");

            listener = new TcpListener(ListenEndPoint);

            try
            {
                listener.ExclusiveAddressUse = false;
                listener.Start();
            }
            catch (Exception ex)
            {
                listener.Stop();
                Trace.WriteLine($"Listen failed: {ex}");
                Exception = new Exception("Listen failed on tcp port", ex);
                OnServiceInitFailed(EventArgs.Empty);
                return;
            }

            bool cancelled;
            lock (socketGate)
            {
                cancelled = stopping;
                if (!cancelled)
                {
                    ListenEndPoint.Port = ((IPEndPoint)listener.LocalEndpoint).Port;
                    accepting = listener;
                }
            }

            if (cancelled)
            {
                listener.Stop();
                return;
            }

            if (stopping)
            {
                return;
            }

            OnServiceReady(EventArgs.Empty);

            do
            {
                if (stopping)
                {
                    return;
                }

                using var tcpSocket = listener.AcceptSocket();
                tcpSocket.NoDelay = true;
                var remoteEndPoint = tcpSocket.RemoteEndPoint;

                clientName = remoteEndPoint?.ToString();

                Trace.WriteLine($"Connection from {clientName}");

                using var tcpStream = new NetworkStream(tcpSocket, ownsSocket: true);
                using var outBuffer = new MemoryStream();
                lock (socketGate)
                {
                    if (stopping)
                    {
                        return;
                    }

                    active = tcpSocket;
                    if (!Persistent)
                    {
                        accepting = null;
                    }
                }

                if (!Persistent)
                {
                    listener.Stop();
                }

                // Stop either precedes publication or drains this callback pair with the worker.
                lock (socketGate)
                {
                    if (stopping)
                    {
                        return;
                    }
                }

                try
                {
                    OnClientConnected(EventArgs.Empty);

                    for (bool closing = false; !closing; )
                    {
                        IMDPROXY_REQ requestCode;

                        try
                        {
                            requestCode = tcpStream.Read<IMDPROXY_REQ>();
                        }
                        catch (SocketException ex)
                        when (ex.ErrorCode is NativeConstants.WSAECONNRESET or NativeConstants.ECONNRESET)
                        {
                            Trace.WriteLine("Connection reset by client.");
                            break;
                        }
                        catch (EndOfStreamException)
                        {
                            Trace.WriteLine("Connection closed.");
                            break;
                        }

                        // Trace.WriteLine("Got client request: " & RequestCode.ToString())

                        switch (requestCode)
                        {
                            case IMDPROXY_REQ.IMDPROXY_REQ_INFO:
                                SendInfo(tcpStream);
                                break;

                            case IMDPROXY_REQ.IMDPROXY_REQ_READ:
                                ReadData(tcpStream, outBuffer, ref managedBuffer);
                                break;

                            case IMDPROXY_REQ.IMDPROXY_REQ_WRITE:
                                WriteData(tcpStream, ref managedBuffer);
                                break;

                            case IMDPROXY_REQ.IMDPROXY_REQ_CLOSE:
                                Trace.WriteLine("Closing connection.");
                                closing = true;
                                break;

                            default:
                                Trace.WriteLine($"Unsupported request code: {requestCode}");
                                return;
                        }
                    }
                }
                finally
                {
                    lock (socketGate)
                    {
                        if (ReferenceEquals(active, tcpSocket))
                        {
                            active = null;
                        }
                    }

                    OnClientDisconnected(EventArgs.Empty);
                }
            }
            while (Persistent && !stopping);
        }
        catch (Exception ex) when (stopping && ex is SocketException or ObjectDisposedException or IOException or InvalidOperationException)
        {
            Trace.WriteLine("TCP service stopped.");
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"Unhandled exception in service thread: {ex}");
            try
            {
                OnServiceUnhandledException(new ThreadExceptionEventArgs(ex));
            }
            catch (Exception notificationError)
            {
                Trace.WriteLine(notificationError);
            }
        }
        finally
        {
            if (managedBuffer is not null)
            {
                ArrayPool<byte>.Shared.Return(managedBuffer);
            }

            if (listener is not null)
            {
                EmergencyStopServiceThread();
            }

            Trace.WriteLine("Client disconnected.");
            try
            {
                OnServiceShutdown(EventArgs.Empty);
            }
            catch (Exception notificationError)
            {
                Trace.WriteLine(notificationError);
            }
        }
    }

    private void SendInfo(NetworkStream stream)
    {
        var response = new IMDPROXY_INFO_RESP
        {
            file_size = (ulong)DevioProvider.Length,
            req_alignment = DevioProvider.SectorSize,
            flags = (DevioProvider.CanWrite ? 0 : IMDPROXY_FLAGS.IMDPROXY_FLAG_RO)
                | (DevioProvider.SupportsShared ? IMDPROXY_FLAGS.IMDPROXY_FLAG_SUPPORTS_SHARED : 0)
                | (Persistent ? IMDPROXY_FLAGS.IMDPROXY_FLAG_KEEP_OPEN : 0)
        };

        stream.Write(response);
    }

    private static byte[] EnsureBufferSize(byte[]? data, int readLength)
    {
        if (data is null || data.Length < readLength)
        {
            if (data is not null)
            {
                ArrayPool<byte>.Shared.Return(data);
            }

            data = ArrayPool<byte>.Shared.Rent(readLength);
        }

        return data;
    }

    private void ReadData(NetworkStream stream, MemoryStream outBuffer, ref byte[]? data)
    {
        var offset = stream.Read<long>();
        var readLength = (int)stream.Read<ulong>();

        data = EnsureBufferSize(data, readLength);

        ulong writeLength;
        ulong errorCode;

        try
        {
            writeLength = (ulong)DevioProvider.Read(data, 0, readLength, offset);
            errorCode = 0UL;
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"Read request failed at {offset:X8} for {readLength} bytes: {ex}");
            errorCode = 1UL;
            writeLength = 0UL;
        }

        outBuffer.SetLength(0);

        var response = new IMDPROXY_READ_RESP
        {
            errorno = errorCode,
            length = writeLength
        };

        outBuffer.Write(response);

        if (writeLength > 0)
        {
            outBuffer.Write(data, 0, (int)writeLength);
        }

        outBuffer.WriteTo(stream);
    }

    private void WriteData(NetworkStream stream, ref byte[]? data)
    {
        var offset = stream.Read<long>();
        var length = (int)stream.Read<ulong>();

        data = EnsureBufferSize(data, length);

        stream.ReadExactly(data, 0, length);

        ulong writeLength;
        ulong errorCode;

        try
        {
            writeLength = (ulong)DevioProvider.Write(data, 0, length, offset);
            errorCode = 0UL;
        }
        catch (Exception ex)
        {
            Trace.WriteLine(ex.ToString());
            Trace.WriteLine($"Write request failed at {offset:X8} for {length} bytes: {ex}");
            errorCode = 1UL;
            writeLength = 0UL;
        }

        var response = new IMDPROXY_WRITE_RESP
        {
            errorno = errorCode,
            length = writeLength,
        };

        stream.Write(response);
    }

    public override string ProxyObjectName
    {
        get
        {
            var endPoint = ListenEndPoint;

            if (endPoint.Address.Equals(IPAddress.Any))
            {
                endPoint = new IPEndPoint(IPAddress.Loopback, endPoint.Port);
            }

            return endPoint.ToString();
        }
    }

    public override DeviceFlags ProxyModeFlags => DeviceFlags.TypeProxy | DeviceFlags.ProxyTypeTCP;

    protected override void OnStopServiceThread(EventArgs e)
    {
        EmergencyStopServiceThread();
        base.OnStopServiceThread(e);
    }

    private Task? DirectWorker()
    {
        lock (socketGate)
        {
            return ServiceThread is null && worker != Thread.CurrentThread ? completion?.Task : null;
        }
    }

    public override bool WaitForExit(TimeSpan timeout)
        => DirectWorker()?.Wait(timeout) ?? base.WaitForExit(timeout);

    public override async ValueTask<bool> WaitForExitAsync(TimeSpan timeout)
    {
        if (DirectWorker() is not { } running)
        {
            return await base.WaitForExitAsync(timeout).ConfigureAwait(false);
        }

        if (timeout == Timeout.InfiniteTimeSpan)
        {
            await running.ConfigureAwait(false);
            return true;
        }

        return await Task.WhenAny(running, Task.Delay(timeout)).ConfigureAwait(false) == running;
    }

    private bool DeferWorkerDisposal()
    {
        lock (socketGate)
        {
            if (worker != Thread.CurrentThread)
            {
                return false;
            }

            if (disposalQueued)
            {
                return true;
            }

            disposalQueued = true;
        }

        EmergencyStopServiceThread();
        _ = Task.Run(async () =>
        {
            try
            {
                await base.DisposeAsync().ConfigureAwait(false);
            }
            catch (Exception ex)
            {
                Trace.WriteLine(ex);
            }
        });
        return true;
    }

    protected override void Dispose(bool disposing)
    {
        if (!disposing || !DeferWorkerDisposal())
        {
            base.Dispose(disposing);
        }
    }

    public override ValueTask DisposeAsync()
        => DeferWorkerDisposal() ? default : base.DisposeAsync();

    internal override ValueTask DrainAsync()
    {
        EmergencyStopServiceThread();
        lock (socketGate)
        {
            return completion is null ? default : new ValueTask(completion.Task);
        }
    }

    /// <summary>Stops accepting and serving TCP requests without joining the worker.</summary>
    /// <remarks>
    /// Safe to call from a dispatcher synchronously invoked by a service callback.
    /// Return from that callback before waiting for exit or disposing the service.
    /// The owner remains responsible for dismount and disposal. A stop before
    /// startup prevents subsequent starts.
    /// </remarks>
    public void RequestStop() => StopTransport();

    protected override void EmergencyStopServiceThread() => StopTransport();

    private void StopTransport()
    {
        Socket? client;
        TcpListener? listener;
        lock (socketGate)
        {
            stopping = true;
            listener = accepting;
            accepting = null;
            client = active;
            active = null;
        }

        try
        {
            listener?.Stop();
        }
        finally
        {
            client?.Dispose();
        }
    }
}
