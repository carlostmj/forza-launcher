# Xbox 360 Runner

![Xbox 360 Runner Banner](assets/banner.png)

> Runtime para Xbox 360 em **C++** + **.NET 10**, com o executável `Xbox360Runner.exe` para carregar e iniciar jogos diretamente no Windows. O Forza Horizon é o primeiro alvo de validação.

---

## Objetivo do Projeto

Construir um runtime leve e modular que compila o núcleo nativo (`x360core.dll`) e o empacota junto ao executável `.NET` (`Xbox360Runner.exe`), responsável por resolver caminhos, montar o VFS, carregar binários XEX2 e executar jogos de Xbox 360.

---

## Estrutura do Repositório

```text
Xbox 360 Runner/
├── assets/
│   └── banner.jpg              # Banner do projeto
├── docs/                       # Guias técnicos e documentação da build
├── scripts/analysis/           # Scripts Python auxiliares de análise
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
```

Os scripts Python são auxiliares e não fazem parte do build do Runner. Consulte
[scripts/README.md](scripts/README.md) para a lista e
[docs/README.md](docs/README.md) para o índice da documentação.

---

## Como Compilar o Executável

O Runner mantém perfis XEX e resultados do RE Lab por jogo. Veja
[docs/game-compatibility-database.md](docs/game-compatibility-database.md) para
consultar o catálogo local e o conhecimento de APIs confirmado.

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

## Créditos

- **Desenvolvido por:** [Carlos (@carlostmj)](https://github.com/carlostmj)
- **Organização:** [Ynix Labs](https://github.com/ynix-labs)
