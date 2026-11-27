@echo off
REM ============================================================================
REM Build dss_core.dll + dss_core.lib (64-bit) using Visual Studio x64 Native Tools Prompt
REM Only src\DssShmDataStore.cpp requires BOOST_ROOT. User apps do NOT need Boost!
REM ============================================================================
setlocal
if "%BOOST_ROOT%"=="" set BOOST_ROOT=C:\local\boost_1_84_0

echo [1/3] Building dss_core.dll + dss_core.lib (x64 Release)...
cl /nologo /utf-8 /O2 /EHsc /std:c++17 /LD /MD /DDSS_CORE_EXPORTS /DNOMINMAX /DWIN32_LEAN_AND_MEAN ^
   /I"include" /I"%BOOST_ROOT%" ^
   src\CShmRobustMutex.cpp ^
   src\CShmEventBus.cpp ^
   src\CTypeRegistry.cpp ^
   src\CDynamicInstance.cpp ^
   src\DssShmDataStore.cpp ^
   src\DssUdpIpcAndAgent.cpp ^
   src\dss_c_api.cpp ^
   /link /OUT:dss_core.dll /IMPLIB:dss_core.lib ws2_32.lib
if errorlevel 1 exit /b 1

echo [2/3] Building verify_all_rules.exe (NO Boost include required)...
cl /nologo /utf-8 /O2 /EHsc /std:c++17 /MD ^
   /I"include" ^
   verify_all_rules.cpp ^
   /link dss_core.lib /OUT:verify_all_rules.exe
if errorlevel 1 exit /b 1

echo [3/3] Building dss_cli.exe (NO Boost include required)...
cl /nologo /utf-8 /O2 /EHsc /std:c++17 /MD ^
   /I"include" ^
   main.cpp ^
   /link dss_core.lib /OUT:dss_cli.exe
if errorlevel 1 exit /b 1

echo Done! Patching src\*.cpp only requires rebuilding dss_core.dll; apps do not need rebuilding!
endlocal
