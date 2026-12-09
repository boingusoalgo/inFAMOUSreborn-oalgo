@echo off
rem Builds the capture build of the old port into infamous-recomp\build-capture\inFamousRecomp.exe.
rem Same settings as Setup's build (installer\infamous.toml [build]) plus PORT_CAPTURE=ON, minus PGO.
rem Your normal game (build-install) is not touched. Run from anywhere; needs the generated code that
rem Setup already produced in this tree (infamous-recomp\recompiled, infamous-recomp\spu).
setlocal
set "ROOT=%~dp0..\.."
pushd "%ROOT%" || exit /b 1

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
if exist "%VSWHERE%" for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%I"
if not defined VSDIR set "VSDIR=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 >nul || (echo Visual Studio build tools not found. & popd & exit /b 1)
set "NINJA=%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
if not defined PYTHON for /f "delims=" %%P in ('where python 2^>nul') do if not defined PYTHON set "PYTHON=%%P"

cmake -S infamous-recomp -B infamous-recomp\build-capture -G Ninja ^
  -DCMAKE_MAKE_PROGRAM="%NINJA%" ^
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DPORT_PPU_REGCACHE=ON -DPORT_PPU_MEMLEAN=ALL ^
  -DPORT_CAPTURE=ON ^
  -DPS3RECOMP_DIR=../ps3recomp ^
  -DPython3_EXECUTABLE="%PYTHON%" || (echo CMake configure failed. & popd & exit /b 1)

cmake --build infamous-recomp\build-capture --parallel %NUMBER_OF_PROCESSORS% > infamous-recomp\build-capture.log 2>&1
set "RC=%ERRORLEVEL%"
findstr /c:"error:" /c:"FAILED:" /c:"LNK1" infamous-recomp\build-capture.log
if not "%RC%"=="0" (echo BUILD FAILED, full log: infamous-recomp\build-capture.log & popd & exit /b %RC%)
echo Capture build OK: infamous-recomp\build-capture\inFamousRecomp.exe
popd
exit /b 0
