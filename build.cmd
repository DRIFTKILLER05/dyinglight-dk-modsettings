@echo off
rem Builds bin\version.dll (shared multi-ASI + .PAK loader proxy) and bin\DK_ModSettings.asi
rem using the exact x64 MSVC release compiler and linker flags of the Nexus Mods release.
rem Requires Visual Studio 2022 or Build Tools for Visual Studio 2022 with
rem "Desktop development with C++" (MSVC x64).
setlocal
set "ROOT=%~dp0"
set "OUT=%ROOT%bin"
set "OBJ_PROXY=%OUT%\obj_proxy"
set "OBJ_MOD=%OUT%\obj_mod"

set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\Installer;%PATH%"
set "VCVARS="
for /f "usebackq tokens=*" %%i in (`vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do (
    if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
)
if not defined VCVARS set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
    echo ERROR: Visual Studio 2022 / Build Tools C++ x64 environment not found.
    exit /b 2
)
call "%VCVARS%" >nul || exit /b 2

cd /d "%ROOT%"
if not exist "%OBJ_PROXY%" mkdir "%OBJ_PROXY%"
if not exist "%OBJ_MOD%" mkdir "%OBJ_MOD%"

rem 1. Shared proxy loader: version.dll
cl /nologo /c /FS /O2 /MT /EHa /std:c++17 /W3 /DUNICODE /D_UNICODE /DNDEBUG /Fo"%OBJ_PROXY%\\" /Fd"%OBJ_PROXY%\\" src\proxy\version.cpp >"%OBJ_PROXY%\cl.log" || (type "%OBJ_PROXY%\cl.log" & exit /b 1)
link /nologo /DLL /DEF:src\proxy\version.def /OUT:"%OUT%\version.dll" "%OBJ_PROXY%\version.obj" kernel32.lib /INCREMENTAL:NO /OPT:REF /OPT:ICF /Brepro >"%OBJ_PROXY%\link.log" || (type "%OBJ_PROXY%\link.log" & exit /b 1)
findstr /i /c:"warning" "%OBJ_PROXY%\cl.log"

rem 2. Core mod: DK_ModSettings.asi (release build: DKMS_DEV is NOT defined)
set CFLAGS=/nologo /c /MP /FS /O2 /MT /EHa /std:c++17 /W3 /DUNICODE /D_UNICODE /DNDEBUG /Fo"%OBJ_MOD%\\" /Fd"%OBJ_MOD%\\"
cl %CFLAGS% src\main.cpp src\log.cpp src\hooks.cpp src\xui.cpp src\registry.cpp src\ini_mods.cpp src\pak_loader.cpp src\menu_ui.cpp src\dev.cpp >"%OBJ_MOD%\cl.log" || (type "%OBJ_MOD%\cl.log" & exit /b 1)
link /nologo /DLL /OUT:"%OUT%\DK_ModSettings.asi" "%OBJ_MOD%\main.obj" "%OBJ_MOD%\log.obj" "%OBJ_MOD%\hooks.obj" "%OBJ_MOD%\xui.obj" "%OBJ_MOD%\registry.obj" "%OBJ_MOD%\ini_mods.obj" "%OBJ_MOD%\pak_loader.obj" "%OBJ_MOD%\menu_ui.obj" "%OBJ_MOD%\dev.obj" kernel32.lib user32.lib shell32.lib ole32.lib /INCREMENTAL:NO /OPT:REF /OPT:ICF /Brepro >"%OBJ_MOD%\link.log" || (type "%OBJ_MOD%\link.log" & exit /b 1)
findstr /i /c:"warning" "%OBJ_MOD%\cl.log"

echo BUILD OK: bin\version.dll, bin\DK_ModSettings.asi
exit /b 0
