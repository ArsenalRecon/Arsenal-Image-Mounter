//  DevioServiceFactory.vb
//  Support routines for creating provider and service instances given a known
//  proxy provider.
//  
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <https://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
// 
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: https://ArsenalRecon.com/contact/
// 

using Arsenal.ImageMounter.Devio.Client;
using Arsenal.ImageMounter.Devio.Server.GenericProviders;
using Arsenal.ImageMounter.Devio.Server.Services;
using Arsenal.ImageMounter.Devio.Server.SpecializedProviders;
using Arsenal.ImageMounter.IO.Devices;
using Arsenal.ImageMounter.IO.Native;
using DiscUtils;
using DiscUtils.Streams;
using LTRData.Extensions.Buffers;
using LTRData.Extensions.Formatting;
using LTRData.Extensions.IO;
using System;
using System.Collections.Generic;
#if NET6_0_OR_GREATER
using System.Collections.Immutable;
using ProviderVirtualDiskAccessDictionary = System.Collections.Immutable.ImmutableDictionary<Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory.ProviderType, System.Collections.Generic.IReadOnlyCollection<Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory.VirtualDiskAccess>>;
#else
using ProviderVirtualDiskAccessDictionary = System.Collections.ObjectModel.ReadOnlyDictionary<Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory.ProviderType, System.Collections.Generic.IReadOnlyCollection<Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory.VirtualDiskAccess>>;
#endif
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;

#pragma warning disable IDE0305 // Simplify collection initialization

namespace Arsenal.ImageMounter.Devio.Server.Interaction;

/// <summary>
/// Support routines for creating provider and service instances given a known proxy provider.
/// </summary>
public static class DevioServiceFactory
{
    /// <summary>
    /// Supported proxy types.
    /// </summary>
    public enum ProviderType
    {
        /// <summary>
        /// The file or device itself as a raw disk, without interpreting any image format. This also applies to files
        /// with an extension of a known image format.
        /// </summary>
        None,
        LibEwf,
        /// <summary>
        /// The contents of a virtual disk image. Some <see cref="VirtualDiskAccess"/> modes use the VhdAccess driver
        /// for .vhd and .avhd files, see <see cref="GetService(string, VirtualDiskAccess, ProviderType, bool)"/>.
        /// </summary>
        DiscUtils,
        MultiPartRaw,
        LibAFF4,
        LibQcow
    }

    /// <summary>
    /// Virtual disk access modes. A list of supported modes for a particular ProviderType
    /// is obtained by calling GetSupportedVirtualDiskAccess().
    /// </summary>
    public enum VirtualDiskAccess
    {
        ReadOnly = 1,
        ReadWriteOriginal = 3,

        /// <summary>
        /// The provider stores changes separately from the original image. How this is done depends on the
        /// <see cref="ProviderType"/>, and not all of them support it.
        /// </summary>
        /// <remarks>
        /// <para>With <see cref="ProviderType.DiscUtils"/>, the original image is opened read-only and changes are stored in a
        /// differencing image, see <see cref="UseExistingDifferencingDiskUserRequest"/>. The library writes to it through the
        /// file cache, which is also what write-original mode does when it causes the known system-wide deadlock on some
        /// versions of Windows. That has not been seen with differencing images, but not been ruled out either. Consider
        /// <see cref="API.IsSingleThreadFileWriteCacheOS"/> before disks are mounted in this way.</para>
        /// <para>With <see cref="ProviderType.LibEwf"/>, the libewf library handles the changes and does not use these
        /// differencing images. Its caching has not been evaluated.</para>
        /// <para>This is not the native write-temporary mode of the driver, which writes to its overlay file without the file
        /// cache. See <see cref="DevioServiceBase.WriteOverlayImageName"/>.</para>
        /// </remarks>
        ReadWriteOverlay = 7,

        ReadOnlyFileSystem = 9,
        ReadWriteFileSystem = 11
    }

    private static readonly ProviderVirtualDiskAccessDictionary SupportedVirtualDiskAccess
        = new Dictionary<ProviderType, IReadOnlyCollection<VirtualDiskAccess>>()
        {
            { ProviderType.None, new[]
            {
                VirtualDiskAccess.ReadOnly,
                VirtualDiskAccess.ReadWriteOriginal,
                VirtualDiskAccess.ReadOnlyFileSystem,
                VirtualDiskAccess.ReadWriteFileSystem
            }},
            { ProviderType.MultiPartRaw, new[]
            {
                VirtualDiskAccess.ReadOnly,
                VirtualDiskAccess.ReadWriteOriginal,
                VirtualDiskAccess.ReadOnlyFileSystem,
                VirtualDiskAccess.ReadWriteFileSystem
            }},
            { ProviderType.DiscUtils, new[]
            {
                VirtualDiskAccess.ReadOnly,
                VirtualDiskAccess.ReadWriteOriginal,
                VirtualDiskAccess.ReadWriteOverlay,
                VirtualDiskAccess.ReadOnlyFileSystem,
                VirtualDiskAccess.ReadWriteFileSystem
            }},
            { ProviderType.LibEwf, new[]
            {
                VirtualDiskAccess.ReadOnly,
                VirtualDiskAccess.ReadWriteOverlay,
                VirtualDiskAccess.ReadOnlyFileSystem
            }},
            { ProviderType.LibAFF4, new[]
            {
                VirtualDiskAccess.ReadOnly,
                VirtualDiskAccess.ReadOnlyFileSystem
            }},
            { ProviderType.LibQcow, new[]
            {
                VirtualDiskAccess.ReadOnly,
                VirtualDiskAccess.ReadOnlyFileSystem
            }}
        }
#if NET6_0_OR_GREATER
        .ToImmutableDictionary();
#else
        .AsReadOnly();
#endif

    private static readonly string[] NotSupportedFormatsForWriteOverlay = [".vdi", ".xva"];

    /// <summary>
    /// Creates an object, of a DevioServiceBase derived class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file. Once that is done, this method
    /// automatically calls Arsenal Image Mounter to create a virtual disk device for this
    /// image file.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="Adapter">Open ScsiAdapter object for communication with Arsenal Image Mounter.</param>
    /// <param name="Flags">Additional flags to pass to ScsiAdapter.CreateDevice(). For example,
    /// this could specify a flag for read-only mounting.</param>
    /// <param name="DiskAccess"></param>
    /// <param name="ProviderType">One of known image libraries that can handle specified image file.</param>
    /// <remarks>Selects provider in the same way as <see cref="GetService(string, VirtualDiskAccess, ProviderType, bool)"/>.</remarks>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public static DevioServiceBase AutoMount(string Imagefile, ScsiAdapter Adapter, ProviderType ProviderType, DeviceFlags Flags, VirtualDiskAccess DiskAccess)
    {
        if (Imagefile.EndsWith(".iso", StringComparison.OrdinalIgnoreCase)
            || Imagefile.EndsWith(".nrg", StringComparison.OrdinalIgnoreCase)
            || Imagefile.EndsWith(".bin", StringComparison.OrdinalIgnoreCase))
        {
            Flags |= DeviceFlags.DeviceTypeCD;
        }

        var Service = GetService(Imagefile, DiskAccess, ProviderType);

        Service.StartServiceThreadAndMount(Adapter, Flags);

        return Service;
    }

    /// <summary>
    /// Creates an object, of a DevioServiceBase derived class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file. Once that is done, this method
    /// automatically calls Arsenal Image Mounter to create a virtual disk device for this
    /// image file.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="Adapter">Open ScsiAdapter object for communication with Arsenal Image Mounter.</param>
    /// <param name="Flags">Additional flags to pass to ScsiAdapter.CreateDevice(). For example,
    /// this could specify a flag for read-only mounting.</param>
    /// <param name="ProviderType">One of known image libraries that can handle specified image file.</param>
    /// <remarks>Selects provider in the same way as <see cref="GetService(string, FileAccess, ProviderType)"/>.</remarks>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public static DevioServiceBase AutoMount(string Imagefile, ScsiAdapter Adapter, ProviderType ProviderType, DeviceFlags Flags)
    {
        FileAccess DiskAccess;

        if (!Flags.HasFlag(DeviceFlags.ReadOnly))
        {
            DiskAccess = FileAccess.ReadWrite;
        }
        else
        {
            DiskAccess = FileAccess.Read;
        }

        if (Imagefile.EndsWith(".iso", StringComparison.OrdinalIgnoreCase)
            || Imagefile.EndsWith(".nrg", StringComparison.OrdinalIgnoreCase)
            || Imagefile.EndsWith(".bin", StringComparison.OrdinalIgnoreCase))
        {
            Flags |= DeviceFlags.DeviceTypeCD;
        }

        var Service = GetService(Imagefile, DiskAccess, ProviderType);

        Service.StartServiceThreadAndMount(Adapter, Flags);

        return Service;
    }

    public static IReadOnlyCollection<VirtualDiskAccess> GetSupportedVirtualDiskAccess(ProviderType providerType, string imagePath)
    {
        if (!SupportedVirtualDiskAccess.TryGetValue(providerType, out var supportedVirtualDiskAccess))
        {
            throw new ArgumentException($"Provider type not supported: {providerType}", nameof(providerType));
        }

        if (providerType == ProviderType.DiscUtils
            && NotSupportedFormatsForWriteOverlay.Contains(Path.GetExtension(imagePath), StringComparer.OrdinalIgnoreCase))
        {
            supportedVirtualDiskAccess = supportedVirtualDiskAccess
                .Where(acc => acc != VirtualDiskAccess.ReadWriteOverlay)
                .ToList();
        }

        if (File.GetAttributes(imagePath).HasFlag(FileAttributes.ReadOnly))
        {
            supportedVirtualDiskAccess = supportedVirtualDiskAccess
                .Where(acc => acc is not VirtualDiskAccess.ReadWriteFileSystem and not VirtualDiskAccess.ReadWriteOriginal)
                .ToList();
        }

        return supportedVirtualDiskAccess!;
    }

    /// <summary>
    /// Creates an object, of a DiscUtils.VirtualDisk derived class, for any supported image files format.
    /// For image formats not directly supported by DiscUtils.dll, this creates a devio provider first which
    /// then is opened as a DiscUtils.VirtualDisk wrapper object so that DiscUtils virtual disk features can
    /// be used on the image anyway.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    /// <param name="ProviderType">One of known image libraries that can handle specified image file.</param>
    public static VirtualDisk GetDiscUtilsVirtualDisk(string Imagefile, FileAccess DiskAccess, ProviderType ProviderType)
    {
        VirtualDisk virtualdisk;

        switch (ProviderType)
        {
            case ProviderType.DiscUtils:
                // Direct opens can bypass the provider dictionaries that trigger format registration.
                if (!DiscUtilsInitialized)
                {
                    throw new NotSupportedException("DiscUtils is not available.");
                }

                if (Imagefile.EndsWith(".ova", StringComparison.OrdinalIgnoreCase))
                {
                    virtualdisk = OpenOVA(Imagefile, DiskAccess);
                }
                else
                {
                    virtualdisk = ProviderStorage.OpenDisk(() => VirtualDisk.OpenDisk(Imagefile, DiskAccess, useAsync: true)
                        ?? throw new NotSupportedException($"Cannot open '{Imagefile}' with DiscUtils libraries"));
                }

                break;

            default:
                {
                    var provider = GetProvider(Imagefile, DiskAccess, ProviderType)
                        ?? throw new NotSupportedException($"Cannot open '{Imagefile}' with provider {ProviderType}");

                    virtualdisk = GetDiscUtilsVirtualDisk(provider, ownsProvider: true);

                    break;
                }
        }

        return virtualdisk;
    }

    /// <summary>
    /// Exposes the decoded image as a raw disk with the supplied geometry. The container is unchanged.
    /// </summary>
    public static VirtualDisk GetDiscUtilsVirtualDisk(string imageFile, FileAccess diskAccess, ProviderType providerType, Geometry geometry)
    {
        var provider = GetProvider(imageFile, diskAccess, providerType, (uint)geometry.BytesPerSector);
        return WrapProvider(provider, ownsProvider: true, geometry);
    }

    /// <summary>Exposes the provider as a disk using the provider's logical sector size.</summary>
    public static VirtualDisk GetDiscUtilsVirtualDisk(IDevioProvider provider, bool ownsProvider)
        => WrapProvider(provider, ownsProvider, geometry: null);

    private static VirtualDisk WrapProvider(IDevioProvider provider, bool ownsProvider, Geometry? geometry)
    {
        try
        {
            geometry ??= Geometry.FromCapacity(provider.Length, (int)provider.SectorSize);
            return ProviderStorage.Bind(new DiscUtils.Raw.Disk(new DevioDirectStream(provider, ownsProvider), Ownership.Dispose, geometry),
                                        () => ProviderStorage.FromProvider(provider));
        }
        catch
        {
            if (ownsProvider)
            {
                provider.Dispose();
            }

            throw;
        }
    }

    /// <summary>
    /// Opens a VMDK image file embedded in an OVA archive.
    /// </summary>
    /// <param name="imagefile">Path to OVA archive file</param>
    /// <param name="diskAccess">Read or read/write access to image file and virtual disk device.</param>
    /// <returns></returns>
    public static VirtualDisk OpenOVA(string imagefile, FileAccess diskAccess)
    {
        if (diskAccess.HasFlag(FileAccess.Write))
        {
            throw new NotSupportedException("Cannot modify OVA files");
        }

        var ova = File.Open(imagefile, FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete);

        try
        {
            var vmdk = DiscUtils.Archives.TarFile.EnumerateFiles(ova).FirstOrDefault(file => file.Name.EndsWith(".vmdk", StringComparison.OrdinalIgnoreCase))
                ?? throw new NotSupportedException($"The OVA file {imagefile} does not contain an embedded vmdk file.");

            var virtual_disk = new DiscUtils.Vmdk.Disk(vmdk.GetStream(), Ownership.Dispose);
            virtual_disk.Disposed += (sender, e) => ova.Dispose();
            return virtual_disk;
        }
        catch (Exception ex)
        {
            ova.Dispose();

            throw new Exception($"Error opening {imagefile}", ex);
        }
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file. This does not create a DevioServiceBase
    /// object that can actually serve incoming requests, it just creates the provider object that can
    /// be used with a later created DevioServiceBase object.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    /// <param name="ProviderType">One of known image libraries that can handle specified image file.</param>
    public static IDevioProvider GetProvider(string Imagefile, FileAccess DiskAccess, ProviderType ProviderType)
        => InstalledProvidersByProxyValueAndFileAccess.TryGetValue(ProviderType, out var GetProviderFunc)
            ? GetProviderFunc(Imagefile, DiskAccess)
            : throw new InvalidOperationException($"Provider '{ProviderType}' not supported.");

    /// <summary>
    /// Opens an image with an optional logical sector size in bytes. An explicit size takes precedence
    /// over file metadata and defaults for this provider instance. Physical devices retain their native size.
    /// </summary>
    public static IDevioProvider GetProvider(string imageFile, FileAccess diskAccess, ProviderType providerType, uint? sectorSize)
    {
        if (sectorSize is not { } size)
        {
            return GetProvider(imageFile, diskAccess, providerType);
        }

        ValidateSectorSize(size);

        return providerType switch
        {
            ProviderType.None => GetProviderRaw(imageFile, diskAccess, size),
            ProviderType.MultiPartRaw => OpenMultiPartRaw(imageFile, diskAccess, FileShare.Read | FileShare.Delete, size),
            ProviderType.DiscUtils => OpenDiscUtils(imageFile, GetDiscUtilsAccess(diskAccess), size),
            ProviderType.LibEwf => GetProviderLibEwf(imageFile, diskAccess, size),
            ProviderType.LibAFF4 => OpenLibAFF4(imageFile, diskAccess, size),
            ProviderType.LibQcow => GetProviderLibQcow(imageFile, diskAccess, size),
            _ => throw new ArgumentOutOfRangeException(nameof(providerType))
        };
    }

    /// <summary>Validates an explicit logical sector size against the sizes offered by MountTool.</summary>
    public static void ValidateSectorSize(uint sectorSize)
    {
        if (sectorSize is < 512 or > 65536 || !MathUtilities.IsPowerOfTwo((int)sectorSize))
        {
            throw new ArgumentOutOfRangeException(nameof(sectorSize), sectorSize, "Expected a power of two from 512 to 65536 bytes.");
        }
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file. This does not create a DevioServiceBase
    /// object that can actually serve incoming requests, it just creates the provider object that can
    /// be used with a later created DevioServiceBase object.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    /// <param name="ProviderType">One of known image libraries that can handle specified image file.</param>
    public static IDevioProvider GetProvider(string Imagefile, VirtualDiskAccess DiskAccess, ProviderType ProviderType)
        => InstalledProvidersByProxyValueAndVirtualDiskAccess.TryGetValue(ProviderType, out var GetProviderFunc)
            ? GetProviderFunc(Imagefile, DiskAccess)
            : throw new InvalidOperationException($"Provider '{ProviderType}' not supported.");

    public static IDevioProvider GetProvider(string Imagefile, FileAccess DiskAccess)
    {
        var provider = GetProviderTypeFromFileName(Imagefile);

        return GetProvider(Imagefile, DiskAccess, provider);
    }

    public static IDevioProvider GetProvider(string imageFile, FileAccess DiskAccess, string ProviderName)
        => InstalledProvidersByNameAndFileAccess.TryGetValue(ProviderName, out var GetProviderFunc)
            ? GetProviderFunc(imageFile, DiskAccess)
            : throw new NotSupportedException($"Provider '{ProviderName}' not supported. Valid values are: {string.Join(", ", InstalledProvidersByNameAndFileAccess.Keys)}.");

    private static DevioProviderFromStream GetProviderPhysical(DiskDevice disk)
    {
        try
        {
            var provider = new DevioProviderFromStream(disk.GetRawDiskStream(), ownsStream: true);
            provider.Disposed += (sender, e) => disk.Dispose();
            return provider;
        }
        catch
        {
            disk.Dispose();
            throw;
        }
    }

    private static DevioProviderFromStream GetProviderRaw(string Imagefile, VirtualDiskAccess DiskAccess)
        => GetProviderRaw(Imagefile, GetDirectFileAccessFlags(DiskAccess));

    private static DevioProviderFromStream GetProviderRaw(string Imagefile, FileAccess DiskAccess)
        => GetProviderRaw(Imagefile, DiskAccess, null);

    private static DevioProviderFromStream GetProviderRaw(string Imagefile, FileAccess DiskAccess, uint? sectorSize)
    {
        if (RuntimeInformation.IsOSPlatform(OSPlatform.Windows)
            && uint.TryParse(Imagefile, NumberStyles.HexNumber, NumberFormatInfo.InvariantInfo, out var device_number))
        {
            ThrowIfDeviceOverride(sectorSize);
            return GetProviderPhysical(API.OpenDevice(device_number, DiskAccess));
        }
        else if (NativeStruct.IsDevicePath(Imagefile))
        {
            ThrowIfDeviceOverride(sectorSize);
            return GetProviderPhysical(new DiskDevice(Imagefile, DiskAccess));
        }

        var stream = new FileStream(Imagefile, FileMode.Open, DiskAccess, FileShare.Read | FileShare.Delete, bufferSize: 1, useAsync: true);

        return new DevioProviderFromStream(stream, ownsStream: true)
        {
            CustomSectorSize = sectorSize ?? NativeStruct.GetSectorSizeFromFileName(Imagefile)
        };
    }

    private static void ThrowIfDeviceOverride(uint? sectorSize)
    {
        if (sectorSize.HasValue)
        {
            throw new ArgumentException("Physical devices supply their own sector size.", nameof(sectorSize));
        }
    }

    /// <summary>
    /// Gets the size and logical sector size for a direct driver mount without keeping an image handle open.
    /// </summary>
    public static DummyProvider GetDirectFileProvider(string imageFile, long? diskSize = null, uint? sectorSize = null)
    {
        if (NativeStruct.IsDevicePath(imageFile))
        {
            ThrowIfDeviceOverride(sectorSize);
            using var disk = new DiskDevice(imageFile, FileAccess.Read);
            var length = diskSize ?? disk.DiskSize ?? throw new NotSupportedException($"Failed to identify size of device '{imageFile}'");
            return new DummyProvider(length) { SectorSize = (uint)(disk.Geometry?.BytesPerSector ?? 512) };
        }

        if (sectorSize.HasValue)
        {
            ValidateSectorSize(sectorSize.Value);
        }

        return new DummyProvider(diskSize ?? NativeStruct.GetFileSize(imageFile))
        {
            SectorSize = sectorSize ?? NativeStruct.GetSectorSizeFromFileName(imageFile)
        };
    }

    public static IReadOnlyDictionary<ProviderType, Func<string, VirtualDiskAccess, IDevioProvider>> InstalledProvidersByProxyValueAndVirtualDiskAccess { get; } =
        new Dictionary<ProviderType, Func<string, VirtualDiskAccess, IDevioProvider>>()
        {
            { ProviderType.DiscUtils, GetProviderDiscUtils },
            { ProviderType.LibEwf, GetProviderLibEwf },
            { ProviderType.LibAFF4, GetProviderLibAFF4 },
            { ProviderType.LibQcow, GetProviderLibQcow },
            { ProviderType.MultiPartRaw, GetProviderMultiPartRaw },
            { ProviderType.None, GetProviderRaw }
        }
#if NET6_0_OR_GREATER
        .ToImmutableDictionary();
#else
        .AsReadOnly();
#endif

    public static IReadOnlyDictionary<ProviderType, Func<string, FileAccess, IDevioProvider>> InstalledProvidersByProxyValueAndFileAccess { get; } =
        new Dictionary<ProviderType, Func<string, FileAccess, IDevioProvider>>()
        {
            { ProviderType.DiscUtils, GetProviderDiscUtils },
            { ProviderType.LibEwf, GetProviderLibEwf },
            { ProviderType.LibAFF4, GetProviderLibAFF4 },
            { ProviderType.LibQcow, GetProviderLibQcow },
            { ProviderType.MultiPartRaw, GetProviderMultiPartRaw },
            { ProviderType.None, GetProviderRaw }
        }
#if NET6_0_OR_GREATER
        .ToImmutableDictionary();
#else
        .AsReadOnly();
#endif

    public static IReadOnlyDictionary<string, Func<string, VirtualDiskAccess, IDevioProvider>> InstalledProvidersByNameAndVirtualDiskAccess { get; } =
        new Dictionary<string, Func<string, VirtualDiskAccess, IDevioProvider>>(StringComparer.OrdinalIgnoreCase)
        {
            { "DiscUtils", GetProviderDiscUtils },
            { "LibEwf", GetProviderLibEwf },
            { "LibAFF4", GetProviderLibAFF4 },
            { "LibQcow", GetProviderLibQcow },
            { "MultiPartRaw", GetProviderMultiPartRaw },
            { "None", GetProviderRaw }
        }
#if NET6_0_OR_GREATER
        .ToImmutableDictionary(StringComparer.OrdinalIgnoreCase);
#else
        .AsReadOnly();
#endif

    public static IReadOnlyDictionary<string, Func<string, FileAccess, IDevioProvider>> InstalledProvidersByNameAndFileAccess { get; } =
        new Dictionary<string, Func<string, FileAccess, IDevioProvider>>(StringComparer.OrdinalIgnoreCase)
        {
            { "DiscUtils", GetProviderDiscUtils },
            { "LibEwf", GetProviderLibEwf },
            { "LibAFF4", GetProviderLibAFF4 },
            { "LibQcow", GetProviderLibQcow },
            { "MultiPartRaw", GetProviderMultiPartRaw },
            { "None", GetProviderRaw }
        }
#if NET6_0_OR_GREATER
        .ToImmutableDictionary(StringComparer.OrdinalIgnoreCase);
#else
        .AsReadOnly();
#endif

    public static bool DiscUtilsInitialized { get; } = InitializeDiscUtils();

    private static bool InitializeDiscUtils()
    {
        DiscUtils.Transports.SetupHelper.SetupTransports();
        DiscUtils.Containers.SetupHelper.SetupContainers();

        return true;
    }

    /// <summary>
    /// Creates an object, of a DevioServiceBase derived class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    /// <param name="ProviderType">One of known image libraries that can handle specified image file.</param>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public static DevioServiceBase GetService(string Imagefile, VirtualDiskAccess DiskAccess, ProviderType ProviderType)
        => GetService(Imagefile, DiskAccess, ProviderType, FakeMBR: false);

    /// <summary>
    /// Creates an object, of a DevioServiceBase derived class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    /// <param name="ProviderType">One of known image libraries that can handle specified image file.</param>
    /// <param name="FakeMBR">Controls whether to emulate a complete disk by building a fake MBR </param>
    /// <remarks>
    /// <para><see cref="ProviderType.None"/> always gives the file itself as a raw disk, and <see cref="ProviderType.DiscUtils"/>
    /// always gives the contents of the image.</para>
    /// <para>With <see cref="ProviderType.DiscUtils"/>, .vhd and .avhd files use the VhdAccess driver in
    /// <see cref="VirtualDiskAccess.ReadOnly"/> and <see cref="VirtualDiskAccess.ReadWriteOriginal"/> mode when it is running
    /// and <paramref name="FakeMBR"/> is false. Otherwise they use the DiscUtils library. An image that the driver cannot open
    /// is not tried with the library. Use <see cref="GetService(string, FileAccess, ProviderType)"/> to always use the library.</para>
    /// </remarks>
    /// <exception cref="NotSupportedException">The VhdAccess driver is not running, and writing to the image with the DiscUtils
    /// library instead has a risk of a system-wide deadlock, see <see cref="API.IsSingleThreadFileWriteCacheOS"/>.</exception>
    /// <exception cref="IOException">It cannot be determined whether the VhdAccess driver is running.</exception>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public static DevioServiceBase GetService(string Imagefile, VirtualDiskAccess DiskAccess, ProviderType ProviderType, bool FakeMBR)
        => GetService(Imagefile, DiskAccess, ProviderType, FakeMBR, IsVhdAccessLoaded, () => API.IsSingleThreadFileWriteCacheOS);

    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    internal static DevioServiceBase GetService(string Imagefile, VirtualDiskAccess DiskAccess, ProviderType ProviderType, bool FakeMBR, Func<bool> vhdAccessLoaded, Func<bool> writeCacheDeadlockRisk)
    {
        if (ProviderType == ProviderType.None && !FakeMBR)
        {
            return new DevioNoneService(Imagefile, DiskAccess);
        }
        else if (ProviderType == ProviderType.DiscUtils
            && !FakeMBR
            && DiskAccess is VirtualDiskAccess.ReadOnly or VirtualDiskAccess.ReadWriteOriginal
            && (Imagefile.EndsWith(".vhd", StringComparison.OrdinalIgnoreCase)
            || Imagefile.EndsWith(".avhd", StringComparison.OrdinalIgnoreCase)))
        {
            if (vhdAccessLoaded())
            {
                return new DevioNoneService($@"\\?\vhdaccess{NativeFileIO.GetNtPath(Imagefile)}", DiskAccess);
            }

            // The caller has not selected the library for writing. It would only be used because the driver is missing.
            if (DiskAccess == VirtualDiskAccess.ReadWriteOriginal && writeCacheDeadlockRisk())
            {
                throw new NotSupportedException($"Cannot open '{Imagefile}' in write-original mode, because the VhdAccess driver is not installed or not running. Without it, a system-wide write-cache deadlock could occur on this version of Windows. Start the driver or open the image in read-only mode.");
            }
        }

        if (ProviderType == ProviderType.DiscUtils
            && DiskAccess == VirtualDiskAccess.ReadWriteOverlay
            && writeCacheDeadlockRisk())
        {
            Trace.WriteLine($"Warning: Changes to '{Imagefile}' go to a differencing image through the file cache. A system-wide write-cache deadlock is known to occur on this version of Windows when this is done in write-original mode, and it has not been ruled out for differencing images.");
        }

        var Provider = GetProvider(Imagefile, DiskAccess, ProviderType)
            ?? throw new NotSupportedException($"Cannot open '{Imagefile}' with provider {ProviderType}");

        if (FakeMBR)
        {
            Provider = new DevioProviderWithFakeMBR(Provider);
        }

        var Service = new DevioDrvService(Provider, ownsProvider: true)
        {
            Description = $"Image file {Imagefile}"
        };

        return Service;
    }

    /// <summary>
    /// Creates an object, of a DevioServiceBase derived class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    /// <param name="ProviderType">One of known image libraries that can handle specified image file.</param>
    /// <remarks>
    /// This always uses the selected provider and never the VhdAccess driver. <see cref="ProviderType.None"/> gives the file
    /// itself as a raw disk, and <see cref="ProviderType.DiscUtils"/> gives the contents of the image. Applications that
    /// allow writing should consider <see cref="API.IsSingleThreadFileWriteCacheOS"/>.
    /// </remarks>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    public static DevioServiceBase GetService(string Imagefile, FileAccess DiskAccess, ProviderType ProviderType)
    {
        DevioServiceBase Service;

        switch (ProviderType)
        {
            case ProviderType.None:
                Service = new DevioNoneService(Imagefile, DiskAccess);

                break;

            default:
                var provider = GetProvider(Imagefile, DiskAccess, ProviderType)
                    ?? throw new NotSupportedException($"Cannot open '{Imagefile}' with provider {ProviderType}");

                Service = new DevioDrvService(provider, ownsProvider: true);

                break;
        }

        Service.Description = $"Image file {Imagefile}";

        return Service;
    }

    /// <summary>
    /// Checks whether the VhdAccess driver is running. Driver setup only includes it for some
    /// Windows versions and architectures. A driver that is installed but stopped counts as missing, and
    /// is not started here.
    /// </summary>
    /// <exception cref="IOException">The check failed for another reason than a missing driver.</exception>
    [SupportedOSPlatform(NativeConstants.SUPPORTED_WINDOWS_PLATFORM)]
    internal static bool IsVhdAccessLoaded()
    {
        // The driver creates this link when it starts. Looking it up does not open an image.
        var loaded = NativeFileIO.TestDosDevice("VhdAccess");

        if (!loaded)
        {
            Trace.WriteLine("VhdAccess driver is not loaded.");
        }

        return loaded;
    }

    public static FileAccess GetDirectFileAccessFlags(VirtualDiskAccess DiskAccess) => ((int)DiskAccess & (int)~FileAccess.ReadWrite) != 0
        ? throw new ArgumentException($"Unsupported VirtualDiskAccess flags For direct file access: {DiskAccess}", nameof(DiskAccess))
        : (FileAccess)DiskAccess;

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using DiscUtils library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    public static IDevioProvider GetProviderDiscUtils(string Imagefile, FileAccess DiskAccess)
        => GetProviderDiscUtils(Imagefile, GetDiscUtilsAccess(DiskAccess));

    private static VirtualDiskAccess GetDiscUtilsAccess(FileAccess diskAccess)
        => diskAccess switch
        {
            FileAccess.Read => VirtualDiskAccess.ReadOnly,
            FileAccess.ReadWrite => VirtualDiskAccess.ReadWriteOriginal,
            _ => throw new ArgumentException($"Unsupported DiskAccess for DiscUtils: {diskAccess}", nameof(diskAccess)),
        };

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using DiscUtils library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    public static IDevioProvider GetProviderDiscUtils(string Imagefile, VirtualDiskAccess DiskAccess)
        => OpenDiscUtils(Imagefile, DiskAccess, null);

    private static IDevioProvider OpenDiscUtils(string Imagefile, VirtualDiskAccess DiskAccess, uint? sectorSize)
    {
        var FileAccess = DiskAccess switch
        {
            VirtualDiskAccess.ReadOnly => System.IO.FileAccess.Read,
            VirtualDiskAccess.ReadWriteOriginal => System.IO.FileAccess.ReadWrite,
            VirtualDiskAccess.ReadWriteOverlay => System.IO.FileAccess.Read,
            _ => throw new ArgumentException($"Unsupported DiskAccess for DiscUtils: {DiskAccess}", nameof(DiskAccess)),
        };
        Trace.WriteLine($"Opening image {Imagefile}");

        var Disk = GetDiscUtilsVirtualDisk(Imagefile, FileAccess, ProviderType.DiscUtils);

        if (Disk is null)
        {
            var fs = new FileStream(Imagefile, FileMode.Open, FileAccess, FileShare.Read | FileShare.Delete, bufferSize: 1, useAsync: true);
            try
            {
                Disk = new DiscUtils.Dmg.Disk(fs, Ownership.Dispose);
            }
            catch
            {
                fs.Dispose();
            }
        }

        if (Disk is null)
        {
            throw new NotSupportedException($@"Image not recognized by DiscUtils.

Formats currently supported: {string.Join(", ", VirtualDiskManager.SupportedDiskTypes)}");
        }

        Trace.WriteLine($"Image type class: {Disk.DiskTypeInfo?.Name} ({Disk.DiskTypeInfo?.Variant})");

        var DisposableObjects = new List<IDisposable> { Disk };

        try
        {
            // The container's partition probe would use the very geometry the caller is overriding.
            if (!sectorSize.HasValue && Disk.IsPartitioned)
            {
                Trace.WriteLine($"Partition table class: {Disk.Partitions.GetType()}");
            }
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"Partition table error: {ex.JoinMessages()}");
        }

        try
        {
            Trace.WriteLine($"Image virtual size is {Disk.Capacity} bytes");

            var logicalSectorSize = sectorSize ?? (uint)(Disk.Geometry?.BytesPerSector ?? 512);
            Trace.WriteLine($"Image sector size is {logicalSectorSize} bytes");

            if (DiskAccess == VirtualDiskAccess.ReadWriteOverlay)
            {
                var DifferencingPath = Path.Combine(Path.GetDirectoryName(Imagefile) ?? "",
                    $"{Path.GetFileNameWithoutExtension(Imagefile)}_aimdiff{Path.GetExtension(Imagefile)}");

                Trace.WriteLine($"Using temporary overlay file '{DifferencingPath}'");

                for (; ; )
                {
                    try
                    {
                        VirtualDisk diffDisk;

                        if (File.Exists(DifferencingPath))
                        {
                            var existingPath = DifferencingPath;
                            var reuse = UseExistingDifferencingDisk(ref DifferencingPath);

                            if (reuse == true)
                            {
                                diffDisk = OpenDifferencingDisk(DifferencingPath, Imagefile);

                                Disk.Dispose();

                                Disk = diffDisk;

                                break;
                            }

                            if (DifferencingPath != existingPath)
                            {
                                // A decision about the previous file says nothing about this one.
                                continue;
                            }

                            if (reuse is null)
                            {
                                throw new IOException($"Differencing image '{DifferencingPath}' already exists and may contain changes from an earlier session. Move or rename it to create a new one.");
                            }

                            if (IsSameFile(DifferencingPath, Imagefile))
                            {
                                throw new IOException($"'{DifferencingPath}' is the original image and cannot be replaced.");
                            }

                            DeleteDifferencingDisk(DifferencingPath);
                        }

                        // This fails if someone else has created the file in the meantime, as long as it is opened by OpenDisk
                        // and not by another OpeningFile subscriber.
                        diffDisk = ProviderStorage.OpenDisk(() => Disk.CreateDifferencingDisk(DifferencingPath));

                        Disk.Dispose();

                        Disk = diffDisk;

                        break;
                    }
                    catch (Exception ex)
                    when (!ex.Enumerate().OfType<OperationCanceledException>().Any())
                    {
                        // Not in the exception filter, because a rejected file is still open when that runs.
                        if (!HandleDifferencingDiskCreationError(ex, ref DifferencingPath))
                        {
                            throw;
                        }
                    }
                }

                DisposableObjects.Add(Disk);
            }

            var DiskStream = Disk.Content;
            Trace.WriteLine($"Used size is {DiskStream.Length} bytes");

            if (DiskStream.CanWrite)
            {
                Trace.WriteLine("Read/write mode.");
            }
            else
            {
                Trace.WriteLine("Read-only mode.");
            }

            var provider = new DevioProviderFromStream(DiskStream, ownsStream: true)
            {
                CustomSectorSize = logicalSectorSize,
                StorageQuery = () => ProviderStorage.FromDisk(Disk)
            };

            provider.Disposed += (sender, e)
                => DisposableObjects.ForEach(obj => obj.Dispose());

            return provider;
        }
        catch (Exception ex)
        {
            DisposableObjects.ForEach(obj => obj.Dispose());

            throw new Exception($"Error opening {Imagefile}", ex);
        }
    }

    private static VirtualDisk OpenDifferencingDisk(string differencingPath, string parentPath)
    {
        VirtualDisk Open(FileAccess access)
            => ProviderStorage.OpenDisk(() => VirtualDisk.OpenDisk(differencingPath, access)
                ?? throw new InvalidDataException($"Failed to open existing diff image '{differencingPath}'"));

        // Some formats update the file as soon as it is opened for writing, so this needs to be known before that.
        using (var disk = Open(FileAccess.Read))
        {
            VerifyParent(disk.Layers.First(), differencingPath, parentPath);
        }

        return Open(FileAccess.ReadWrite);
    }

    /// <summary>
    /// Verifies that the file that DiscUtils has opened as immediate parent is the requested image. An identifier
    /// is not enough, because copies of an image have the same one. A path is not enough, because the image
    /// that it leads to can have been replaced.
    /// </summary>
    private static void VerifyParent(VirtualDiskLayer differencing, string differencingPath, string parentPath)
    {
        if (!differencing.NeedsParent)
        {
            throw new InvalidDataException($"'{differencingPath}' is not a differencing image.");
        }

        // DiscUtils also uses the first location that exists.
        var locator = differencing.RelativeFileLocator!;
        var actualParent = locator.GetFullPath(differencing.GetParentLocations().First(locator.Exists));

        if (!IsSameFile(actualParent, parentPath))
        {
            throw new InvalidDataException($"The parent of differencing image '{differencingPath}' is '{actualParent}' and not '{parentPath}'.");
        }

        switch (differencing)
        {
            case DiscUtils.Vhd.DiskImageFile:
            case DiscUtils.Vhdx.DiskImageFile:
                // DiscUtils has compared the identifiers when it opened the parent.
                break;

            case DiscUtils.Vmdk.DiskImageFile:
                if (GetVmdkContentId(differencingPath, "parentCID") is not { } parentId
                    || parentId != GetVmdkContentId(actualParent, "CID"))
                {
                    throw new InvalidDataException($"'{actualParent}' has been changed or replaced after differencing image '{differencingPath}' was created.");
                }

                break;

            default:
                throw new NotSupportedException($"Cannot verify the parent of differencing image '{differencingPath}'.");
        }
    }

    private static bool IsSameFile(string path1, string path2)
    {
        if (string.Equals(Path.GetFullPath(path1), Path.GetFullPath(path2), StringComparison.Ordinal))
        {
            return true;
        }

        if (!RuntimeInformation.IsOSPlatform(OSPlatform.Windows))
        {
            return false;
        }

        // Identifiers can be reused when a file is deleted, so both files need to be open at the same time.
        using var file1 = new FileStream(path1, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        using var file2 = new FileStream(path2, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        var id1 = NativeFileIO.ByHandleFileInformation.FromHandle(file1.SafeFileHandle);
        var id2 = NativeFileIO.ByHandleFileInformation.FromHandle(file2.SafeFileHandle);

        return id1.FileIndexAndSequence != 0
            && id1.FileIndexAndSequence == id2.FileIndexAndSequence
            && id1.VolumeSerialNumber == id2.VolumeSerialNumber;
    }

    /// <summary>
    /// Reads a content identifier from a VMDK descriptor. DiscUtils neither compares these nor makes them available.
    /// </summary>
    private static uint? GetVmdkContentId(string path, string name)
    {
        using var file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        using var binary = new BinaryReader(file);
        Stream descriptor = file;

        // "KDMV" starts a sparse extent with an embedded descriptor. Other files are the descriptor itself.
        if (file.Length >= 512 && binary.ReadUInt32() == 0x564D444B)
        {
            file.Position = 28;
            var offset = binary.ReadInt64() * 512;
            var length = binary.ReadInt64() * 512;
            descriptor = new SubStream(file, offset, length);
        }

        descriptor.Position = 0;
        using var reader = new StreamReader(descriptor);

        while (reader.ReadLine() is { } line)
        {
            var parts = line.Split('=');

            if (parts.Length == 2
                && parts[0].Trim().Equals(name, StringComparison.OrdinalIgnoreCase)
                && uint.TryParse(parts[1].Trim(), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out var id))
            {
                return id;
            }
        }

        return null;
    }

    private static void DeleteDifferencingDisk(string path)
    {
        // For ESX images, DiscUtils creates a descriptor and a separate data file with this name.
        var dataFile = $"{Path.GetFileNameWithoutExtension(path)}-delta.vmdk";
        var dataPath = Path.Combine(Path.GetDirectoryName(path) ?? "", dataFile);

        if (Path.GetExtension(path).Equals(".vmdk", StringComparison.OrdinalIgnoreCase)
            && File.Exists(dataPath)
            && IsVmdkDataFile(path, dataFile))
        {
            File.Delete(dataPath);
        }

        File.Delete(path);
    }

    private static bool IsVmdkDataFile(string descriptorPath, string dataFile)
    {
        try
        {
            using var image = new DiscUtils.Vmdk.DiskImageFile(descriptorPath, FileAccess.Read);
            return image.ExtentPaths.Contains(dataFile, StringComparer.OrdinalIgnoreCase);
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"'{descriptorPath}' is not a VMDK descriptor: {ex.Message}");
            return false;
        }
    }

    public class PathExceptionEventArgs : EventArgs
    {
        public Exception? Exception { get; set; }

        public string? Path { get; set; }

        public bool Handled { get; set; }
    }

    /// <summary>
    /// Raised when a differencing image cannot be opened or created in
    /// <see cref="VirtualDiskAccess.ReadWriteOverlay"/> mode. This includes an existing file when no handler of
    /// <see cref="UseExistingDifferencingDiskUserRequest"/> has decided about it, and one that does not belong to
    /// the requested image. Such files are not changed. Set <see cref="PathExceptionEventArgs.Handled"/> to try
    /// again, usually with another <see cref="PathExceptionEventArgs.Path"/>. A handler can also throw
    /// <see cref="OperationCanceledException"/> to cancel.
    /// </summary>
    public static event EventHandler<PathExceptionEventArgs>? DifferencingDiskCreationError;

    private static bool HandleDifferencingDiskCreationError(Exception ex, ref string differencingPath)
    {
        var e = new PathExceptionEventArgs
        {
            Exception = ex,
            Path = differencingPath
        };

        DifferencingDiskCreationError?.Invoke(null, e);

        differencingPath = e.Path;

        return e.Handled;
    }

    public class PathRequestEventArgs : EventArgs
    {
        private bool? response;

        /// <summary>
        /// Path to the existing file. Can be changed to use another file. A new file is created if nothing exists
        /// at that path, and this does not need a <see cref="Response"/>.
        /// </summary>
        public string? Path { get; set; }

        /// <summary>
        /// Set to true to open the file at <see cref="Path"/> and keep the changes in it. It needs to be a differencing
        /// image with the requested image as immediate parent. Set to false to delete the file and create a new one.
        /// </summary>
        /// <remarks>
        /// <para>The value is false until it is set, but this does not count as a decision. An existing file is only deleted
        /// if a handler has set this property to false. Earlier versions also deleted it when no handler had set it.</para>
        /// <para>A file is only used if its parent is the requested image and the identifiers match. This does not show that
        /// the contents of the parent are unchanged, see <see cref="UseExistingDifferencingDiskUserRequest"/>.</para>
        /// </remarks>
        public bool Response
        {
            get => response ?? false;
            set => response = value;
        }

        /// <summary>The value that handlers have set for <see cref="Response"/>, or null if none of them has.</summary>
        internal bool? Decision => response;
    }

    /// <summary>
    /// Raised in <see cref="VirtualDiskAccess.ReadWriteOverlay"/> mode when the differencing image already exists.
    /// A handler decides whether the file is used or replaced by setting <see cref="PathRequestEventArgs.Response"/>,
    /// or selects another path. It is asked again if it selects another existing file without setting the response to
    /// true. It can throw <see cref="OperationCanceledException"/> to cancel. The file is kept and the operation fails
    /// if there is no handler, or if no handler decides.
    /// </summary>
    /// <remarks>
    /// <para>With more than one handler, the last one that sets a value decides.</para>
    /// <para>A differencing image only has the changes. The original image, and any images that it depends on itself, must
    /// stay unchanged for as long as the differencing image is needed. Otherwise the contents can be wrong without any
    /// error, because changes to these images are only detected in some cases.</para>
    /// </remarks>
    public static event EventHandler<PathRequestEventArgs>? UseExistingDifferencingDiskUserRequest;

    private static bool? UseExistingDifferencingDisk(ref string differencingPath)
    {
        var e = new PathRequestEventArgs
        {
            Path = differencingPath
        };

        UseExistingDifferencingDiskUserRequest?.Invoke(null, e);

        differencingPath = e.Path;

        return e.Decision;
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified set of multi-part raw image files.
    /// </summary>
    /// <param name="Imagefile">First part image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    public static IDevioProvider GetProviderMultiPartRaw(string Imagefile, VirtualDiskAccess DiskAccess)
        => GetProviderMultiPartRaw(Imagefile, GetDirectFileAccessFlags(DiskAccess));

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified set of multi-part raw image files.
    /// </summary>
    /// <param name="Imagefile">First part image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    public static IDevioProvider GetProviderMultiPartRaw(string Imagefile, FileAccess DiskAccess)
        => GetProviderMultiPartRaw(Imagefile, DiskAccess, FileShare.Read | FileShare.Delete);

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified set of multi-part raw image files.
    /// </summary>
    /// <param name="Imagefile">First part image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    /// <param name="ShareMode"></param>
    public static IDevioProvider GetProviderMultiPartRaw(string Imagefile, FileAccess DiskAccess, FileShare ShareMode)
        => OpenMultiPartRaw(Imagefile, DiskAccess, ShareMode, NativeStruct.GetSectorSizeFromFileName(Imagefile));

    private static IDevioProvider OpenMultiPartRaw(string imageFile, FileAccess access, FileShare share, uint sectorSize)
    {
        var parts = new MultiPartFileStream(imageFile, access, share);
        parts.SealMembers();
        return new DevioProviderFromStream(parts, ownsStream: true) { CustomSectorSize = sectorSize };
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using libqcow library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    public static IDevioProvider GetProviderLibQcow(string Imagefile, VirtualDiskAccess DiskAccess)
    {
        var FileAccess = DiskAccess switch
        {
            VirtualDiskAccess.ReadOnly => System.IO.FileAccess.Read,
            VirtualDiskAccess.ReadWriteOverlay => System.IO.FileAccess.ReadWrite,
            _ => throw new ArgumentException($"Unsupported VirtualDiskAccess for libqcow: {DiskAccess}", nameof(DiskAccess)),
        };

        return GetProviderLibQcow(Imagefile, FileAccess);
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using libqcow library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    public static IDevioProvider GetProviderLibQcow(string Imagefile, FileAccess DiskAccess)
        => GetProviderLibQcow(Imagefile, DiskAccess, DevioProviderLibQcow.DefaultSectorSize);

    private static IDevioProvider GetProviderLibQcow(string Imagefile, FileAccess DiskAccess, uint sectorSize)
    {
        var flags = 0;

        if (DiskAccess.HasFlag(FileAccess.Read))
        {
            flags |= DevioProviderLibQcow.AccessFlagsRead;
        }

        if (DiskAccess.HasFlag(FileAccess.Write))
        {
            flags |= DevioProviderLibQcow.AccessFlagsWrite;
        }

        return new DevioProviderLibQcow(Imagefile, flags, sectorSize);
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using libewf library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    public static IDevioProvider GetProviderLibEwf(string Imagefile, VirtualDiskAccess DiskAccess)
    {
        var FileAccess = DiskAccess switch
        {
            VirtualDiskAccess.ReadOnly => System.IO.FileAccess.Read,
            VirtualDiskAccess.ReadWriteOverlay => System.IO.FileAccess.ReadWrite,
            _ => throw new ArgumentException($"Unsupported VirtualDiskAccess for libewf: {DiskAccess}", nameof(DiskAccess)),
        };

        return GetProviderLibEwf(Imagefile, FileAccess);
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using libewf library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Read or read/write access to image file and virtual disk device.</param>
    public static IDevioProvider GetProviderLibEwf(string Imagefile, FileAccess DiskAccess)
        => GetProviderLibEwf(Imagefile, DiskAccess, null);

    private static IDevioProvider GetProviderLibEwf(string Imagefile, FileAccess DiskAccess, uint? sectorSize)
    {
        var flags = 0;

        if (DiskAccess.HasFlag(FileAccess.Read))
        {
            flags |= DevioProviderLibEwf.AccessFlagsRead;
        }

        if (DiskAccess.HasFlag(FileAccess.Write))
        {
            flags |= DevioProviderLibEwf.AccessFlagsWrite;
        }

        return new DevioProviderLibEwf(Imagefile, flags, sectorSize);
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using libaff4 library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Only read access to image file supported.</param>
    public static IDevioProvider GetProviderLibAFF4(string Imagefile, VirtualDiskAccess DiskAccess)
    {
        switch (DiskAccess)
        {
            case VirtualDiskAccess.ReadOnly:
                break;

            default:
                throw new IOException("Only read-only mode supported with libaff4");
        }

        return GetProviderLibAFF4(Imagefile, 0);
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using libaff4 library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    /// <param name="DiskAccess">Only read access supported.</param>
    public static IDevioProvider GetProviderLibAFF4(string Imagefile, FileAccess DiskAccess)
        => OpenLibAFF4(Imagefile, DiskAccess, null);

    private static IDevioProvider OpenLibAFF4(string imageFile, FileAccess access, uint? sectorSize)
        => access.HasFlag(FileAccess.Write)
            ? throw new IOException("Only read-only mode supported with libaff4")
            : OpenLibAFF4(imageFile, index: 0, sectorSize);

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using libaff4 library.
    /// </summary>
    /// <param name="Imagefile">Image file.</param>
    public static IDevioProvider[] GetProviderLibAFF4(string Imagefile)
    {
        var number_of_images = (int)DevioProviderLibAFF4.getimagecount(Imagefile);

        var providers = new IDevioProvider[number_of_images];

        try
        {
            for (int i = 0, loopTo = number_of_images - 1; i <= loopTo; i++)
            {
                providers[i] = GetProviderLibAFF4(Imagefile, i);
            }
        }
        catch (Exception ex)
        {
            Array.ForEach(providers, p => p?.Dispose());

            throw new Exception("Error in libaff4.dll", ex);
        }

        return providers;
    }

    /// <summary>
    /// Creates an object, of an IDevioProvider implementing class, to support devio proxy server end
    /// for servicing I/O requests to a specified image file using libaff4 library.
    /// </summary>
    /// <param name="containerfile">Container file containing image to mount.</param>
    /// <param name="index">Index of image to mount within container file.</param>
    public static IDevioProvider GetProviderLibAFF4(string containerfile, int index)
        => OpenLibAFF4(containerfile, index, null);

    private static IDevioProvider OpenLibAFF4(string containerfile, int index, uint? sectorSize)
        => new DevioProviderLibAFF4(string.Concat(Path.GetFullPath(containerfile), ContainerIndexSeparator, index.ToString()))
        {
            SectorSizeOverride = sectorSize
        };

    private const string ContainerIndexSeparator = ":::";

    public static VirtualDisk GetDiscUtilsVirtualDisk(string imagepath, FileAccess access)
    {
        if (RuntimeInformation.IsOSPlatform(OSPlatform.Windows)
            && (imagepath.StartsWith(@"\\?\", StringComparison.Ordinal)
            || imagepath.StartsWith(@"\\.\", StringComparison.Ordinal))
            && !NativeStruct.HasExtension(imagepath))
        {
            // Retain the stream-based fallback when the native geometry query is unavailable.
            return new DiskDevice(imagepath, access).OpenPhysicalDiskAsDiscUtilsDisk(Ownership.Dispose, allowDetection: true);
        }

        var provider = GetProviderTypeFromFileName(imagepath);

        return GetDiscUtilsVirtualDisk(imagepath, access, provider);
    }

    public static Stream OpenImageAsStream(string imageFile)
        => OpenImageAsStream(imageFile, FileAccess.Read);

    public static Stream OpenImageAsStream(string imageFile, FileAccess access)
    {
        if (imageFile.Contains("://"))
        {
            if (!DiscUtilsInitialized)
            {
                Trace.WriteLine("DiscUtils not available!");
            }

            var provider = GetProviderDiscUtils(imageFile, access)
                ?? throw new NotSupportedException($"Cannot open '{imageFile}' with provider DiscUtils");

            Trace.WriteLine($"Image '{imageFile}' sector size: {provider.SectorSize}");
            return new DevioDirectStream(provider, ownsProvider: true);
        }

        switch (Path.GetExtension(imageFile).ToLowerInvariant())
        {
            case ".vhd":
            case ".avhd":
            case ".vdi":
            case ".vmdk":
            case ".vhdx":
            case ".avhdx":
            case ".dmg":
                {
                    if (!DiscUtilsInitialized)
                    {
                        Trace.WriteLine("DiscUtils not available!");
                    }

                    var provider = GetProviderDiscUtils(imageFile, access)
                        ?? throw new NotSupportedException($"Cannot open '{imageFile}' with provider DiscUtils");

                    Trace.WriteLine($"Image '{imageFile}' sector size: {provider.SectorSize}");
                    return new DevioDirectStream(provider, ownsProvider: true);
                }

            case ".000":
                return File.Exists(Path.ChangeExtension(imageFile, ".001"))
                    ? new DevioDirectStream(GetProviderMultiPartRaw(imageFile, access), ownsProvider: true)
                    : new FileStream(imageFile, FileMode.Open, access, FileShare.Read | FileShare.Delete);

            case ".001":
                return File.Exists(Path.ChangeExtension(imageFile, ".002"))
                    ? new DevioDirectStream(GetProviderMultiPartRaw(imageFile, access), ownsProvider: true)
                    : new FileStream(imageFile, FileMode.Open, access, FileShare.Read | FileShare.Delete);

            case ".raw":
            case ".dd":
            case ".img":
            case ".ima":
            case ".iso":
            case ".bin":
            case ".nrg":
                return new FileStream(imageFile, FileMode.Open, access, FileShare.Read | FileShare.Delete);

            case ".e01":
            case ".aff":
            case ".ex01":
            case ".s01":
            case ".lx01":
                {
                    if (!Console.IsErrorRedirected)
                    {
                        DevioProviderLibEwf.SetNotificationFile(ConsoleSupport.GetConsoleOutputDeviceName());
                    }

                    var provider = GetProviderLibEwf(imageFile, access);
                    Console.WriteLine($"Image '{imageFile}' sector size: {provider.SectorSize}");
                    return new DevioDirectStream(provider, ownsProvider: true);
                }

            case ".qcow":
            case ".qcow2":
            case ".qcow2c":
                {
                    if (!Console.IsErrorRedirected)
                    {
                        DevioProviderLibQcow.SetNotificationFile(ConsoleSupport.GetConsoleOutputDeviceName());
                    }

                    var provider = GetProviderLibQcow(imageFile, access);
                    Console.WriteLine($"Image '{imageFile}' sector size: {provider.SectorSize}");
                    return new DevioDirectStream(provider, ownsProvider: true);
                }

            case ".aff4":
                {
                    var provider = GetProviderLibAFF4(imageFile, access);
                    Console.WriteLine($"Image '{imageFile}' sector size: {provider.SectorSize}");
                    return new DevioDirectStream(provider, ownsProvider: true);
                }

            default:
                if (RuntimeInformation.IsOSPlatform(OSPlatform.Windows)
                    && (imageFile.StartsWith(@"\\?\", StringComparison.Ordinal)
                    || imageFile.StartsWith(@"\\.\", StringComparison.Ordinal)))
                {
                    var disk = new DiskDevice(imageFile, access);
                    var sector_size = (disk.Geometry?.BytesPerSector) ?? 512;
                    Console.WriteLine($"Physical disk '{imageFile}' sector size: {sector_size}");
                    var diskStream = disk.GetRawDiskStream();
                    diskStream.Disposed += (sender, e) => disk.Dispose();
                    return diskStream;
                }
                else
                {
                    Console.WriteLine($"Unknown image file extension '{imageFile}', using raw device data.");
                    return new FileStream(imageFile, FileMode.Open, access, FileShare.Read | FileShare.Delete);
                }
        }
    }

    public static ProviderType GetProviderTypeFromFileName(string imageFile)
    {
        if (imageFile.Contains("://"))
        {
            return ProviderType.DiscUtils;
        }

        return Path.GetExtension(imageFile).ToLowerInvariant() switch
        {
            ".vmdk" when imageFile.EndsWith("-flat.vmdk", StringComparison.OrdinalIgnoreCase) => ProviderType.None,
            ".vhd" or ".avhd" or ".vdi" or ".vmdk" or ".vhdx" or ".avhdx" or ".dmg" or ".ova" => ProviderType.DiscUtils,
            ".000" when File.Exists(Path.ChangeExtension(imageFile, ".001")) => ProviderType.MultiPartRaw,
            ".001" when File.Exists(Path.ChangeExtension(imageFile, ".002")) => ProviderType.MultiPartRaw,
            ".e01" or ".aff" or ".ex01" or ".s01" or ".lx01" => ProviderType.LibEwf,
            ".qcow" or ".qcow2" or ".qcow2c" => ProviderType.LibQcow,
            ".aff4" => ProviderType.LibAFF4,
            _ => ProviderType.None,
        };
    }
}