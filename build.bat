@echo off
setlocal
echo [1/2] Compiling Windows manifest resource...
llvm-windres app.rc -O coff -o app.res || exit /b 1

echo [2/2] Building SwitchSmartProxy.exe (C++20, -O3)...
clang++ -O3 -std=c++20 -DUNICODE -D_UNICODE -municode -mwindows -Wall -Wextra main.cpp app.res -o SwitchSmartProxy.exe -lws2_32 -lwinhttp -lcomctl32 -lgdi32 -lshell32 -ladvapi32 -liphlpapi -ldwmapi -luxtheme || exit /b 1

echo Build succeeded: SwitchSmartProxy.exe
