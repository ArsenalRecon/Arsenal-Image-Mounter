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

Use `--sectorsize` when you know the logical sector size of a raw, multipart
raw or QCOW image. The value is in bytes and must be a power of two from 512
through 65536. Physical devices and providers such as EWF and VHDX supply
their own sector sizes.

To convert a QCOW2 image that was used with 4096-byte logical sectors, choose
an output format that supports that size.

`aim_cli --filename=D:\image.qcow2 --sectorsize=4096 --convert=D:\image.vhdx --variant=dynamic`

Creating a raw NTFS disk with `--create` defaults to 512 bytes even for
`.bin`. An explicit size can be 512, 1024, 2048 or 4096 bytes and must divide
the disk size evenly. Raw files do not record this setting. Supply it again
when reopening the image if it differs from the extension default.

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
