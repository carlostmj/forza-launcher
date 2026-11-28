@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

set "GIT_EXE=git"
where git >nul 2>nul
if errorlevel 1 (
    if exist "C:\Program Files\Git\cmd\git.exe" (
        set "GIT_EXE=C:\Program Files\Git\cmd\git.exe"
    ) else (
        echo [ERRO] Git nao encontrado no Windows.
        echo Instalando Git via winget...
        winget install --id Git.Git -e --source winget
        if exist "C:\Program Files\Git\cmd\git.exe" (
            set "GIT_EXE=C:\Program Files\Git\cmd\git.exe"
        ) else (
            echo Feche e abra novamente apos a instalacao do Git.
            pause
            exit /b 1
        )
    )
)

if not exist ".git" (
    echo Inicializando repositorio Git local...
    "%GIT_EXE%" init -b main
    "%GIT_EXE%" remote add origin https://github.com/carlostmj/forza-launcher.git
    "%GIT_EXE%" fetch origin main
    "%GIT_EXE%" reset --soft origin/main
)

echo.
echo === Status atual ===
"%GIT_EXE%" status -s
echo.

set "MSG="
set /p "MSG=Digite a mensagem do commit (ou Enter para automatico): "
if "%MSG%"=="" (
    for /f "tokens=1-3 delims=/ " %%a in ("%date%") do set "D=%%a-%%b-%%c"
    set "MSG=Atualizacao Forza Launcher (%date% %time:~0,5%)"
)

"%GIT_EXE%" add -A
"%GIT_EXE%" diff --cached --quiet
if %errorlevel%==0 (
    echo Nenhuma alteracao nova para enviar.
    pause
    exit /b 0
)

"%GIT_EXE%" commit -m "%MSG%"
"%GIT_EXE%" push -u origin main

echo.
echo Concluido!
pause
