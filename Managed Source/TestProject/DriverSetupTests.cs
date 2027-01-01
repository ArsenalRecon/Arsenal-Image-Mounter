//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.IO.Native;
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
    }
}
