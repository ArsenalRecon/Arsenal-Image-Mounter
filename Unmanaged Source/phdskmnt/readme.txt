How to build everything for distribution
----------------------------------------

0. Update version numbers in inc\phdskmntver.h and batch build all in VS solution, or run msbld in solution dir

   When reusing a distribution tree, remove any old VhdAccess.sys and VhdAccess.pdb
   from Win7\x64 in both fre and chk before building catalogs. Keep the other drivers.

1. In aimwrfltr, awealloc, deviodrv, deviosvc, phdskmnt and VhdAccess, run bldchk and bldfre in "neutral" command line window, to build and sign driver for each architecture

2. Run pubcmd.cmd to copy cli and api files to dist directories.

3. Run catchk or catfre in "DDK" or "neutral" command line window, to build and sign cat for each architecture

4. In ..\dist\fre, run mkcab.cmd to build and sign ..\dist\fre\cab\phdskmnt.cab file. Upload it to Microsoft for signing.

5. Download results file and extract Win8.1 subfolder over existing Win10 folder in ..\dist\fre, and api and cli folders
   over existing folders respectivley.

6. In ..\dist\chk or ..\dist\fre, run upd7z.sh to freshen files in archives and copy resulting zip and 7z files to correct locations.

   Recreate archives that still contain Win7 VhdAccess files. Freshening can leave
   obsolete entries behind. Run the following in PowerShell from this directory
   for each staging tree and again with the root of each freshly extracted archive.

   ..\VhdAccess\Test-VhdAccessPackage.ps1 -PackageRoot ..\dist\fre

7. Build .NET solution to freshen integrated setup packages

8. Check in to GitHub!
