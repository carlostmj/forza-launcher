@echo off
set "ROOT=%~dp0"
set "PATH=D:\Carlos\Aplicativos\SDKs\YnixToolchains\llvm-mingw-20261006-ucrt-x86_64\llvm-mingw-20261006-ucrt-x86_64\bin;D:\Carlos\Aplicativos\Scoop\shims;%PATH%"
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-clang++.exe -S "%ROOT%native" -B "%ROOT%native\build" || exit /b 1
cmake --build "%ROOT%native\build" || exit /b 1
dotnet build "%ROOT%src\Xbox360Runner\Xbox360Runner.csproj" -c Release || exit /b 1
