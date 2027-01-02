//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using Arsenal.ImageMounter.Devio.Server.Services;
using Arsenal.ImageMounter.Devio.Server.SpecializedProviders;
using System;
using System.Collections.Generic;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class ProviderDisposalTests
{
    private class TestProvider : DevioProviderUnmanagedBase
    {
        private readonly MemoryStream resource = new(new byte[512]);

        public TestProvider()
        {
            Disposing += (_, _) => Events.Add("Disposing");
            Disposed += (_, _) => Events.Add("Disposed");
        }

        public List<string> Events { get; } = [];
        public int Releases { get; private set; }
        public bool IsOpen => resource.CanRead;
        public override bool CanWrite => false;
        public override long Length => resource.Length;
        public override uint SectorSize => 512;

        public override int Read(nint buffer, int bufferoffset, int count, long fileoffset) => throw new NotSupportedException();

        public override int Write(nint buffer, int bufferoffset, int count, long fileoffset) => throw new NotSupportedException();

        protected override void Dispose(bool disposing)
        {
            if (disposing)
            {
                resource.Dispose();
                Releases++;
                Events.Add("Release");
            }

            base.Dispose(disposing);
        }
    }

    private sealed class AsyncProvider : TestProvider
    {
        public override async ValueTask DisposeAsync()
        {
            Events.Add("Async");
            await base.DisposeAsync().ConfigureAwait(false);
        }
    }

    private static void AssertReleased(TestProvider provider)
    {
        Assert.True(provider.IsDisposed);
        Assert.Equal(1, provider.Releases);
        Assert.False(provider.IsOpen);
        Assert.Equal(["Release", "Disposing", "Disposed"], provider.Events);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task ProviderReleasesResourceBeforeReturning(bool asynchronous)
    {
        var provider = new TestProvider();
        if (asynchronous)
        {
            await provider.DisposeAsync();
        }
        else
        {
            provider.Dispose();
        }

        AssertReleased(provider);
    }

    [Theory]
    [InlineData(false, false)]
    [InlineData(false, true)]
    [InlineData(true, false)]
    [InlineData(true, true)]
    public async Task ServiceReleasesOnlyOwnedProvider(bool asynchronous, bool ownsProvider)
    {
        var provider = new TestProvider();
        var service = new DevioNoneService(provider, ownsProvider);
        if (asynchronous)
        {
            await service.DisposeAsync();
        }
        else
        {
            service.Dispose();
        }

        Assert.True(service.IsDisposed);
        if (!ownsProvider)
        {
            Assert.False(provider.IsDisposed);
            Assert.Empty(provider.Events);
            Assert.Equal(512, provider.Length);
            provider.Dispose();
        }

        AssertReleased(provider);
    }

    [Fact]
    public async Task OwnedProviderRetainsAsyncOverride()
    {
        var provider = new AsyncProvider();
        var service = new DevioNoneService(provider, ownsProvider: true);
        await service.DisposeAsync();
        Assert.Equal(["Async", "Release", "Disposing", "Disposed"], provider.Events);
        Assert.Equal(1, provider.Releases);
        Assert.False(provider.IsOpen);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task RepeatedMixedDisposalReleasesOnce(bool asynchronousFirst)
    {
        var provider = new TestProvider();
        if (asynchronousFirst)
        {
            await provider.DisposeAsync();
        }

        provider.Dispose();
        await provider.DisposeAsync();
        provider.Dispose();
        AssertReleased(provider);
    }

    [Fact]
    public async Task DisposalCallbacksCanReenterBothPaths()
    {
        var provider = new TestProvider();
        var inner = new TestProvider();
        var callbacks = 0;
        void Reenter(object? sender, EventArgs e)
        {
            if (++callbacks == 1)
            {
                inner.Dispose();
            }

            Assert.True(provider.DisposeAsync().IsCompletedSuccessfully);
            provider.Dispose();
        }

        inner.Disposing += Reenter;
        provider.Disposing += Reenter;
        provider.Disposed += Reenter;
        var disposal = Task.Run(provider.Dispose);
        Assert.Same(disposal, await Task.WhenAny(disposal, Task.Delay(5000)));
        await disposal;
        Assert.Equal(3, callbacks);
        AssertReleased(inner);
        AssertReleased(provider);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task ConcurrentServiceDisposalWaitsForProvider(bool fail)
    {
        var entered = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        using var resume = new ManualResetEventSlim();
        var error = new IOException("Disposal failed");
        var secondary = new IOException("Release failed");
        var provider = new TestProvider();
        var service = new DevioNoneService(provider, ownsProvider: true);
        provider.Disposing += (_, _) =>
        {
            entered.SetResult(true);
            Assert.True(resume.Wait(10000));
            if (fail)
            {
                ProviderCleanup.Run(() => throw error, () => throw secondary);
            }
        };

        var first = Task.Run(provider.Dispose);
        Task second;
        Task observer;
        try
        {
            Assert.Same(entered.Task, await Task.WhenAny(entered.Task, Task.Delay(5000)));
            observer = provider.DisposeAsync().AsTask();
            Assert.False(observer.IsCompleted);
            second = service.DisposeAsync().AsTask();
            Assert.False(second.IsCompleted);
            Assert.False(service.IsDisposed);
        }
        finally
        {
            resume.Set();
        }

        var all = Task.WhenAll(first, observer, second);
        Assert.Same(all, await Task.WhenAny(all, Task.Delay(5000)));
        if (fail)
        {
            Assert.Same(error, await Assert.ThrowsAsync<IOException>(() => all));
            Assert.Same(error, await Assert.ThrowsAsync<IOException>(() => first));
            Assert.Same(error, await Assert.ThrowsAsync<IOException>(() => observer));
            Assert.Same(error, await Assert.ThrowsAsync<IOException>(() => second));
            Assert.Same(error, Assert.Throws<IOException>(provider.Dispose));
            Assert.Same(error, await Assert.ThrowsAsync<IOException>(() => provider.DisposeAsync().AsTask()));
            var cleanup = Assert.IsType<AggregateException>(error.Data["ProviderCleanup"]);
            Assert.Same(secondary, Assert.Single(cleanup.InnerExceptions));
        }
        else
        {
            await all;
            provider.Dispose();
            await provider.DisposeAsync();
        }

        Assert.True(service.IsDisposed);
        AssertReleased(provider);
    }

#if NETCOREAPP
    // These hosts resolve the architecture-specific libewf from the runtime assets.
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task ThrowingFinishingHandlerStillClosesEwfHandle(bool asynchronous)
    {
        var directory = Directory.CreateDirectory(Path.Combine(Path.GetTempPath(), Guid.NewGuid().ToString("N")));
        try
        {
            var provider = new DevioProviderLibEwf([Path.Combine(directory.FullName, "image")], DevioProviderLibEwf.AccessFlagsWrite);
            var error = new IOException("Finishing failed");
            var calls = 0;
            provider.Finishing += (_, _) =>
            {
                Assert.Equal(1, ++calls);
                Assert.False(provider.SafeHandle.IsClosed);
                provider.Dispose();
                throw error;
            };

            if (asynchronous)
            {
                Assert.Same(error, await Assert.ThrowsAsync<IOException>(() => provider.DisposeAsync().AsTask()));
            }
            else
            {
                Assert.Same(error, Assert.Throws<IOException>(provider.Dispose));
            }

            Assert.True(provider.SafeHandle.IsClosed);
            Assert.True(provider.IsDisposed);
            Assert.Same(error, await Assert.ThrowsAsync<IOException>(() => provider.DisposeAsync().AsTask()));
            Assert.Equal(1, calls);
        }
        finally
        {
            directory.Delete(recursive: true);
        }
    }
#endif
}