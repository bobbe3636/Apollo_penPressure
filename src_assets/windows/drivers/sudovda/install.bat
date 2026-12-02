@echo off
pushd %~dp0

set "CERTUTIL=certutil"
where certutil >nul 2>&1 || set "CERTUTIL=%SystemRoot%\System32\certutil.exe"

echo ================
echo Installing cert for the SudoVDA driver...

%CERTUTIL% -addstore -f root "sudovda.cer"
%CERTUTIL% -addstore -f TrustedPublisher "sudovda.cer"

echo ================
echo Checking the installed driver...

rem Reinstalling removes the virtual display device first, and every virtual screen with it. On a PC
rem without monitors those are its only screens, and a reinstall that goes wrong leaves it with none,
rem so the same driver, working, stays as it is. Any other case still gets the full reinstall below.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0check-driver.ps1"
if %ERRORLEVEL% EQU 0 goto done

echo ================
echo Removing the old driver... It's OK to show an error if you're installing the driver for the first time.

nefconc.exe --remove-device-node --hardware-id root\sudomaker\sudovda --class-guid "4D36E968-E325-11CE-BFC1-08002BE10318"

echo ================
echo Installing the new driver...

nefconc.exe --create-device-node --class-name Display --class-guid "4D36E968-E325-11CE-BFC1-08002BE10318" --hardware-id root\sudomaker\sudovda
nefconc.exe --install-driver --inf-path "SudoVDA.inf"

echo ================
echo Checking the new driver...

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0check-driver.ps1" -WaitSeconds 15
if %ERRORLEVEL% NEQ 0 echo The virtual display driver isn't working yet: restart the PC. If it still isn't working after that, run this file again as administrator.

:done
echo ================
echo Done!

popd
