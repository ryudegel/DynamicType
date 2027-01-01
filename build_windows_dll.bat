@echo off
REM ============================================================================
REM Build dss_core.dll + dss_core.lib (64-bit) using Visual Studio x64 Native Tools Prompt
REM ============================================================================
setlocal

echo [1/3] Building dss_core.dll + dss_core.lib (x64 Release)...
cl /nologo /utf-8 /O2 /EHsc /std:c++17 /LD /MD /DDSS_CORE_EXPORTS /DNOMINMAX /DWIN32_LEAN_AND_MEAN ^
   /I"include" ^
   src\CShmRobustMutex.cpp ^
   src\CShmEventBus.cpp ^
   src\CTypeRegistry.cpp ^
   src\CDynamicInstance.cpp ^
   src\NativeMapping.cpp ^
   src\NativeTable.cpp ^
   src\DssShmDataStore.cpp ^
   src\DssUdpIpcAndAgent.cpp ^
   src\dss_c_api.cpp ^
   /link /OUT:dss_core.dll /IMPLIB:dss_core.lib ws2_32.lib
if errorlevel 1 exit /b 1

echo [2/3] Building verify_all_rules.exe ...
cl /nologo /utf-8 /O2 /EHsc /std:c++17 /MD ^
   /I"include" ^
   verify_all_rules.cpp ^
   /link dss_core.lib /OUT:verify_all_rules.exe
if errorlevel 1 exit /b 1

echo [3/3] Building dss_cli.exe ...
cl /nologo /utf-8 /O2 /EHsc /std:c++17 /MD ^
   /I"include" ^
   main.cpp ^
   /link dss_core.lib /OUT:dss_cli.exe
if errorlevel 1 exit /b 1

echo Done! Rebuild all participants together for the native v2 segment.
endlocal
