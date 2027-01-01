for %%v in (Win7 Win8 Win8.1) do for %%a in (x64)        do @call :copy %1 %2 %%v %%a
for %%v in (Win8.1)           do for %%a in (arm64)      do @call :copy %1 %2 %%v %%a
@
@goto :eof

:copy
xcopy /d /y build\%4\%2\VhdAccess.sys ..\dist\%1\%3\%4\
xcopy /d /y build\%4\%2\VhdAccess.pdb ..\dist\%1\%3\%4\
@
