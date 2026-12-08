@echo off
rem Build the OpenMic firmware for the ESP32-S3 Recorder.
rem
rem The project directory comes from this script's own location (%~dp0), so it
rem works from wherever the repository was cloned. Set IDF_EXPORT beforehand
rem if your ESP-IDF lives somewhere else.
rem Uses the same build directory as the VS Code ESP-IDF extension.
rem Override OPENMIC_BUILD_DIR to select another directory.
setlocal
set MSYSTEM=
set MSYS=
set MINGW_PREFIX=
set CHERE_INVOKING=

rem An EIM / ESP-IDF terminal already has a selected Python and toolchain.
if defined IDF_EXPORT goto export_idf
if defined IDF_PATH if defined IDF_PYTHON_ENV_PATH if exist "%IDF_PYTHON_ENV_PATH%\Scripts\python.exe" goto build
if defined IDF_PATH set "IDF_EXPORT=%IDF_PATH%\export.bat"
if not defined IDF_EXPORT set "IDF_EXPORT=C:\esp\v5.5.4\esp-idf\export.bat"
:export_idf
if not exist "%IDF_EXPORT%" (
    echo ESP-IDF export script not found:
    echo   %IDF_EXPORT%
    echo Set IDF_EXPORT to your own export.bat path and run again.
    exit /b 1
)

call "%IDF_EXPORT%"
if errorlevel 1 exit /b %errorlevel%
:build
cd /d "%~dp0"
if not defined OPENMIC_BUILD_DIR set "OPENMIC_BUILD_DIR=build\wifi-fix"
if defined IDF_PYTHON_ENV_PATH (
    "%IDF_PYTHON_ENV_PATH%\Scripts\python.exe" "%IDF_PATH%\tools\idf.py" -B "%OPENMIC_BUILD_DIR%" build
) else (
    idf.py -B "%OPENMIC_BUILD_DIR%" build
)
exit /b %errorlevel%
