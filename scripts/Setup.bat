@echo off
setlocal
pushd "%~dp0"
set "RESULT=1"

rem OpenUSD requires the x64 MSVC environment, even from a regular cmd window.
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto missing_vs
set "VS_PATH="
pushd "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
if errorlevel 1 goto missing_vs
for /f "usebackq delims=" %%i in (`.\vswhere.exe -latest -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_PATH=%%i"
popd
if not defined VS_PATH goto missing_vs
call "%VS_PATH%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64
if errorlevel 1 goto done

where python >nul 2>nul
if errorlevel 1 goto python_launcher
python "%~dp0Setup.py"
set "RESULT=%ERRORLEVEL%"
goto done

:python_launcher
where py >nul 2>nul
if errorlevel 1 goto missing_python
py -3 "%~dp0Setup.py"
set "RESULT=%ERRORLEVEL%"
goto done

:missing_vs
echo Visual Studio 2022 with the Desktop development with C++ workload is required.
goto done

:missing_python
echo Python 3.8 or newer is required.
goto done

:done
if not "%RESULT%"=="0" echo Setup failed. Review the messages above.
popd
pause
exit /b %RESULT%
