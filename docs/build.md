# Build e execução

## Requisitos

- Windows x64
- CMake e Ninja
- LLVM-MinGW com `x86_64-w64-mingw32-clang++`
- .NET 10 SDK

O `build.bat` configura e compila o núcleo C++ e depois compila o launcher .NET.
Ele inclui caminhos do ambiente de desenvolvimento original para LLVM-MinGW e
Scoop; se essas ferramentas estiverem em outro local, ajuste o `PATH` no script
ou configure-as no `PATH` do Windows antes de executar.

## Compilar

Na raiz de `Xbox 360 Runner`:

```powershell
 .\build.bat
```

Saídas principais:

- `native/build/x360core.dll`
- `src/Xbox360Runner/bin/Release/net10.0/Xbox360Runner.exe`

O projeto .NET copia a DLL nativa para a pasta de saída durante o build.

## Iniciar Forza Horizon

Na pasta `Xbox 360 Runner`:

```powershell
 .\src\Xbox360Runner\bin\Release\net10.0\Xbox360Runner.exe "..\Forza Horizon"
```

O launcher aceita a pasta do jogo (que deve conter `default.xex`) ou o caminho
direto para o XEX. A janela abre quando o runtime carrega o executável. O estado
de compatibilidade e os relatórios RE são gravados nos locais configurados pelo
launcher, incluindo `%LOCALAPPDATA%\YnixLabs\Xbox360Runner\`.
