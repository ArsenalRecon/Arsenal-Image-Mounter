//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Server.SpecializedProviders;
using Microsoft.Win32.SafeHandles;
using System;
using System.Collections.Generic;
using System.IO;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class LibYalDisposalTests
{
    private sealed class ErrorHandle : SafeHandleZeroOrMinusOneIsInvalid
    {
        private readonly List<nint> released;
        private readonly bool failFormatting;

        internal ErrorHandle(nint value, List<nint> released, bool failFormatting = false)
            : base(true)
        {
            this.released = released;
            this.failFormatting = failFormatting;
            SetHandle(value);
        }

        public override string ToString()
        {
            if (IsClosed || failFormatting)
            {
                throw new InvalidOperationException();
            }

            return $"error {handle}";
        }

        protected override bool ReleaseHandle()
        {
            released.Add(handle);
            return true;
        }
    }

    [Theory]
    [InlineData(true, true)]
    [InlineData(true, false)]
    [InlineData(false, true)]
    [InlineData(false, false)]
    public void IndependentReleaseErrors(bool closeFails, bool freeFails)
    {
        var calls = new List<nint>();
        var released = new List<nint>();

        int Close(nint handle, out nint error)
        {
            calls.Add(handle);
            error = closeFails ? 1 : 0;
            return closeFails ? -1 : 0;
        }

        int Free(ref nint handle, out nint error)
        {
            calls.Add(handle);
            handle = 0;
            error = freeFails ? 2 : 0;
            return freeFails ? -1 : 1;
        }

        IOException CreateError(nint error, string message)
            => LibYalCleanup.CreateError(new ErrorHandle(error, released), message);

        var failure = LibYalCleanup.Release(42, Close, Free, CreateError);
        Assert.Equal(new nint[] { 42, 42 }, calls);
        if (!closeFails && !freeFails)
        {
            Assert.Null(failure);
            Assert.Empty(released);
            return;
        }

        var primary = Assert.IsType<IOException>(failure);
        Assert.Contains(closeFails ? "error 1" : "error 2", primary.Message);
        if (closeFails && freeFails)
        {
            var cleanup = Assert.IsType<AggregateException>(primary.Data["ProviderCleanup"]);
            Assert.Contains("error 2", Assert.Single(cleanup.InnerExceptions).Message);
            Assert.Equal(new nint[] { 1, 2 }, released);
        }
        else
        {
            Assert.Equal(closeFails ? 1 : 2, Assert.Single(released));
        }
    }

    [Fact]
    public void FormattingFailureStillFreesError()
    {
        var released = new List<nint>();
        var error = new ErrorHandle(3, released, failFormatting: true);
        var failure = LibYalCleanup.CreateError(error, "open");
        Assert.Equal("open", failure.Message);
        Assert.IsType<InvalidOperationException>(failure.InnerException);
        Assert.Equal(3, Assert.Single(released));
    }

    [Fact]
    public void NullErrorAndThrowingFreePreserveCloseFailure()
    {
        var released = new List<nint>();
        var failure = LibYalCleanup.Release(42,
            static (nint handle, out nint error) =>
            {
                error = 0;
                return -1;
            },
            static (ref nint handle, out nint error) => throw new EntryPointNotFoundException(),
            (error, message) => LibYalCleanup.CreateError(new ErrorHandle(error, released), message));

        var primary = Assert.IsType<IOException>(failure);
        var cleanup = Assert.IsType<AggregateException>(primary.Data["ProviderCleanup"]);
        Assert.IsType<EntryPointNotFoundException>(Assert.Single(cleanup.InnerExceptions));
        Assert.Empty(released);
    }
}