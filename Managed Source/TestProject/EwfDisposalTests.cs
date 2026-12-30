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
using Arsenal.ImageMounter.Devio.Server.SpecializedProviders;
using System;
using System.IO;
using System.Security.Cryptography;
using System.Threading.Tasks;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class EwfDisposalTests : IDisposable
{
    private readonly string path = Path.Combine(Path.GetTempPath(), Path.GetRandomFileName());

    private string Image => path + ".E01";

    public void Dispose() => File.Delete(Image);

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task WriterFinishesBeforeReleaseEvenWhenCallbackFails(bool fail)
    {
        var data = new byte[65536];
        data[512] = 91;
        var writer = new DevioProviderLibEwf([path], DevioProviderLibEwf.AccessFlagsWrite);
        var failure = new OperationCanceledException();
        var calls = 0;
        try
        {
            using var stream = new DevioDirectStream(writer, ownsProvider: false);
            writer.SetOutputParameters(new()
            {
                BytesPerSector = 512,
                MediaSize = (ulong)data.Length,
                UseEWFFileFormat = DevioProviderLibEwf.LIBEWF_FORMAT.ENCASE6,
                SegmentFileSize = 2UL << 40
            });
            stream.Write(data);
            writer.Finishing += (_, _) =>
            {
                calls++;
                Assert.False(writer.SafeHandle.IsClosed);
                writer.SetOutputHashParameter("SHA256", SHA256.HashData(data));
                if (fail)
                {
                    throw failure;
                }
            };
        }
        finally
        {
            if (fail)
            {
                Assert.Same(failure, await Assert.ThrowsAsync<OperationCanceledException>(() => writer.DisposeAsync().AsTask()));
                Assert.Same(failure, Assert.Throws<OperationCanceledException>(writer.Dispose));
            }
            else
            {
                writer.Dispose();
                await writer.DisposeAsync();
            }
        }

        Assert.True(writer.SafeHandle.IsClosed);
        Assert.Equal(1, calls);
        File.Open(Image, FileMode.Open, FileAccess.Read, FileShare.None).Dispose();

        using (var reader = new DevioProviderLibEwf([Image], DevioProviderLibEwf.AccessFlagsRead))
        using (var stream = new DevioDirectStream(reader, ownsProvider: false))
        {
            var bytes = new byte[data.Length];
            stream.ReadExactly(bytes);
            Assert.Equal(data, bytes);
        }

        using var exclusive = File.Open(Image, FileMode.Open, FileAccess.Read, FileShare.None);
    }

    [Fact]
    public void InvalidImageReleasesFile()
    {
        File.WriteAllBytes(Image, new byte[4096]);
        var failure = Assert.Throws<IOException>(() => new DevioProviderLibEwf([Image], DevioProviderLibEwf.AccessFlagsRead));
        Assert.Contains("Error opening image", failure.Message);
        using var exclusive = File.Open(Image, FileMode.Open, FileAccess.Read, FileShare.None);
    }
}
#endif