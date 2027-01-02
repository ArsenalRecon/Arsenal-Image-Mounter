//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

#if NETCOREAPP
using Arsenal.ImageMounter.Devio.Client;
using Arsenal.ImageMounter.Devio.Server.Services;
using Arsenal.ImageMounter.Devio.Server.SpecializedProviders;
using System;
using System.Buffers.Binary;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class QcowDisposalTests : IDisposable
{
    private readonly string path = Path.GetTempFileName();

    public void Dispose() => File.Delete(path);

    private DevioProviderLibQcow OpenImage()
    {
        // QCOW2 v2. One guest cluster backed by the last of six host clusters.
        const int cluster = 4096;
        const ulong copied = 1UL << 63;
        var image = new byte[6 * cluster];
        BinaryPrimitives.WriteUInt32BigEndian(image, 0x514649FB);
        BinaryPrimitives.WriteUInt32BigEndian(image.AsSpan(4), 2);
        BinaryPrimitives.WriteUInt32BigEndian(image.AsSpan(20), 12);
        BinaryPrimitives.WriteUInt64BigEndian(image.AsSpan(24), cluster);
        BinaryPrimitives.WriteUInt32BigEndian(image.AsSpan(36), 1);
        BinaryPrimitives.WriteUInt64BigEndian(image.AsSpan(40), 3 * cluster);
        BinaryPrimitives.WriteUInt64BigEndian(image.AsSpan(48), cluster);
        BinaryPrimitives.WriteUInt32BigEndian(image.AsSpan(56), 1);

        // Refcount table and block, L1, L2, then data.
        BinaryPrimitives.WriteUInt64BigEndian(image.AsSpan(cluster), 2 * cluster);
        for (var i = 0; i < 6; i++)
        {
            BinaryPrimitives.WriteUInt16BigEndian(image.AsSpan(2 * cluster + 2 * i), 1);
        }

        BinaryPrimitives.WriteUInt64BigEndian(image.AsSpan(3 * cluster), copied | 4 * cluster);
        BinaryPrimitives.WriteUInt64BigEndian(image.AsSpan(4 * cluster), copied | 5 * cluster);
        image[5 * cluster] = 91;
        File.WriteAllBytes(path, image);
        return new DevioProviderLibQcow(path, DevioProviderLibQcow.AccessFlagsRead);
    }

    [Theory]
    [InlineData(false, false)]
    [InlineData(false, true)]
    [InlineData(true, false)]
    [InlineData(true, true)]
    [InlineData(true, true, true)]
    public async Task FinishingFailureStillClosesImage(bool asynchronous, bool throughOwner, bool failNotification = false)
    {
        var provider = OpenImage();
        var stream = new DevioDirectStream(provider, ownsProvider: throughOwner);
        var failure = new IOException("Finishing failed");
        var secondary = new IOException("Notification failed");
        var calls = 0;
        var notifications = 0;
        void Finish(object? sender, EventArgs e)
        {
            Assert.Equal(1, ++calls);
            Assert.False(provider.SafeHandle.IsClosed);
            provider.Dispose();
            throw failure;
        }

        provider.Finishing += Finish;
        provider.Disposed += (_, _) =>
        {
            Assert.True(provider.SafeHandle.IsClosed);
            notifications++;
            if (failNotification)
            {
                throw secondary;
            }
        };

        try
        {
            Assert.Equal(91, stream.ReadByte());
            if (asynchronous)
            {
                IAsyncDisposable target = throughOwner ? stream : provider;
                Assert.Same(failure, await Assert.ThrowsAsync<IOException>(() => target.DisposeAsync().AsTask()));
            }
            else
            {
                IDisposable target = throughOwner ? stream : provider;
                Assert.Same(failure, Assert.Throws<IOException>(target.Dispose));
            }

            Assert.True(provider.SafeHandle.IsClosed);
            Assert.True(provider.IsDisposed);
            using var exclusive = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.None);
            Assert.Same(failure, Assert.Throws<IOException>(provider.Dispose));
            Assert.Same(failure, await Assert.ThrowsAsync<IOException>(() => provider.DisposeAsync().AsTask()));
            Assert.Equal(1, calls);
            Assert.Equal(1, notifications);
            if (failNotification)
            {
                var cleanup = Assert.IsType<AggregateException>(failure.Data["ProviderCleanup"]);
                Assert.Same(secondary, Assert.Single(cleanup.InnerExceptions));
            }
        }
        finally
        {
            provider.Finishing -= Finish;
            if (!provider.SafeHandle.IsClosed)
            {
                provider.SafeHandle.Dispose();
            }
        }
    }

    [Fact]
    public async Task ConcurrentOwnerWaitsForFinishing()
    {
        var provider = OpenImage();
        var service = new DevioNoneService(provider, ownsProvider: true);
        var entered = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        using var resume = new ManualResetEventSlim();
        var calls = 0;
        provider.Finishing += (_, _) =>
        {
            calls++;
            entered.SetResult(true);
            Assert.True(resume.Wait(10000));
        };

        var first = Task.Run(provider.Dispose);
        Task second;
        try
        {
            await entered.Task.WaitAsync(TimeSpan.FromSeconds(5));
            second = service.DisposeAsync().AsTask();
            Assert.False(second.IsCompleted);
            Assert.False(provider.SafeHandle.IsClosed);
        }
        finally
        {
            resume.Set();
        }

        await Task.WhenAll(first, second).WaitAsync(TimeSpan.FromSeconds(5));
        Assert.True(provider.SafeHandle.IsClosed);
        Assert.True(service.IsDisposed);
        Assert.Equal(1, calls);
        using var exclusive = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.None);
    }

    [Fact]
    public void HeldReferenceDefersReleaseUntilLastUse()
    {
        using var provider = OpenImage();
        var original = File.ReadAllBytes(path);
        var handle = provider.SafeHandle;
        var held = false;
        try
        {
            handle.DangerousAddRef(ref held);
            provider.Dispose();
            Assert.False(handle.IsClosed);
            if (OperatingSystem.IsWindows())
            {
                Assert.Throws<IOException>(() => File.Open(path, FileMode.Open, FileAccess.Read, FileShare.None));
            }
        }
        finally
        {
            if (held)
            {
                handle.DangerousRelease();
            }
        }

        Assert.True(handle.IsClosed);
        using var exclusive = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.None);
        var actual = new byte[exclusive.Length];
        exclusive.ReadExactly(actual);
        Assert.Equal(original, actual);
    }

    [Fact]
    public void InvalidImageReleasesFile()
    {
        File.WriteAllBytes(path, new byte[4096]);
        var failure = Assert.Throws<IOException>(() => new DevioProviderLibQcow(path, DevioProviderLibQcow.AccessFlagsRead));
        Assert.Contains("Error opening image", failure.Message);
        Assert.Null(failure.Data["ProviderCleanup"]);
        using var exclusive = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.None);
    }
}
#endif