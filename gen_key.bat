@echo off
set MSYSTEM=
set MSYS=
set MINGW_PREFIX=
set CHERE_INVOKING=
call E:\ESP32\v5.5.4\ESP-IDF\Espressif\frameworks\esp-idf-v5.5.4\export.bat
cd /d C:\Users\guozihong\Desktop\ESP32-OpenMic\aaaaaaaaa
idf.py secure-generate-signing-key secure_boot_signing_key_rsa.pem
