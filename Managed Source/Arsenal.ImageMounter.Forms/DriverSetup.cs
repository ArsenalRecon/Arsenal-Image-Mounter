//  
//  Copyright (c) 2012-2026, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
//  This source code and API are available under the terms of the Affero General Public
//  License v3.
// 
//  Please see LICENSE.txt for full license terms, including the availability of
//  proprietary exceptions.
//  Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/
// 

using Arsenal.ImageMounter.Data;
using Arsenal.ImageMounter.Extensions;
using Arsenal.ImageMounter.IO.Native;
using LTRData.Extensions.Buffers;
using LTRData.Extensions.Formatting;
using LTRData.Extensions.Split;
using Microsoft.Win32;
using System;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.ServiceProcess;
using System.Text;
using System.Threading;
using System.Windows.Forms;

#pragma warning disable IDE0079 // Remove unnecessary suppression
// #pragma warning disable IDE0057 // Use range operator

namespace Arsenal.ImageMounter;

/// <summary>
/// Routines for installing or uninstalling Arsenal Image Mounter kernel level
/// modules.
/// </summary>
public static class DriverSetup
{
    /// <summary>
    /// Returns version of driver located inside a setup zip archive.
    /// </summary>
    /// <param name="zipFile">ZipFile object with setup files</param>
    public static Version GetDriverVersionFromZipArchive(ZipArchive zipFile)
    {
        var path1 = $"{API.Kernel}\\x86\\phdskmnt.sys";
        var path2 = $"{API.Kernel}/x86/phdskmnt.sys";
        var entry = zipFile.Entries.FirstOrDefault(e => e.FullName.Equals(path1, StringComparison.OrdinalIgnoreCase)
                                                        || e.FullName.Equals(path2, StringComparison.OrdinalIgnoreCase))
            ?? throw new KeyNotFoundException($"Driver file phdskmnt.sys for {API.Kernel} missing in zip archive.");

        using var versionFile = entry.Open();

        return NativePE.GetFixedFileVerInfo(versionFile)?.FileVersion
            ?? throw new InvalidOperationException($"Corrupt or invalid driver file phdskmnt.sys for {API.Kernel} in zip archive.");
    }

    /// <summary>
    /// Installs Arsenal Image Mounter driver components from a zip archive.
    /// This routine automatically selects the correct driver version for
    /// current version of Windows.
    /// </summary>
    /// <param name="ownerWindow">This needs to be a valid handle to a Win32
    /// window that will be parent to dialog boxes etc shown by setup API. In
    /// console Applications, you could call
    /// NativeFileIO.Win32API.GetConsoleWindow() to get a window handle to the
    /// console window.</param>
    /// <param name="zipFile">An System.IO.Compression.ZipArchive opened for reading that
    /// contains setup source files. Directory layout in zip file needs to be
    /// like in DriverSetup.zip found in DriverSetup directory in repository,
    /// that is, one subdirectory for each kernel version followed by one
    /// subdirectory for each architecture.</param>
    public static void InstallFromZipArchive(IWin32Window ownerWindow, ZipArchive zipFile)
    {
        var origdir = Environment.CurrentDirectory;

        var temppath = Path.Combine(Path.GetTempPath(), "ArsenalImageMounter-DriverSetup");

        Trace.WriteLine($"Using temp path: {temppath}");

        if (Directory.Exists(temppath))
        {
            Directory.Delete(temppath, recursive: true);
        }

        Directory.CreateDirectory(temppath);
        zipFile.ExtractToDirectory(temppath);
        Install(ownerWindow, temppath);

        Environment.CurrentDirectory = origdir;

        if (!API.HasStorPort)
        {
            return;
        }

        new Thread(() =>
        {
            try
            {
                var stopwatch = Stopwatch.StartNew();
                while (Directory.Exists(temppath))
                {
                    try
                    {
                        Directory.Delete(temppath, recursive: true);
                    }
                    catch (IOException ex) when (stopwatch.Elapsed.TotalMinutes < 15.0)
                    {
                        Trace.WriteLine($"I/O Error removing temporary directory: {ex.JoinMessages()}");
                        Thread.Sleep(TimeSpan.FromSeconds(10.0));
                    }
                }
            }
            catch (Exception ex)
            {
                Trace.WriteLine($"Error removing temporary directory: {ex.JoinMessages()}");
            }
        }).Start();
    }

    /// <summary>
    /// Returns version of driver located inside a setup zip archive.
    /// </summary>
    /// <param name="zipStream">Stream containing a zip archive with setup files</param>
    public static Version GetDriverVersionFromZipStream(Stream zipStream) =>
        GetDriverVersionFromZipArchive(new ZipArchive(zipStream, 0));

    /// <summary>
    /// Installs Arsenal Image Mounter driver components from a zip archive.
    /// This routine automatically selects the correct driver version for
    /// current version of Windows.
    /// </summary>
    /// <param name="ownerWindow">This needs to be a valid handle to a Win32
    /// window that will be parent to dialog boxes etc shown by setup API. In
    /// console Applications, you could call
    /// NativeFileIO.Win32API.GetConsoleWindow() to get a window handle to the
    /// console window.</param>
    /// <param name="zipStream">A stream opened for reading a zip file
    /// containing setup source files. Directory layout in zip file needs to be
    /// like in DriverSetup.zip found in DriverSetup directory in repository,
    /// that is, one subdirectory for each kernel version followed by one
    /// subdirectory for each architecture.</param>
    public static void InstallFromZipStream(IWin32Window ownerWindow, Stream zipStream) =>
        InstallFromZipArchive(ownerWindow, new ZipArchive(zipStream, 0));

    /// <summary>
    /// Returns version of driver located in setup files directory.
    /// </summary>
    /// <param name="setupRoot">Root directory of setup files.</param>
    public static Version GetSetupFileDriverVersion(string setupRoot) =>
        GetSetupFileDriverVersion(new CachedIniFile(Path.Combine(setupRoot, API.Kernel, "phdskmnt.inf"), Encoding.ASCII));

    /// <summary>
    /// Returns version of driver located in setup files directory.
    /// </summary>
    /// <param name="infFile">.inf file used to identify version of driver.</param>
    public static Version GetSetupFileDriverVersion(CachedIniFile infFile) =>
#if NETSTANDARD2_1_OR_GREATER || NETCOREAPP
        Version.Parse(GetInfFileVersionTag(infFile).AsSpan().TokenEnumReverse(',').First());
#else
        Version.Parse(GetInfFileVersionTag(infFile).AsSpan().TokenEnumReverse(',').First().ToString());
#endif

    private static string GetInfFileVersionTag(CachedIniFile infFile)
        => infFile["Version"]?["DriverVer"]
        ?? throw new InvalidDataException("Invalid .inf file: Missing Version/DriverVer tag");

    /// <summary>
    /// Installs Arsenal Image Mounter driver components from specified source
    /// path. This routine automatically selects the correct driver version for
    /// current version of Windows.
    /// </summary>
    /// <param name="ownerWindow">This needs to be a valid handle to a Win32
    /// window that will be parent to dialog boxes etc shown by setup API. In
    /// console Applications, you could call
    /// NativeFileIO.Win32API.GetConsoleWindow() to get a window handle to the
    /// console window.</param>
    /// <param name="setupsource">Directory with setup files. Directory layout
    /// at this path needs to be like in DriverSetup.7z found in DriverSetup
    /// directory in repository, that is, one subdirectory for each kernel
    /// version followed by one subdirectory for each architecture.</param>
    public static void Install(IWin32Window ownerWindow, string setupsource)
    {
        CheckCompatibility(ownerWindow);
        if (API.HasStorPort)
        {
            InstallStorPortDriver(ownerWindow, setupsource);
        }
        else
        {
            InstallScsiPortDriver(ownerWindow, setupsource);
        }

        StartInstalledServices();
    }

    private static readonly ImmutableArray<string> startServices = ["vhdaccess", "deviodrv", "deviosvc", "awealloc"];

    private static void StartInstalledServices()
    {
        foreach (var service_name in startServices)
        {
            try
            {
                using var service = new ServiceController(service_name);

                switch (service.Status)
                {
                    case ServiceControllerStatus.Stopped:
                    case ServiceControllerStatus.Paused:
                        service.Start();
                        service.WaitForStatus(ServiceControllerStatus.Running);
                        Trace.WriteLine($"Successfully loaded driver '{service_name}'");
                        break;
                    case ServiceControllerStatus.Running:
                        Trace.WriteLine($"Driver '{service_name}' is already loaded.");
                        break;
                    default:
                        Trace.WriteLine($"Driver '{service_name}' is '{service.Status}' and cannot be loaded at this time.");
                        break;
                }
            }
            catch
            {
                Trace.WriteLine($"Warning: Failed to open service controller for driver '{service_name}'. Driver not loaded.");
            }
        }
    }

    /// <summary>
    /// Removes Arsenal Image Mounter device objects and driver components.
    /// </summary>
    public static void Uninstall(IWin32Window ownerWindow)
    {
        CheckCompatibility(ownerWindow);
        RemoveDevices(ownerWindow);
        RemoveDriver();
    }

    /// <summary>
    /// Installs Arsenal Image Mounter driver components from specified source
    /// path. This routine installs the StorPort version of the driver, for use
    /// on Windows Server 2003 or later.
    /// </summary>
    /// <param name="ownerWindow">This needs to be a valid handle to a Win32
    /// window that will be parent to dialog boxes etc shown by setup API. In
    /// console Applications, you could call
    /// NativeFileIO.Win32API.GetConsoleWindow() to get a window handle to the
    /// console window.</param>
    /// <param name="setupsource">Directory with setup files. Directory layout
    /// at this path needs to be like in DriverSetup.7z found in DriverSetup
    /// directory in repository, that is, one subdirectory for each kernel
    /// version followed by one subdirectory for each architecture.</param>
    internal static void InstallStorPortDriver(IWin32Window ownerWindow, string setupsource)
    {
        try
        {
            RemoveDevices(ownerWindow);
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"Error removing existing device nodes. This will be ignored and driver update operation will continue anyway. Exception: {ex.JoinMessages()}");
        }

        var infPath = Path.Combine(setupsource, API.Kernel, "phdskmnt.inf");

        NativeFileIO.CreateRootPnPDevice(ownerWindow.Handle, infPath, @"root\phdskmnt", ForceReplaceExistingDrivers: false, out var reboot_required);

        if (!reboot_required)
        {
            if (Registry.GetValue(@"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Session Manager", "PendingFileRenameOperations", null) is string[] array)
            {
                array = [.. from p in array
                         where p != null && p.Length > 4
                         select p[4..] into p
                         where File.Exists(p)
                         select FileVersionInfo.GetVersionInfo(p)?.OriginalFilename ?? Path.GetFileName(p)];

                Trace.WriteLine($"Pending file replace operations: '{string.Join("', '", array)}'");

                var pending_install_file = (from item in CachedIniFile.EnumerateFileSectionValuePairs(infPath, "PhysicalDiskMounterDevice.Services")
                                            where "AddService".Equals(item.Key, StringComparison.OrdinalIgnoreCase)
                                            select $"{item.Value.AsMemory().TokenEnum(',').First()}.sys").FirstOrDefault(installfile => array.Contains(installfile, StringComparer.OrdinalIgnoreCase));

                if (pending_install_file != null)
                {
                    Trace.WriteLine($"Detected pending file replace operation for '{pending_install_file}'. Requesting reboot.");
                    reboot_required = true;
                }
            }
        }

        if (reboot_required &&
            MessageBox.Show(ownerWindow, "You need to restart your computer to finish driver setup. Do you want to restart now?", "Arsenal Image Mounter", MessageBoxButtons.OKCancel, MessageBoxIcon.Asterisk, MessageBoxDefaultButton.Button2) == DialogResult.OK)
        {
            try
            {
                NativeFileIO.ShutdownSystem(ShutdownFlags.Reboot, ShutdownReasons.ReasonFlagPlanned);
                Environment.Exit(0);
            }
            catch (Exception ex)
            {
                Trace.WriteLine(ex.ToString());
                MessageBox.Show(ownerWindow, $"Reboot failed: {ex.JoinMessages()}", "Arsenal Image Mounter", MessageBoxButtons.OK, MessageBoxIcon.Hand);
            }
        }
    }

    /// <summary>
    /// Removes all plug-and-play device objects owned by Arsenal Image Mounter
    /// driver, in preparation for uninstalling the driver at later time.
    /// </summary>
    /// <param name="ownerWindow">This needs to be a valid handle to a Win32
    /// window that will be parent to dialog boxes etc shown by setup API. In
    /// console Applications, you could call
    /// NativeFileIO.Win32API.GetConsoleWindow() to get a window handle to the
    /// console window.</param>
    internal static void RemoveDevices(IWin32Window ownerWindow)
    {
        if (!NativeFileIO.EnumerateDeviceInstancesForService("phdskmnt", out var hwinstances, out _)
            || hwinstances is null)
        {
            return;
        }

        foreach (var hwinstance in hwinstances)
        {
            NativeFileIO.RemovePnPDevice(hwid: hwinstance.ToString(), OwnerWindow: ownerWindow.Handle);
        }
    }

    /// <summary>
    /// Installs Arsenal Image Mounter driver components from specified source
    /// path. This routine installs the ScsiPort version of the driver, for use
    /// on Windows XP or earlier.
    /// </summary>
    /// <param name="ownerWindow">This needs to be a valid handle to a Win32
    /// window that will be parent to dialog boxes etc shown by setup API. In
    /// console Applications, you could call
    /// NativeFileIO.Win32API.GetConsoleWindow() to get a window handle to the
    /// console window.</param>
    /// <param name="setupsource">Directory with setup files. Directory layout
    /// at this path needs to be like in DriverSetup.7z found in DriverSetup
    /// directory in repository, that is, one subdirectory for each kernel
    /// version followed by one subdirectory for each architecture.</param>
    internal static void InstallScsiPortDriver(IWin32Window ownerWindow, string setupsource)
    {
        Trace.WriteLine($"Pre-installed controller inf: '{NativeFileIO.SetupCopyOEMInf(Path.Combine(setupsource, "CtlUnit", "ctlunit.inf"), NoOverwrite: false)}'");
        Directory.SetCurrentDirectory(setupsource);
        NativeFileIO.UnsafeNativeMethods.SetupSetNonInteractiveMode(state: false);
        NativeFileIO.RunDLLInstallHinfSection(InfPath: Path.Combine(".", API.Kernel, "phdskmnt.inf"), OwnerWindow: ownerWindow.Handle, InfSection: "DefaultInstall".AsSpan());
        using (var scm = new ServiceController("phdskmnt"))
        {
            while (scm.Status != ServiceControllerStatus.Running)
            {
                scm.Start();
                scm.WaitForStatus(ServiceControllerStatus.Running, TimeSpan.FromSeconds(3.0));
            }
        }

        var thread = new Thread(NativeFileIO.ScanForHardwareChanges);
        thread.Start();
        thread.Join();
    }

    private static readonly ImmutableArray<string> removeDrivers = ["phdskmnt", "aimwrfltr", "awealloc", "deviodrv", "VhdAccess"];
    private static readonly ImmutableArray<string> removeServices = ["deviosvc"];
    private static readonly string sysDir = Environment.GetFolderPath(Environment.SpecialFolder.System, Environment.SpecialFolderOption.DoNotVerify);

    /// <summary>
    /// Removes Arsenal Image Mounter driver components.
    /// </summary>
    internal static void RemoveDriver()
    {
        using (var scm = NativeFileIO.UnsafeNativeMethods.OpenSCManagerW(0, 0, 983103))
        {
            if (scm.IsInvalid)
            {
                throw new Win32Exception("OpenSCManager");
            }

            for (var i = 0; i < removeDrivers.Length; i++)
            {
                RemoveService(scm, removeDrivers[i]);
            }

            for (var i = 0; i < removeServices.Length; i++)
            {
                RemoveService(scm, removeServices[i]);
            }
        }

        for (var j = 0; j < removeDrivers.Length; j++)
        {
            var driverSysFile = Path.Combine(sysDir, "drivers", $"{removeDrivers[j]}.sys");

            if (File.Exists(driverSysFile))
            {
                File.Delete(driverSysFile);
            }
        }

        for (var j = 0; j < removeServices.Length; j++)
        {
            var serviceExeFile = Path.Combine(sysDir, $@"{removeServices[j]}.exe");

            if (File.Exists(serviceExeFile))
            {
                File.Delete(serviceExeFile);
            }
        }
    }

    /// <summary>
    /// Deletes a service if it exists. Setup does not install all of them on every platform, and
    /// an earlier attempt to uninstall may have removed some of them.
    /// </summary>
    /// <param name="scm">Service control manager handle.</param>
    /// <param name="serviceName">Name of service to delete.</param>
    internal static void RemoveService(NativeFileIO.SafeServiceHandle scm, string serviceName)
    {
        using var svc = NativeFileIO.UnsafeNativeMethods.OpenServiceW(scm, serviceName.AsRef(), 983103);

        if (svc.IsInvalid)
        {
            HandleRemoveError("OpenService", serviceName, new Win32Exception());
            return;
        }

        DeleteService(svc, serviceName);
    }

    internal static void DeleteService(NativeFileIO.SafeServiceHandle svc, string serviceName)
    {
        if (!NativeFileIO.UnsafeNativeMethods.DeleteService(svc))
        {
            HandleRemoveError("DeleteService", serviceName, new Win32Exception());
        }
    }

    /// <summary>
    /// Ignores errors which mean that the service is already gone. Windows keeps a deleted service
    /// until all handles to it are closed, and until then reports that it is marked for deletion.
    /// </summary>
    internal static void HandleRemoveError(string function, string serviceName, Win32Exception ex)
    {
        if ((uint)ex.NativeErrorCode is not (NativeConstants.ERROR_SERVICE_DOES_NOT_EXIST or NativeConstants.ERROR_SERVICE_MARKED_FOR_DELETE))
        {
            throw new Exception($"{function} failed for service '{serviceName}'", ex);
        }

        Trace.WriteLine($"{function} for service '{serviceName}': {ex.Message}");
    }

    private static void CheckCompatibility(IWin32Window ownerWindow)
    {
        var native_arch = NativeFileIO.SystemArchitecture;
        var process_arch = NativeFileIO.ProcessArchitecture;

        if (!ReferenceEquals(native_arch, process_arch))
        {
            Trace.WriteLine($"WARNING: Driver setup is starting in a {process_arch} process on {native_arch} OS. Setup may fail!");

            if (ownerWindow != null)
            {
                MessageBox.Show(ownerWindow,
                    "This is a 32 bit process running on a 64 bit version of Windows. There are known problems with installing drivers in this case. If driver setup fails, please retry from a 64 bit application!",
                    "Compatibility warning", MessageBoxButtons.OK, MessageBoxIcon.Exclamation);
            }
        }
    }
}
