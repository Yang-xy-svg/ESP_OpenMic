@echo off
rem Select the ESP32-S3 target and configure the build directory.
rem
rem The project directory comes from this script's own location (%~dp0). Set
rem IDF_EXPORT beforehand if your ESP-IDF lives somewhere else.
setlocal
set MSYSTEM=
set MSYS=
set MINGW_PREFIX=
set CHERE_INVOKING=

if not defined IDF_EXPORT set "IDF_EXPORT=E:\ESP32\v5.5.4\ESP-IDF\Espressif\frameworks\esp-idf-v5.5.4\export.bat"
if not exist "%IDF_EXPORT%" (
    echo ESP-IDF export script not found:
    echo   %IDF_EXPORT%
    echo Set IDF_EXPORT to your own export.bat path and run again.
    exit /b 1
)

call "%IDF_EXPORT%"
cd /d "%~dp0"
idf.py -B build set-target esp32s3