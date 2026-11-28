# Forza Launcher

![Forza Launcher Banner](assets/banner.jpg)

> Launcher e runtime nativo em **C++** + **.NET 10** com o objetivo de gerar um **executável único de inicialização (`Xbox360Runner.exe`)** para carregar e iniciar o jogo diretamente no Windows.

---

## Objetivo do Projeto

Construir uma camada de execução leve e modular que compila o núcleo nativo (`x360core.dll`) e o empacota junto ao executável `.NET` (`Xbox360Runner.exe`), responsável por resolver caminhos, montar o VFS, carregar o binário XEX2 e iniciar o jogo.

---

## Estrutura do Repositório

```text
Forza Launcher/
├── assets/
│   └── banner.jpg              # Banner do projeto
├── native/                     # Núcleo nativo em C++ (CMake + Ninja)
│   ├── include/                # Headers (x360_api, xenon_cpu, xenon_kernel, xenon_vfs, xex2_loader, aes128)
│   ├── src/                    # Implementação C++ da CPU, memória, kernel, VFS e loader
│   ├── tests/                  # Testes nativos (x360_vfs_tests)
│   └── CMakeLists.txt
├── src/
│   └── Xbox360Runner/          # Executável .NET 10 (OutputType: Exe)
│       ├── NativeCore.cs       # P/Invoke para x360core.dll
│       ├── Program.cs          # Ponto de entrada do launcher
│       └── Xbox360Runner.csproj
├── build.bat                   # Compila x360core.dll (Release) e Xbox360Runner.exe (.NET 10)
└── atualizar_github.bat        # Atalho para commitar e enviar atualizações para o GitHub
```

---

## Como Compilar o Executável

### Pré-requisitos
- **CMake** + **Ninja** + **LLVM/MinGW (`clang++` x86_64)**
- **.NET 10 SDK**

### Build completo
Execute `build.bat` na raiz do projeto:

```bat
build.bat
```

O script irá:
1. Compilar o núcleo nativo em `native/build/x360core.dll` (Release).
2. Compilar o executável em `src/Xbox360Runner/bin/Release/net10.0/Xbox360Runner.exe` copiando automaticamente a `x360core.dll`.

---

## Atualizar no GitHub

Para enviar alterações locais para o repositório, basta executar:

```bat
atualizar_github.bat
```

---

## Créditos

- **Autor:** [Carlos (@carlostmj)](https://github.com/carlostmj)
