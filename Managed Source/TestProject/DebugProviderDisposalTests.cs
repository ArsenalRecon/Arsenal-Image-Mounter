//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using Arsenal.ImageMounter.Devio.Server.SpecializedProviders;
using System;
using System.Collections.Generic;
using System.IO;
using System.Threading.Tasks;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class DebugProviderDisposalTests
{
    private sealed class CountedProvider(Action dispose) : DevioProviderFromStream(new MemoryStream(), ownsStream: true)
    {
        protected override void Dispose(bool disposing)
        {
            base.Dispose(disposing);
            if (disposing)
            {
                dispose();
            }
        }
    }

    private sealed class CountedStream(Action close) : MemoryStream
    {
        public override void Close()
        {
            base.Close();
            close();
        }
    }

    [Theory]
    [InlineData(false, false, false)]
    [InlineData(true, false, false)]
    [InlineData(false, true, false)]
    [InlineData(true, true, false)]
    [InlineData(false, false, true)]
    [InlineData(true, false, true)]
    [InlineData(false, true, true)]
    [InlineData(true, true, true)]
    public async Task BothReleasesPrecedeNotification(bool asynchronous, bool failProvider, bool failComparison)
    {
        var order = new List<string>();
        var innerError = failProvider ? new IOException("Provider failed") : null;
        var comparisonError = failComparison ? new IOException("Comparison failed") : null;
        var inner = new CountedProvider(() =>
        {
            order.Add("provider");
            if (innerError is not null)
            {
                throw innerError;
            }
        });
        var comparison = new CountedStream(() =>
        {
            order.Add("comparison");
            if (comparisonError is not null)
            {
                throw comparisonError;
            }
        });

        var provider = new DebugProvider(inner, comparison);
        provider.Disposed += (_, _) => order.Add("disposed");
        var error = asynchronous
            ? await Record.ExceptionAsync(() => provider.DisposeAsync().AsTask())
            : Record.Exception(provider.Dispose);

        Assert.Same(innerError ?? comparisonError, error);
        Assert.True(provider.IsDisposed);
        Assert.False(inner.BaseStream.CanRead);
        Assert.False(comparison.CanRead);
        Assert.Same(error, Record.Exception(provider.Dispose));
        Assert.Same(error, await Record.ExceptionAsync(() => provider.DisposeAsync().AsTask()));
        Assert.Equal(["provider", "comparison", "disposed"], order);
        if (innerError is not null && comparisonError is not null)
        {
            var later = Assert.IsType<AggregateException>(innerError.Data["ProviderCleanup"]);
            Assert.Same(comparisonError, Assert.Single(later.InnerExceptions));
        }
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task InnerNotificationFailureReleasesBothFiles(bool asynchronous)
    {
        var directory = Directory.CreateDirectory(Path.Combine(Path.GetTempPath(), Guid.NewGuid().ToString("N")));
        try
        {
            var sourcePath = Path.Combine(directory.FullName, "source");
            var comparisonPath = Path.Combine(directory.FullName, "comparison");
            using var source = File.Create(sourcePath);
            using var comparison = File.Create(comparisonPath);
            var inner = new DevioProviderFromStream(source, ownsStream: true);
            var failure = new IOException("Inner notification failed");
            inner.Disposed += (_, _) => throw failure;
            var provider = new DebugProvider(inner, comparison);

            if (asynchronous)
            {
                Assert.Same(failure, await Assert.ThrowsAsync<IOException>(() => provider.DisposeAsync().AsTask()));
            }
            else
            {
                Assert.Same(failure, Assert.Throws<IOException>(provider.Dispose));
            }

            using var first = File.Open(sourcePath, FileMode.Open, FileAccess.Read, FileShare.None);
            using var second = File.Open(comparisonPath, FileMode.Open, FileAccess.Read, FileShare.None);
            GC.KeepAlive(provider);
        }
        finally
        {
            directory.Delete(recursive: true);
        }
    }
}