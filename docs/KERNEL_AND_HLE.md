# Kernel HLE e Virtual File System (VFS)

O subsistema de Kernel HLE (`native/include/xenon_kernel.hpp` e `native/src/xenon_kernel.cpp`) reproduz as interfaces de sistema do Xbox 360 necessárias para inicializar e rodar o jogo.

---

## 🗂️ 1. Virtual File System (VFS)

O jogo utiliza caminhos virtuais do sistema operacional do Xbox 360 (`XBOX_PATH`). O VFS traduz esses caminhos para o disco rígido do host Windows de forma segura.

### Mapeamento Padrão de Dispositivos:
- `game:\` $\rightarrow$ Pasta onde está o jogo (`C:\Users\Carlos\Desktop\Forza Horizon PC\Forza Horizon`)
- `\Device\Cdrom0\` $\rightarrow$ Diretório do jogo
- `\Device\Image\` $\rightarrow$ Diretório do jogo
- `d:\` $\rightarrow$ Diretório do jogo
- `\Device\Harddisk0\Cache0` $\rightarrow$ Partição de cache temporária do console (usada por Forza Horizon para cache de shaders e assets)

### Suporte a IOCTLs de Disco:
- `0x00070000` (`IOCTL_DISK_GET_DRIVE_GEOMETRY`): retorna 512 bytes por setor.
- `0x00074004` (`IOCTL_DISK_GET_PARTITION_INFO`): retorna tamanho de partição de 512 MB.
- `IoDismountVolumeByFileHandle` (Ordinal `0x003C`): desmonta volumes virtuais com sucesso.

---

## 🔌 2. Principais APIs HLE Implementadas

- **Gerenciamento de Threads e Sincronização**:
  - `KeDelayExecutionThread`: delays cooperativos e sleeps de thread.
  - `NtCreateEvent`, `NtSetEvent`, `NtClearEvent`, `NtWaitForSingleObjectEx`.
  - `NtCreateSemaphore`, `NtReleaseSemaphore`.
  - `KeSetBasePriorityThread`, `KeResumeThread`, `KeSuspendThread`.
- **Memória Virtual**:
  - `NtAllocateVirtualMemory`, `NtFreeVirtualMemory`.
  - `MmAllocatePhysicalMemoryEx`, `MmFreePhysicalMemoryEx`.
- **E/S e Arquivos**:
  - `NtCreateFile`, `NtOpenFile`, `NtReadFile`, `NtWriteFile`, `NtClose`.
  - `NtQueryInformationFile`, `NtSetInformationFile`.
- **Depuração e Diagnósticos**:
  - `DbgPrint`, `RtlAssert`.
- **GPU e Apresentação de Quadros**:
  - `VdSwap`: intercepta a troca de buffer frontal da GPU (`Xenos`). Quando o jogo desenha e apresenta um quadro, o callback de frame é acionado e notifica a janela `GameWindow` no C#.
