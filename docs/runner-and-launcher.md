# Arquitetura do Xbox 360 Runner (.NET 10 + C#)

Este documento descreve a estrutura dos aplicativos hospedeiros que inicializam e executam a camada nativa `x360core.dll`.

---

## 1. Host de execução

### `Xbox360Runner.exe` (CLI Host)
- **Localização:** `src/Xbox360Runner/`
- **Compilado em:** `src/Xbox360Runner/bin/Release/net10.0/Xbox360Runner.exe`
- **Função:** Executável leve de linha de comando para testes automatizados, depuração rápida e análise forense contínua.
- **Uso:**
  ```powershell
  cd "C:\Users\Carlos\Desktop\Forza Horizon PC\Xbox 360 Runner\src\Xbox360Runner\bin\Release\net10.0"
  .\Xbox360Runner.exe "C:\Users\Carlos\Desktop\Forza Horizon PC\Forza Horizon\default.xex"
  ```

---

## 2. Camada de Interoperabilidade P/Invoke (`X360Bridge.cs`)

A comunicação entre o código gerenciado C# e o motor nativo C++ (`x360core.dll`) é realizada através de funções exportadas em C (`extern "C"`):

```csharp
[DllImport("x360core.dll", CallingConvention = CallingConvention.Cdecl)]
public static extern int x360_init_runtime();

[DllImport("x360core.dll", CallingConvention = CallingConvention.Cdecl)]
public static extern int x360_load_xex(string xexPath);

[DllImport("x360core.dll", CallingConvention = CallingConvention.Cdecl)]
public static extern int x360_run_step_slice(ulong steps, out CpuRunResult result);

[DllImport("x360core.dll", CallingConvention = CallingConvention.Cdecl)]
public static extern void x360_shutdown_runtime();
```

---

## 3. Ciclo de Execução do Runner

```mermaid
flowchart TD
    A["Início: Xbox360Runner.exe"] --> B["x360_init_runtime()"]
    B --> C["x360_load_xex(default.xex)"]
    C --> D["Decodificação XEX2 + AES-128"]
    D --> E["Mapeamento de Seções no GuestMemory"]
    E --> F["Abertura da Janela de Exibição (1280x720)"]
    F --> G["Loop de Fatias de Execução: x360_run_step_slice()"]
    G --> H{"Interrupção ou Falha?"}
    H -- Não --> G
    H -- Sim --> I["Xenon RE Lab: Relatório Forense"]
    I --> J["Fim de Execução"]
```

1. **Inicialização do Runtime:** Aloca estruturas do Kernel HLE, memória guest de 512 MB e monta o Virtual File System (VFS).
2. **Carga do XEX:** Descriptografa os blocos LZX do executável `default.xex`, resolve símbolos importados (`xboxkrnl.exe`, `xam.xex`) e configura o stack da Thread 0.
3. **Abertura da Janela:** Cria a janela de exibição nativa do DirectX/Win32 para exibição dos quadros.
4. **Fatias de Escalonamento (Execution Slices):** Executa fatias de até 1.000.000 de instruções por iteração, alternando cooperativamente entre as threads ativas do Xbox 360.
