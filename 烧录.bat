@echo off
setlocal
rem ӱ�� ESP32-S3 ��¼���̼� + ��֤��ģ��
rem �÷�����¼.bat COM5
rem ǰ�᣺װ�� ESP-IDF v5.5.x�����ڵ�ǰ shell �� export ������
rem ��ʾ��Ϣ������ ASCII��cmd �Ĵ���ҳ��������죬���� echo ���ױ�����
set PORT=%1
if "%PORT%"=="" set PORT=COM5

echo.
echo   Port: %PORT%
echo   [1/2] flash firmware (bootloader + partition table + app)
idf.py -p %PORT% flash
if errorlevel 1 goto :err

echo.
echo   [2/2] write captcha model to 0xC10000 (storage partition, 383 KB)
python -m esptool --chip esp32s3 -p %PORT% -b 921600 write_flash 0xC10000 model_q.bin
if errorlevel 1 goto :err

echo.
echo   Done. Monitor with:  idf.py -p %PORT% monitor
echo   Notes:
echo     - step 2 only needed when model_q.bin changes
echo     - LATER UPDATES: use this script (idf.py flash), NOT full.bin!
echo       full.bin writes 0x0..0xC6D890 and ERASES the NVS partition at
echo       0x9000 -> loses WiFi password / portal account / theme settings.
echo       full.bin is ONLY for a brand-new board or a deliberate full wipe.
echo     - flash fails / timeout = board not in download mode:
echo       hold BOOT and tap RST
exit /b 0

:err
echo.
echo   Failed. See messages above.
echo   - "idf.py not found" -^> run ESP-IDF export.bat / export.sh first
echo   - "no esptool"       -^> use python from ESP-IDF env, or pip install esptool
echo   - details: README / docs
exit /b 1
