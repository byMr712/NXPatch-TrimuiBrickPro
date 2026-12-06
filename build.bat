@echo off
rem ============================================================
rem  NX PATCH v1.2 for TrimUI Brick Pro - build two archives
rem
rem  Output:
rem    builds\NXPatch_v1.2_for_Trimui_Brick_Pro_RU.zip
rem    builds\NXPatch_v1.2_for_Trimui_Brick_Pro_EN.zip
rem  Both are also copied to %USERPROFILE%\Downloads.
rem
rem  Archive layout: NX Redux Patch.pak\, .nxredux\, and the manual,
rem  no wrapping folder - extract straight into Tools.
rem
rem  Usage: build.bat [-y]
rem    -y  do not pause at the end
rem ============================================================
setlocal EnableExtensions EnableDelayedExpansion
set "VER=1.2"
set "ROOT=%~dp0"
set "SRC=%ROOT%port\Tools"
set "OUT=%ROOT%builds"
set "STAGE_RU=%OUT%\_ru"
set "STAGE_EN=%OUT%\_en"
set "ZIP_RU=%OUT%\NXPatch_v%VER%_for_Trimui_Brick_Pro_RU.zip"
set "ZIP_EN=%OUT%\NXPatch_v%VER%_for_Trimui_Brick_Pro_EN.zip"
set "MARK=%SRC%\.nxredux\launch.sh"
set "POWER=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
set "XCOPY=%SystemRoot%\System32\xcopy.exe"
set "MENU=%ROOT%tools\make_menu.ps1"
set "FONT=%ROOT%tools\font1.ttf"
if not exist "%FONT%" if exist "%TEMP%\opencode\font1.ttf" set "FONT=%TEMP%\opencode\font1.ttf"

if exist "%MARK%" goto :src_ok
echo [ERROR] source folder not found: port\Tools\.nxredux
goto :done_fail
:src_ok

if not exist "%FONT%" (
	echo [ERROR] font not found: %FONT%
	echo         put font1.ttf into tools\ or pass FONT=path\to\font1.ttf
	goto :done_fail
)

if exist "%SRC%\.nxredux\version" (
	for /f "usebackq delims=" %%V in ("%SRC%\.nxredux\version") do set "PACKVER=%%V"
	if not "!PACKVER!"=="%VER%" echo [WARN] version is !PACKVER!, but building %VER%
)

if not exist "%OUT%" mkdir "%OUT%"
if exist "%STAGE_RU%" rmdir /s /q "%STAGE_RU%"
if exist "%STAGE_EN%" rmdir /s /q "%STAGE_EN%"
if exist "%ZIP_RU%" del /f /q "%ZIP_RU%"
if exist "%ZIP_EN%" del /f /q "%ZIP_EN%"

rem ---- RU build: full source tree ----
"%XCOPY%" "%SRC%" "%STAGE_RU%" /E /I /Y /H /Q >nul
if errorlevel 1 goto :copy_fail
>"%STAGE_RU%\.nxredux\lang" echo ru

"%POWER%" -NoProfile -ExecutionPolicy Bypass -File "%MENU%" -Lang ru -Ver %VER% -FontPath "%FONT%" -OutDir "%STAGE_RU%\.nxredux"
if errorlevel 1 goto :menu_fail

rem ---- EN build: same features, original English interface ----
"%XCOPY%" "%SRC%" "%STAGE_EN%" /E /I /Y /H /Q >nul
if errorlevel 1 goto :copy_fail
del /q "%STAGE_EN%\.nxredux\*.tsv" >nul 2>&1
copy /Y "%ROOT%build\en\tools_map.txt" "%STAGE_EN%\.nxredux\tools_map.txt" >nul
if errorlevel 1 goto :copy_fail
for %%F in ("%ROOT%build\en\*.txt") do if /I not "%%~nxF"=="tools_map.txt" copy /Y "%%F" "%STAGE_EN%\%%~nxF" >nul
if errorlevel 1 goto :copy_fail
>"%STAGE_EN%\.nxredux\lang" echo en

"%POWER%" -NoProfile -ExecutionPolicy Bypass -File "%MENU%" -Lang en -Ver %VER% -FontPath "%FONT%" -OutDir "%STAGE_EN%\.nxredux"
if errorlevel 1 goto :menu_fail

rem ---- pack both ----
call :make_zip "%STAGE_RU%" "%ZIP_RU%"
if errorlevel 1 goto :zip_fail
call :make_zip "%STAGE_EN%" "%ZIP_EN%"
if errorlevel 1 goto :zip_fail

echo.
echo RU: %ZIP_RU%
for %%I in ("%ZIP_RU%") do echo     %%~zI bytes
echo EN: %ZIP_EN%
for %%I in ("%ZIP_EN%") do echo     %%~zI bytes

if exist "%USERPROFILE%\Downloads" (
	copy /Y "%ZIP_RU%" "%USERPROFILE%\Downloads\" >nul
	copy /Y "%ZIP_EN%" "%USERPROFILE%\Downloads\" >nul
	echo.
	echo Copied both archives to %USERPROFILE%\Downloads
)

echo.
echo Extract the archive into the Tools folder on the SD card.
if /I not "%~1"=="-y" pause
exit /b 0

rem ============================================================
:make_zip
set "ZSRC=%~1"
set "ZZIP=%~2"
if exist "%ZZIP%" del /f /q "%ZZIP%"
"%POWER%" -NoProfile -ExecutionPolicy Bypass -Command ^
	"$ErrorActionPreference='Stop';" ^
	"Add-Type -AssemblyName System.IO.Compression.FileSystem;" ^
	"$src='%ZSRC%'; $zip='%ZZIP%';" ^
	"$arc=[System.IO.Compression.ZipFile]::Open($zip,'Create');" ^
	"foreach ($f in (Get-ChildItem -LiteralPath $src -Recurse -File -Force)) {" ^
	"  $rel=$f.FullName.Substring($src.Length+1) -replace '\\','/';" ^
	"  $null=[System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($arc,$f.FullName,$rel,'Optimal');" ^
	"}" ^
	"$arc.Dispose()"
if errorlevel 1 exit /b 1
if exist "%ZZIP%" exit /b 0
exit /b 1

:copy_fail
echo [ERROR] failed to prepare the build tree
goto :done_fail
:menu_fail
echo [ERROR] failed to generate menu images
goto :done_fail
:zip_fail
echo [ERROR] failed to create the archive
if exist "%ZIP_RU%" del /f /q "%ZIP_RU%"
if exist "%ZIP_EN%" del /f /q "%ZIP_EN%"
goto :done_fail

:done_fail
if /I not "%~1"=="-y" pause
exit /b 1
