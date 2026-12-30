//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using System;
using System.IO;
using System.Runtime.CompilerServices;
using System.Threading;
using System.Threading.Tasks;
using Xunit;
using Xunit.Abstractions;

namespace Arsenal.ImageMounter.Tests;

public sealed class ProviderContextDisposalTests(ITestOutputHelper output)
{
    private sealed class EmptyProvider : DevioProviderUnmanagedBase
    {
        public override bool CanWrite => false;
        public override long Length => 0;
        public override uint SectorSize => 512;

        public override int Read(nint buffer, int bufferoffset, int count, long fileoffset) => throw new NotSupportedException();

        public override int Write(nint buffer, int bufferoffset, int count, long fileoffset) => throw new NotSupportedException();
    }

    [Theory]
    [InlineData(false, false)]
    [InlineData(true, false)]
    [InlineData(false, true)]
    [InlineData(true, true)]
    public void DisposalAllocationsStayBounded(bool asynchronous, bool fail)
    {
        var clean = ExecutionContext.Capture()!;
        var batchSize = fail ? 256 : 1000;
        MeasureBatches(asynchronous, fail, 32, clean);
        var control = MeasureBatches(asynchronous, fail, batchSize, clean);
        var direct = MeasureBatches(asynchronous, fail, batchSize, null);

        output.WriteLine($"Mean bytes per disposal in batches of {batchSize}");
        output.WriteLine($"Restored context  {string.Join(", ", control)}");
        output.WriteLine($"Same context      {string.Join(", ", direct)}");
        Assert.True(control[3] <= 2 * control[0], "Allocations grew even with a restored context.");
        Assert.True(direct[3] <= 2 * direct[0], "Allocations grew across disposals in the same context.");
    }

    private static long[] MeasureBatches(bool asynchronous, bool fail, int batchSize, ExecutionContext? clean)
    {
        var total = 0L;

        // An async helper per call would implicitly restore the context and hide the growth.
        void Measure(object? state)
        {
            var provider = (EmptyProvider)state!;
            var threw = false;
            var before = GC.GetAllocatedBytesForCurrentThread();
            try
            {
                if (asynchronous)
                {
                    // This provider always completes synchronously, including on failure.
                    provider.DisposeAsync().AsTask().GetAwaiter().GetResult();
                }
                else
                {
                    provider.Dispose();
                }
            }
            catch (IOException) when (fail)
            {
                threw = true;
            }

            total += GC.GetAllocatedBytesForCurrentThread() - before;
            Assert.Equal(fail, threw);
        }

        var batches = new long[4];
        for (var batch = 0; batch < batches.Length; batch++)
        {
            total = 0;
            for (var i = 0; i < batchSize; i++)
            {
                var provider = new EmptyProvider();
                if (fail)
                {
                    provider.Disposing += static (_, _) => throw new IOException("Disposal failed");
                }

                if (clean is null)
                {
                    Measure(provider);
                }
                else
                {
                    ExecutionContext.Run(clean.CreateCopy(), Measure, provider);
                }
            }

            batches[batch] = total / batchSize;
        }

        return batches;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static WeakReference DisposeProvider()
    {
        var provider = new EmptyProvider();
        provider.Dispose();
        return new WeakReference(provider);
    }

    [Fact]
    public void DisposedProviderCanBeCollectedInTheSameContext()
    {
        var reference = DisposeProvider();
        GC.Collect();
        Assert.False(reference.IsAlive);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task DisposalPreservesCallerValue(bool fail)
    {
        var value = new object();
        var caller = new AsyncLocal<object> { Value = value };
        var provider = new EmptyProvider();
        provider.Disposing += (_, _) =>
        {
            Assert.Same(value, caller.Value);
            if (fail)
            {
                throw new IOException("Disposal failed");
            }
        };

        if (fail)
        {
            Assert.Throws<IOException>(provider.Dispose);
        }
        else
        {
            await provider.DisposeAsync();
        }

        Assert.Same(value, caller.Value);
    }
}