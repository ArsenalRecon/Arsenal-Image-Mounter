set SIGNTOOL="C:\Program Files (x86)\Windows Kits\10\bin\x64\signtool.exe" sign /a /n "Arsenal Consulting, Inc." /d "Arsenal Image Mounter Miniport" /du "http://arsenalrecon.com" /ac "..\GlobalSign Root CA.crt" /fd SHA256 /td sha256 /tr "http://rfc3161timestamp.globalsign.com/advanced"
@
%SIGNTOOL% "build\x64\%2\VhdAccess.sys" "build\arm64\%2\VhdAccess.sys"
@if %ERRORLEVEL% NEQ 0 goto :eof
@
for %%v in (Win7 Win8 Win8.1) do for %%a in (x64)        do @call :copy %1 %2 %%v %%a
for %%v in (Win8.1)           do for %%a in (arm64)      do @call :copy %1 %2 %%v %%a
@
@goto :eof

:copy
xcopy /d /y build\%4\%2\VhdAccess.sys ..\dist\%1\%3\%4\
xcopy /d /y build\%4\%2\VhdAccess.pdb ..\dist\%1\%3\%4\
@
