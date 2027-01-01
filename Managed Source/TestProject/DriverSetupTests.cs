//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.IO.Native;
using LTRData.Extensions.Buffers;
using System;
using System.ComponentModel;
using Xunit;

namespace Arsenal.ImageMounter.Tests;

public sealed class DriverSetupTests
{
    [Fact]
    public void RemovingMissingServiceIsNotAnError()
    {
        const int SC_MANAGER_CONNECT = 1;
        const int ERROR_INVALID_NAME = 123;

        using var scm = NativeFileIO.UnsafeNativeMethods.OpenSCManagerW(0, 0, SC_MANAGER_CONNECT);
        Assert.False(scm.IsInvalid);

        DriverSetup.RemoveService(scm, $"aim-{Guid.NewGuid():N}");

        // Other errors must still stop the operation.
        var ex = Assert.Throws<Exception>(() => DriverSetup.RemoveService(scm, "aim/invalid"));
        Assert.Equal(ERROR_INVALID_NAME, Assert.IsType<Win32Exception>(ex.InnerException).NativeErrorCode);
        Assert.Contains("aim/invalid", ex.Message);
    }

    /// <summary>The handle has no delete access, so this cannot remove the service.</summary>
    [Fact]
    public void DeleteFailureIsReported()
    {
        const int SC_MANAGER_CONNECT = 1;
        const int SERVICE_QUERY_STATUS = 4;
        const string service = "RpcSs";

        using var scm = NativeFileIO.UnsafeNativeMethods.OpenSCManagerW(0, 0, SC_MANAGER_CONNECT);
        using var svc = NativeFileIO.UnsafeNativeMethods.OpenServiceW(scm, service.AsRef(), SERVICE_QUERY_STATUS);
        Assert.False(svc.IsInvalid);

        var ex = Assert.Throws<Exception>(() => DriverSetup.DeleteService(svc, service));

        Assert.Equal(NativeConstants.ERROR_ACCESS_DENIED, Assert.IsType<Win32Exception>(ex.InnerException).NativeErrorCode);
        Assert.Contains(service, ex.Message);
    }

    [Theory]
    [InlineData(1060, false)] // ERROR_SERVICE_DOES_NOT_EXIST
    [InlineData(1072, false)] // ERROR_SERVICE_MARKED_FOR_DELETE
    [InlineData(NativeConstants.ERROR_ACCESS_DENIED, true)]
    public void OnlyErrorsForRemovedServicesAreIgnored(int error, bool reported)
    {
        var ex = Record.Exception(() => DriverSetup.HandleRemoveError("DeleteService", "aim-test", new Win32Exception(error)));

        Assert.Equal(reported ? error : null, (ex?.InnerException as Win32Exception)?.NativeErrorCode);
        Assert.Equal(reported, ex is not null);
    }
}
