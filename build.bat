@echo off
rem Builds output\tdu.nro from exe\TestDriveUnlimited.exe. Needs Docker Desktop.
cd /d "%~dp0"
docker build -t nx2-tdu-builder . || goto fail
docker run --rm -v "%cd%:/work" nx2-tdu-builder sh /work/tools/build_nro.sh || goto fail
echo.
echo Done: output\tdu.nro
pause
exit /b 0
:fail
echo.
echo The build failed, see the messages above.
pause
exit /b 1
