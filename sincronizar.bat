@echo off
rem Copia o firmware atual dos projetos do PlatformIO para este repositório (sem segredos, logs nem backups).
rem Rode antes de cada commit. Ajuste as pastas abaixo se mudar de lugar.
chcp 65001 >nul
set S3=D:\Samuel\Documents\PlatformIO\Projects\ESP32-S3 N16R8 + ESP funcional Gemini
set WR=D:\Samuel\Documents\PlatformIO\Projects\ESP32 normal audio
set AQUI=%~dp0

robocopy "%S3%\src"     "%AQUI%firmware\s3\src"     /MIR /NFL /NDL /NJH /NJS
robocopy "%S3%\include" "%AQUI%firmware\s3\include" /E /XF secrets.h agenda_secret.h /NFL /NDL /NJH /NJS
copy /Y "%S3%\platformio.ini" "%AQUI%firmware\s3\" >nul
robocopy "%S3%\ponte_agenda" "%AQUI%ponte_agenda" /MIR /NFL /NDL /NJH /NJS

robocopy "%WR%\src"     "%AQUI%firmware\wroom\src"     /MIR /NFL /NDL /NJH /NJS
robocopy "%WR%\include" "%AQUI%firmware\wroom\include" /E /NFL /NDL /NJH /NJS
copy /Y "%WR%\platformio.ini" "%AQUI%firmware\wroom\" >nul

if exist "%AQUI%firmware\s3\include\secrets.h" del "%AQUI%firmware\s3\include\secrets.h"
if exist "%AQUI%firmware\s3\include\agenda_secret.h" del "%AQUI%firmware\s3\include\agenda_secret.h"
echo Firmware copiado. Confira com "git status" antes do commit.
pause
