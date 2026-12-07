@echo off
setlocal EnableExtensions
cd /d "%~dp0"

rem ChatDesk - compilation MinGW-w64 x64.
rem
rem Le compilateur est cherche dans %CHATDESK_MINGW%, %MINGW%, les dossiers
rem d'installation usuels, puis dans le PATH. Aucun chemin n'est impose.
rem   build.bat            compile dans build\
rem   build.bat --clean    supprime build\ avant de compiler

if /i "%~1"=="--clean" (
  if exist build rmdir /s /q build
)

set "TC="
for %%D in (
  "%CHATDESK_MINGW%"
  "%MINGW%"
  "C:\Program Files\CodeBlocks\MinGW\bin"
  "C:\Program Files (x86)\CodeBlocks\MinGW\bin"
  "C:\msys64\mingw64\bin"
  "C:\mingw64\bin"
  "C:\MinGW\bin"
  "%LOCALAPPDATA%\Programs\mingw64\bin"
) do (
  if not defined TC if exist "%%~D\g++.exe" if exist "%%~D\windres.exe" set "TC=%%~D"
)

if not defined TC (
  for %%P in (g++.exe) do if not "%%~$PATH:P"=="" set "TC=%%~dp$PATH:P"
)
if defined TC if "%TC:~-1%"=="\" set "TC=%TC:~0,-1%"

if not defined TC goto :no_toolchain

"%TC%\g++.exe" -dumpmachine | findstr /i "x86_64" >nul
if errorlevel 1 (
  echo [ERREUR] Le compilateur trouve ne cible pas x64 : %TC%
  echo          WebView2Loader.dll fourni est x64.
  exit /b 1
)
echo Compilateur: %TC%

if not exist "src\main.cpp" (
  echo [ERREUR] src\main.cpp introuvable. Lancez build.bat depuis la racine du projet.
  exit /b 1
)
if not exist "third_party\include\WebView2.h" (
  echo [ERREUR] third_party\include\WebView2.h manquant.
  exit /b 1
)
if not exist "third_party\x64\WebView2Loader.dll" (
  echo [ERREUR] third_party\x64\WebView2Loader.dll manquant.
  exit /b 1
)

if not exist build mkdir build

if not exist "src\app.ico" (
  echo [1/3] Generation de l'icone...
  where python >nul 2>nul
  if errorlevel 1 (
    echo [ERREUR] src\app.ico absent et Python introuvable.
    exit /b 1
  )
  python tools\make_icon.py
  if errorlevel 1 exit /b 1
)

echo [2/3] Ressources...
del /q build\app.res.o 2>nul
"%TC%\windres.exe" --include-dir=src src\app.rc -O coff -o build\app.res.o
if errorlevel 1 (
  echo [ERREUR] windres a echoue.
  exit /b 1
)

echo [3/3] Compilation (x64)...
if exist build\ChatDesk.exe del /q build\ChatDesk.exe
"%TC%\g++.exe" -std=c++17 -O2 -m64 -municode -mwindows -DUNICODE -D_UNICODE -Ithird_party\include -Isrc src\main.cpp build\app.res.o -o build\ChatDesk.exe -lole32 -loleaut32 -luuid -lshell32 -lcomctl32 -lcomdlg32 -ldwmapi -luser32 -lgdi32 -ladvapi32 -static -static-libgcc -static-libstdc++ -s
if errorlevel 1 (
  echo [ERREUR] Compilation echouee.
  exit /b 1
)

if not exist build\ChatDesk.exe (
  echo [ERREUR] ChatDesk.exe n'a pas ete produit.
  exit /b 1
)

rem Les fichiers de distribution sont toujours rafraichis depuis la racine :
rem une copie figee dans build\ ne doit jamais masquer une modification.
copy /y third_party\x64\WebView2Loader.dll build\WebView2Loader.dll >nul
if errorlevel 1 (
  echo [ERREUR] Copie de WebView2Loader.dll echouee.
  exit /b 1
)
copy /y config.ini build\config.ini >nul
if errorlevel 1 (
  echo [ERREUR] Copie de config.ini echouee.
  exit /b 1
)
if exist adblock.txt copy /y adblock.txt build\adblock.txt >nul

echo.
echo OK -^> build\ChatDesk.exe
for %%f in (build\ChatDesk.exe) do echo Taille: %%~zf octets
exit /b 0

:no_toolchain
echo [ERREUR] MinGW-w64 x64 introuvable.
echo          Installez Code::Blocks avec MinGW, MSYS2 (mingw64) ou winlibs,
echo          puis relancez build.bat. Sinon, indiquez le dossier bin :
echo            set CHATDESK_MINGW=C:\chemin\vers\mingw64\bin
exit /b 1
