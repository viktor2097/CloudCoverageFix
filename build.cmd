@echo off
rem Run from an x64 Visual Studio Native Tools prompt with the Windows SDK.
rem build.cmd C:\deps\reshade\include C:\deps\imgui
rem https://github.com/crosire/reshade/tree/v6.8.0/include
rem https://github.com/ocornut/imgui/tree/3912b3d9a9c1b3f17431aebafd86d2f40ee6e59c
setlocal
cd /d "%~dp0"
if not exist "%~1\reshade.hpp" (
  echo Pass the ReShade 6.8.0 include directory as argument one.
  exit /b 2
)
if not exist "%~2\imgui.h" (
  echo Pass the Dear ImGui 1.92.5 header directory as argument two.
  exit /b 2
)
if not exist build mkdir build
rc /nologo /I src /fo build\version.res src\version.rc
if errorlevel 1 exit /b 1
cl /nologo /utf-8 /LD /std:c++17 /MT /O2 /Gy /Gw /GL /permissive- /EHsc /DNDEBUG /guard:cf ^
  /I"%~1" /I"%~2" /Fo:build\CloudCoverageFix.obj src\CloudCoverageFix.cpp build\version.res ^
  /link /LTCG /INCREMENTAL:NO /OPT:REF /OPT:ICF /DYNAMICBASE /NXCOMPAT /GUARD:CF ^
  /OUT:build\CloudCoverageFix.addon64 /IMPLIB:build\CloudCoverageFix.lib
exit /b %errorlevel%
