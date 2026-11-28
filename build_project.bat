@echo off
rem Build the OpenMic firmware for the ESP32-S3 Recorder.
rem
rem The project directory comes from this script's own location (%~dp0), so it
rem works from wherever the repository was cloned. Set IDF_EXPORT beforehand
rem if your ESP-IDF lives somewhere else.
setlocal
set MSYSTEM=
set MSYS=
set MINGW_PREFIX=
set CHERE_INVOKING=

if not defined IDF_EXPORT if defined IDF_PATH set "IDF_EXPORT=%IDF_PATH%\export.bat"
if not defined IDF_EXPORT set "IDF_EXPORT=C:\esp\v5.5.4\esp-idf\export.bat"
if not exist "%IDF_EXPORT%" (
    echo ESP-IDF export script not found:
    echo   %IDF_EXPORT%
    echo Set IDF_EXPORT to your own export.bat path and run again.
    exit /b 1
)

if /i "%IDF_EXPORT%"=="C:\esp\v5.5.4\esp-idf\export.bat" if not defined IDF_PYTHON_ENV_PATH set "IDF_PYTHON_ENV_PATH=C:\Espressif\tools\python\v5.5.4\venv"
if defined IDF_PYTHON_ENV_PATH set "PATH=%IDF_PYTHON_ENV_PATH%\Scripts;%PATH%"
call "%IDF_EXPORT%"
if errorlevel 1 exit /b 1
cd /d "%~dp0"
python "%IDF_PATH%\tools\idf.py" build