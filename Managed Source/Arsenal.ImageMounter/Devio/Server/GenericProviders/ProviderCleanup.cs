//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using System;
using System.Collections.Generic;
using System.Runtime.ExceptionServices;

namespace Arsenal.ImageMounter.Devio.Server.GenericProviders;

/// <summary>
/// Runs ordered provider cleanup steps even when a release or notification fails.
/// </summary>
internal static class ProviderCleanup
{
    internal static void Run(Action first, Action release, Action notify)
    {
        List<Exception>? errors = null;

        void Attempt(Action action)
        {
            try
            {
                action();
            }
            catch (Exception ex)
            {
                (errors ??= []).Add(ex);
            }
        }

        Attempt(first);
        Attempt(release);
        Attempt(notify);

        if (errors is null)
        {
            return;
        }

        var primary = errors[0];
        if (errors.Count > 1)
        {
            // Keep the original exception type and stack for the caller.
            if (primary.Data.IsReadOnly)
            {
                throw new AggregateException(errors);
            }

            errors.RemoveAt(0);
            if (primary.Data["ProviderCleanup"] is AggregateException previous)
            {
                errors.InsertRange(0, previous.InnerExceptions);
            }

            primary.Data["ProviderCleanup"] = new AggregateException(errors);
        }

        ExceptionDispatchInfo.Capture(primary).Throw();
    }
}