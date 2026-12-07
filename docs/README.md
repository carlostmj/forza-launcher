# Xbox 360 Runner - Xenon Runtime e arquitetura

Esta documentação serve como guia técnico completo para desenvolvedores e agentes de IA que continuarem o desenvolvimento deste projeto.

## Visão Geral do Projeto

O objetivo do **Xbox 360 Runner** é executar jogos de Xbox 360 no Windows PC através de uma camada de tradução e emulação chamada **Xenon Runtime** (`x360core.dll` e `Xbox360Runner.exe`). O Forza Horizon (`default.xex`) é o primeiro jogo usado para validar o runtime; os documentos específicos dele ficam separados das instruções gerais do Runner.

### Estrutura de Diretórios
 - Pasta de trabalho:
  - `Forza Horizon/`: Arquivos do jogo extraídos (`default.xex`, mídia e dados).
  - `Xbox 360 Runner/`: Código-fonte do runtime, em C# (.NET 10) e C++23.
    - `docs/`: Documentação técnica e tutoriais passo a passo.
    - `native/`: Camada nativa em C++23 (`x360core.dll` e ferramentas de análise).
      - `include/`: Headers do kernel Xenon, CPU, memória, VFS e RE Lab.
      - `src/`: Implementação dos módulos do emulador.
      - `tools/`: Ferramentas auxiliares de desmontagem e depuração.
    - `build/`: Saídas geradas da build nativa.
    - `tools/`: Utilitários e entradas de diagnóstico locais.
    - `scripts/analysis/`: Scripts Python auxiliares.
    - `src/`:
      - `Xbox360Runner/`: Host de linha de comando CLI (.NET 10 C#) que executa o jogo via `x360core.dll`.

Use [build.md](build.md) para compilar e iniciar o jogo. Para scripts Python,
consulte [../scripts/README.md](../scripts/README.md).

---

## Índice Completo de Documentação

1. **[Guia de Build e Compilação](build.md)**
   - Requisitos de toolchain (Clang 23, Ninja, Scoop, .NET 10).
   - Comandos de build para C++ nativo e C# gerenciado.
   - Execução do jogo via CLI.

2. **[Guia de Resolução de Problemas (Troubleshooting)](troubleshooting.md)**
   - Diagnóstico de falhas de memória (`UnmappedMemory`, buffer overflow, sign extension).
   - Diagnóstico de falhas de processador (instruções não suportadas, avaliação de saltos `eval_bo_bi`, condição `cr0`).
   - Diagnóstico de falhas de kernel e sincronização de threads (`STATUS_WAIT_0`).

3. **[Emulação da CPU Xenon (PowerPC 64-bit)](cpu-emulation.md)**
   - Registradores GPRs (`r0..r31`) e convenções do ABI.
   - Registradores especiais SPRs (`LR`, `CTR`, `CR`, `XER`) e extensões VMX128.
   - Convenção de numeração de bits PowerPC (Bit 0 = MSB).
   - Semântica de instruções com gravação (`Rc=1`) e rotações (`rlwinm`).

4. **[Gerenciamento de Memória do Guest](memory-management.md)**
   - Espaço de endereçamento virtual de 512 MB.
   - Layout de memória (`.text`, `.rdata`, `.bss`, stack, heap, buffers físicos de GPU).
   - Conversões de Endianness (Big-Endian para Little-Endian).

5. **[Laboratório de Investigação de Falhas (Xenon RE Lab)](fault-investigation.md)**
   - Detalhamento das 9 seções do relatório automático.
   - Histórico de 30 instruções e registradores alterados.
   - Callstack unwind e inspeção de mapeamentos próximos.

6. **[Subsistema Gráfico e Emulação da GPU (Xenos)](graphics-and-gpu.md)**
   - Funcionamento da GPU Xenos e 10 MB de eDRAM.
   - Command Ring Buffer (pacotes PM4).
   - APIs de vídeo (`VdInitGraphicsContainer`, `VdSwap`).
   - Tiling e apresentação de imagem na janela.

7. **[Arquitetura do Xbox 360 Runner](runner-and-launcher.md)**
   - Estrutura do host CLI e da camada nativa do runtime.
   - Camada P/Invoke (`X360Bridge.cs`).
   - Ciclo de vida do escalonador por fatias.

8. **[Ferramentas de Diagnóstico e Engenharia Reversa](tools-and-diagnostics.md)**
   - Como usar `dump_code.exe` para desmontar rotinas específicas.
   - Como usar `dump_table.exe` para analisar tabelas de formatos e despacho.
   - Leitura de relatórios `re_lab_fault_investigation.log`.

9. **[Status e Porting do Forza Horizon](forza-horizon-porting.md)**
   - Marcos atingidos (44.238.252 instruções executadas).
   - Análise detalhada do erro em `0x82A41F78`.
   - Rastreamento dos registradores de formato e buffers temporários.

10. **[Roteiro até o Primeiro Frame (First Frame Roadmap)](first-frame-roadmap.md)**
    - Checklist estruturado em 5 fases para atingir `VdSwap` e exibição do jogo.

11. **[Kernel e HLE](KERNEL_AND_HLE.md)**
    - Tabela de chamadas de sistema e orquestração de threads.
