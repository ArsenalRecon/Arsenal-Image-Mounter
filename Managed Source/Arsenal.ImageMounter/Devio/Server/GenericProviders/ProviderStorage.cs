//
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
//
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/

using Arsenal.ImageMounter.Devio.Client;
using Arsenal.ImageMounter.Devio.Server.SpecializedProviders;
using Arsenal.ImageMounter.IO.Devices;
using Arsenal.ImageMounter.IO.Native;
using DiscUtils;
using DiscUtils.Setup;
using Microsoft.Win32.SafeHandles;
using System;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Threading;

namespace Arsenal.ImageMounter.Devio.Server.GenericProviders;

/// <summary>Optional capability for providers with a known set of open backing objects.</summary>
public interface IProviderStorage
{
    /// <summary>
    /// Report all layers, segments and side files. Providers that can acquire further
    /// storage without prior admission must report an incomplete set.
    /// </summary>
    ProviderStorage GetStorage();
}

/// <summary>One local volume extent in bytes.</summary>
public readonly record struct StorageExtent(uint DiskNumber, long Offset, long Length);

/// <summary>
/// Identity obtained from an open file, independent of its display path.
/// Remote files carry a protocol instead of a local volume GUID and extents.
/// </summary>
public sealed record StorageFile(ulong VolumeSerial, Guid FileId, Guid? Volume, uint RemoteProtocol,
                                 ImmutableArray<StorageExtent> Extents);

/// <summary>Immutable provider evidence. Only a complete set can rule out a local disk.</summary>
public sealed partial class ProviderStorage
{
    private static readonly ConditionalWeakTable<VirtualDisk, Func<ProviderStorage>> disks = new();

    /// <summary>Unknown or incomplete dependencies. This never establishes independence.</summary>
    public static ProviderStorage Unknown { get; } = new(false, []);

    /// <summary>Storage proven to need no backing objects, for example a memory stream.</summary>
    public static ProviderStorage Memory { get; } = new(true, []);

    /// <summary>Whether all backing storage is accounted for, including any future reads.</summary>
    public bool Complete { get; }

    /// <summary>Observed backing objects. A partial set may contain useful positive evidence.</summary>
    public ImmutableArray<StorageFile> Files { get; }

    private ProviderStorage(bool complete, ImmutableArray<StorageFile> files)
    {
        Complete = complete;
        Files = files;
    }

    /// <summary>Combine dependencies. Missing evidence cannot be cancelled by a complete member.</summary>
    public static ProviderStorage Combine(IEnumerable<ProviderStorage> members)
    {
        var complete = true;
        var any = false;
        var files = ImmutableArray.CreateBuilder<StorageFile>();
        foreach (var member in members)
        {
            any = true;
            complete &= member.Complete;
            files.AddRange(member.Files);
        }

        return new(any && complete, files.ToImmutable());
    }

    /// <summary>Query an optional provider capability without taking ownership.</summary>
    public static ProviderStorage FromProvider(IDevioProvider? provider)
        => provider is IProviderStorage storage ? Query(storage.GetStorage) : Unknown;

    private static ProviderStorage Query(Func<ProviderStorage> getStorage)
    {
        try
        {
            return getStorage() ?? Unknown;
        }
        catch (Exception)
        {
            // Diagnostics must not prevent ordinary use of an opaque provider.
            return Unknown;
        }
    }

    /// <summary>Return evidence for a virtual disk opened through the managed provider factory.</summary>
    public static ProviderStorage FromDisk(VirtualDisk disk)
        => disks.TryGetValue(disk, out var query) ? Query(query) : Unknown;

    internal static VirtualDisk Bind(VirtualDisk disk, Func<ProviderStorage> query)
    {
        disks.Add(disk, query);
        return disk;
    }

    // DiscUtils uses a synchronous locator for the descriptor and its parents.
    // Observe the actual returned streams, never a second open of the display path.
    // Files that are created here must not exist before, and are deleted again after a failure. Neither
    // applies to a file that an earlier OpeningFile subscriber has opened. Such a stream is used as it is.
    internal static VirtualDisk OpenDisk(Func<VirtualDisk> open)
    {
        var owner = Thread.CurrentThread;
        var streams = new List<Stream>();
        var created = new List<string>();
        void Observe(object? sender, FileOpenEventArgs args)
        {
            if (owner != Thread.CurrentThread)
            {
                return;
            }

            if (args.Result is null && args.FileMode == FileMode.Create)
            {
                // DiscUtils uses Create, which would truncate a file that someone else has created in the meantime.
                args.FileMode = FileMode.CreateNew;
                args.Result = args.GetFileStream();
                created.Add(((FileStream)args.Result).Name);
            }

            args.Result ??= args.GetFileStream();
            streams.Add(args.Result);
        }

        SetupHelper.OpeningFile += Observe;
        try
        {
            var disk = open();
            return Bind(disk, () =>
            {
                var files = streams.Select(FromStream);
                // These formats open one fixed file per layer. Other formats can
                // acquire extents or side files later, outside this observation.
                var fixedChain = (disk.GetType() == typeof(DiscUtils.Vhd.Disk)
                                  || disk.GetType() == typeof(DiscUtils.Vhdx.Disk))
                                 && disk.Layers.Count() == streams.Count;
                return Combine(fixedChain ? files : files.Append(Unknown));
            });
        }
        catch
        {
            // DiscUtils does not close files that it has already opened when it cannot open the parent.
            streams.ForEach(stream => CleanUp(stream.Dispose));
            created.ForEach(path => CleanUp(() => File.Delete(path)));
            throw;
        }
        finally
        {
            SetupHelper.OpeningFile -= Observe;
        }
    }

    /// <summary>An error here must not hide the one that made it necessary to clean up.</summary>
    private static void CleanUp(Action action)
    {
        try
        {
            action();
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"Error when cleaning up after failure to open virtual disk: {ex.Message}");
        }
    }

    /// <summary>Inspect a borrowed stream. Unknown wrappers and expandable collections remain incomplete.</summary>
    public static ProviderStorage FromStream(Stream stream)
    {
        if (stream is IProviderStorage source)
        {
            return Query(source.GetStorage);
        }

        if (stream.GetType() == typeof(MemoryStream))
        {
            return stream.CanRead ? Memory : Unknown;
        }

        if (stream.GetType() == typeof(DevioDirectStream))
        {
            return FromProvider(((DevioDirectStream)stream).Provider);
        }

        if (stream.GetType() == typeof(MultiPartFileStream))
        {
            var parts = (MultiPartFileStream)stream;
            var frozen = parts.MembersSealed;
            return Query(() =>
            {
                var members = parts.BaseStreams.Select(pair => FromStream(pair.Value));
                return Combine(frozen ? members : members.Append(Unknown));
            });
        }

        if (stream.GetType() == typeof(FileStream) && stream.CanRead && RuntimeInformation.IsOSPlatform(OSPlatform.Windows))
        {
            return Query(() => FromHandle(((FileStream)stream).SafeFileHandle));
        }

        return Unknown;
    }

#if NET7_0_OR_GREATER
    [LibraryImport("kernel32.dll", EntryPoint = "GetFileInformationByHandleEx")]
    private static partial int QueryFile(SafeFileHandle file, int infoClass, ref byte info, uint size);
#else
    [DllImport("kernel32.dll", EntryPoint = "GetFileInformationByHandleEx")]
    private static extern int QueryFile(SafeFileHandle file, int infoClass, ref byte info, uint size);
#endif

    /// <summary>
    /// Inspect a borrowed file handle. No file is reopened by name. Network protocol
    /// information belongs to the actual redirector handle, including mapped drives.
    /// </summary>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public static ProviderStorage FromHandle(SafeFileHandle file)
    {
        try
        {
            Span<byte> id = stackalloc byte[24];
            if (QueryFile(file, 18, ref id[0], (uint)id.Length) == 0)
            {
                return Unknown;
            }

            var serial = MemoryMarshal.Read<ulong>(id);
            var fileId = MemoryMarshal.Read<Guid>(id[8..]);
            if (fileId == Guid.Empty)
            {
                return Unknown;
            }

            Span<byte> remote = stackalloc byte[116];
            remote.Clear();
            if (QueryFile(file, 13, ref remote[0], (uint)remote.Length) != 0
                && MemoryMarshal.Read<uint>(remote[4..]) is > 0 and var protocol)
            {
                return Remote(serial, fileId, protocol, MemoryMarshal.Read<uint>(remote[16..]));
            }

            // VOLUME_NAME_GUID resolves the open object, even after a rename.
            using var buffer = new HGlobalBuffer(32768 * sizeof(char));
            var length = NativeFileIO.UnsafeNativeMethods.GetFinalPathNameByHandle(file, buffer, 32768, 1);
            if (length < 49 || length >= 32768)
            {
                return Unknown;
            }

            var name = Marshal.PtrToStringUni(buffer.DangerousGetHandle(), 48);
            if (name is null || !name.StartsWith(@"\\?\Volume{", StringComparison.OrdinalIgnoreCase)
                || !Guid.TryParseExact(name.Substring(10), "B", out var volumeId))
            {
                return Unknown;
            }

            using var volume = new DiskDevice(name, 0);
            var extents = NativeFileIO.GetVerifiedVolumeExtents(volume.SafeFileHandle)
                .Select(e => new StorageExtent(e.DiskNumber, e.StartingOffset, e.ExtentLength)).ToImmutableArray();
            return extents.IsEmpty || extents.Any(e => e.DiskNumber == uint.MaxValue || e.Offset < 0
                                                      || e.Length <= 0 || e.Offset > long.MaxValue - e.Length)
                ? Unknown : new(true, [new(serial, fileId, volumeId, 0, extents)]);
        }
        catch (Exception ex) when (ex is IOException or System.ComponentModel.Win32Exception or UnauthorizedAccessException
                                   or ObjectDisposedException or NotSupportedException or InvalidDataException)
        {
            return Unknown;
        }
    }

    internal static ProviderStorage Remote(ulong serial, Guid fileId, uint protocol, uint flags)
        // FILE_REMOTE_PROTOCOL_INFO.Flags: loopback or offline can use local storage.
        => protocol == 0 || (flags & 3) != 0 ? Unknown : new(true, [new(serial, fileId, null, protocol, [])]);
}