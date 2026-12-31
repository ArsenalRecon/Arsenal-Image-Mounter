# Write filter metadata regression

Run from the public repository root in an x64 Visual Studio developer
PowerShell with the Windows 10 WDK installed. Use a disposable output
directory. The example uses SDK and WDK 10.0.26100.0.

```powershell
$kit = "${env:ProgramFiles(x86)}\Windows Kits\10\Include\10.0.26100.0"
$out = New-Item -ItemType Directory -Force "$env:TEMP\aimwrfltr-tests"
cl /nologo /W4 /WX /O2 /Zc:inline /D_AMD64_ /D_NT_TARGET_VERSION=0xA00 /DNTDDI_VERSION=0x0A000000 `
    "/I$kit\km" "/I$kit\km\crt" "/IUnmanaged Source\phdskmnt\inc" `
    "Unmanaged Source\aimwrfltr\tests\metadata.cpp" "/Fo$out\metadata.obj" "/Fe:$out\metadata.exe"
if ($LASTEXITCODE) { throw 'Compilation failed' }
& "$out\metadata.exe"
if ($LASTEXITCODE) { throw 'Metadata test failed' }
```

The test compiles the driver's metadata routines against WDK types
in user mode. It substitutes synchronous backing I/O and kernel services.
It runs deferred writes against the mock, decodes the saved bytes before
reopening and reads through the reloaded table. It cannot verify IRP
completion, worker concurrency or an installed driver's persistence.
Keep assertions enabled. No driver installation or test media is required.
