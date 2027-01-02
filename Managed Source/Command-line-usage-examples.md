Command line usage examples
===========================

Command Prompt
--------------

* To mount an image file called <b>D:\image.e01</b> in write-temporary mode
  with write overlay file <b>D:\image.e01.diff</b>:

`aim_cli --mount --filename=D:\image.e01 --writeoverlay=D:\image.e01.diff --background`

You will see output with information about mount points and how to dismount
the virtual disk again.

Notice that mount and dismount require administrative priviliges so you need
to start Command Prompt as administrator.

* To convert an image file called <b>D:\image.e01</b> to <b>D:\image.vhdx</b>:

`aim_cli --filename=D:\image.e01 --convert=D:\image.vhdx`

* To calculate MD5 and SHA1 checksums for contents within an image file called
  <b>D:\image.e01</b>:

`aim_cli --filename=D:\image.e01 --checksum`

Converting between image file formats or calculating checksums in this way
does not mount the images and it does not require administative privileges.
It also works on other platforms than Windows.

* To acquire an image file from contents of a physical disk:

`aim_cli --device=\\?\PhysicalDrive2 --saveas=D:\image.e01`

* To convert an image file called <b>D:\image.e01</b> to raw data and write it
  to a physical disk:

`aim_cli --filename=D:\image.e01 --convert=\\?\PhysicalDrive2`

Notice that reading from or writing to physical disks require administrative
priviliges so you need to start Command Prompt as administrator.

Selecting the logical sector size
---------------------------------

When opening raw files, AIM defaults to 2048 bytes for `.bin`, `.iso` and
`.nrg`, and 512 bytes for other extensions, including `.dd` and `.raw`.
QCOW and QCOW2 default to 512 bytes. For a hybrid image, select the sector
size for the layout you want to access. For example, an MBR can use 512-byte
sectors while the ISO file system uses 2048-byte blocks.

Use `--sectorsize` with `--filename` to override the logical sector size of
any supported image for this invocation. The value must be a power of two
from 512 through 65536 bytes. The override takes precedence over image
metadata and file name defaults. It does not rewrite the source metadata,
move partitions or change the sector size of a physical device.

For example, if a VHDX header says 512 bytes but the disk layout uses
4096-byte sectors, you can mount it with the correct size or convert it
to a new VHDX that records the correct value.

`aim_cli --mount --filename=D:\wrong.vhdx --sectorsize=4096`

`aim_cli --filename=D:\wrong.vhdx --sectorsize=4096 --convert=D:\corrected.vhdx --variant=dynamic`

For QCOW2, supply the known size when converting to a format that supports it.

`aim_cli --filename=D:\image.qcow2 --sectorsize=4096 --convert=D:\image.vhdx --variant=dynamic`

With `--create`, AIM uses the selected size for the partition table, NTFS
and any sector size metadata in the new image. The default is 512 bytes.
The disk size must be a whole number of sectors.

| Image type | Logical sector sizes for `--create` (bytes) |
| --- | --- |
| Raw | 512, 1024, 2048, 4096 |
| VHDX, fixed or dynamic | 512, 4096 |
| VHD, VDI, VMDK | 512 |

`aim_cli --create --filename=D:\disk.vhdx --disksize=64M --sectorsize=4096`

Raw files do not record this setting. Supply it again when reopening the
image if it differs from the extension default, as with a 512-byte-sector
disk stored in a `.bin` file.

`aim_cli --create --filename=D:\disk.bin --disksize=64M --sectorsize=512`

`aim_cli --mount --filename=D:\disk.bin --sectorsize=512`

With the AIM PowerShell module loaded, the equivalent mount command is
`New-AimVirtualDisk -FileName D:\disk.bin -SectorSize 512`.

Managed callers can pass the sector size to
`DevioServiceFactory.GetProvider(imageFile, diskAccess, providerType, sectorSize)`
or a known DiscUtils `Geometry` to
`DevioServiceFactory.GetDiscUtilsVirtualDisk(imageFile, diskAccess, providerType, geometry)`.
Use these overloads when the disk layout matters. A plain stream only
provides access to the bytes.

To use the API in PowerShell 7.2.x and later
--------------------------------------------

* To mount an image file called <b>D:\image.e01</b> in write-temporary mode
  with write overlay file <b>D:\image.e01.diff</b>:

```
### Load DLL file
Add-Type -Path .\Arsenal.ImageMounter.dll

### Create ScsiAdapter instance
$adapter = [Arsenal.ImageMounter.ScsiAdapter]::new()

### Create service object for image file and instruct it to use libewf for mounting
$service = [Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory]::GetService('D:\test.E01', [Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory+VirtualDiskAccess]::ReadOnly, [Arsenal.ImageMounter.Devio.Server.Interaction.DevioServiceFactory+ProviderType]::LibEwf)

### Set write-overlay path 
$service.WriteOverlayImageName = 'D:\test.E01.diff'

### Start servicing image and call driver to create a virtual disk for it
$service.StartServiceThreadAndMount($adapter, [Arsenal.ImageMounter.DeviceFlags]::WriteOverlay -bor [Arsenal.ImageMounter.DeviceFlags]::ReadOnly)

### Enumerate mount points for virtual disk
[Arsenal.ImageMounter.IO.NativeFileIO]::EnumerateDiskVolumesMountPoints('\\?\' + $service.GetDiskDeviceName()) | ForEach-Object {
    "Drive letter: " + $_
}

### Dispose service object. This will dismount the virtual disk
$service.Dispose()
```

To dismount all virtual disks mounted by Arsenal Image Mounter:

```
### Load DLL file
Add-Type -Path .\Arsenal.ImageMounter.dll

### Create ScsiAdapter instance
$adapter = [Arsenal.ImageMounter.ScsiAdapter]::new()

### Instruct driver to remove all mounted devices
$adapter.RemoveAllDevices()
```

Notice that that mount and dismount require administrative priviliges so you
need to start PowerShell as administrator.
