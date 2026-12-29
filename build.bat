@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

set "VS_PATH="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        set "VS_PATH=%%I"
    )
)

if not defined VS_PATH (
    for %%P in (
        "%ProgramFiles%\Microsoft Visual Studio\18\Community"
        "%ProgramFiles%\Microsoft Visual Studio\18\BuildTools"
        "%ProgramFiles%\Microsoft Visual Studio\2022\Community"
        "%ProgramFiles%\Microsoft Visual Studio\2022\Professional"
        "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise"
        "%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools"
    ) do (
        if not defined VS_PATH if exist "%%~P\Common7\Tools\VsDevCmd.bat" set "VS_PATH=%%~P"
    )
)

if not defined VS_PATH (
    echo [build] ERROR: Visual Studio C++ x64 build tools not found.
    exit /b 1
)

call "%VS_PATH%\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 -no_logo >nul
if errorlevel 1 (
    echo [build] ERROR: VsDevCmd.bat failed.
    exit /b 1
)

if not exist "out\obj" mkdir "out\obj"

set "CFLAGS_C=/nologo /c /O2 /MT /Z7 /W3 /TC /std:c11"
set "CFLAGS_CPP=/nologo /c /O2 /MT /Z7 /W4 /EHsc /std:c++20 /DNOMINMAX"
set "LIBS=kernel32.lib user32.lib gdi32.lib winspool.lib shell32.lib ole32.lib oleaut32.lib uuid.lib comdlg32.lib advapi32.lib"

echo [build] Compiling MinHook (x64)...
cl %CFLAGS_C% /I"third_party\minhook\include" /Fo"out\obj\\" ^
    "third_party\minhook\src\buffer.c" ^
    "third_party\minhook\src\hook.c" ^
    "third_party\minhook\src\trampoline.c" ^
    "third_party\minhook\src\hde\hde64.c"
if errorlevel 1 exit /b 1

echo [build] Compiling ArkhamKnightPhysXUnlock.asi (x64)...
cl %CFLAGS_CPP% /D_CRT_SECURE_NO_WARNINGS /I"third_party\minhook\include" /Fo"out\obj\\" ^
    "src\knight_asi\ArkhamKnightPhysXUnlock.cpp"
if errorlevel 1 exit /b 1

link /nologo /DLL /MACHINE:X64 /INCREMENTAL:NO /BREPRO /OUT:"out\ArkhamKnightPhysXUnlock.asi" ^
    "out\obj\ArkhamKnightPhysXUnlock.obj" ^
    "out\obj\buffer.obj" ^
    "out\obj\hook.obj" ^
    "out\obj\trampoline.obj" ^
    "out\obj\hde64.obj" ^
    %LIBS%
if errorlevel 1 exit /b 1

echo [build] Compiling nvapi64.dll (x64)...
cl %CFLAGS_CPP% /D_CRT_SECURE_NO_WARNINGS /Fo"out\obj\\" "src\nvapi_shim\nvapi_shim.cpp"
if errorlevel 1 exit /b 1

link /nologo /DLL /MACHINE:X64 /INCREMENTAL:NO /BREPRO /DEF:"src\nvapi_shim\nvapi.def" ^
    /OUT:"out\nvapi64.dll" ^
    "out\obj\nvapi_shim.obj" ^
    %LIBS%
if errorlevel 1 exit /b 1

rmdir /s /q "out\obj" 2>nul
del /q "out\*.exp" "out\*.lib" 2>nul

echo [build] OK: out\ArkhamKnightPhysXUnlock.asi
echo [build] OK: out\nvapi64.dll
exit /b 0
