@echo off
rem PION/1 Studio -- Windows build scaffold (MSVC + vcpkg).
rem
rem   git clone https://github.com/microsoft/vcpkg
rem   vcpkg\bootstrap-vcpkg.bat
rem   vcpkg\vcpkg install fltk:x64-windows sdl2:x64-windows
rem   scripts\build-windows.bat
rem
rem Set VCPKG_ROOT below if vcpkg lives somewhere else.

if "%VCPKG_ROOT%"=="" set VCPKG_ROOT=C:\vcpkg
cd /d "%~dp0\.."

rem No -G: CMake picks the newest Visual Studio installed (2022, 2026, ...).
cmake -B build -A x64 ^
      -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" ^
      -DVCPKG_TARGET_TRIPLET=x64-windows
cmake --build build --config Release

echo Built: %CD%\build\Release\pion1_studio.exe
