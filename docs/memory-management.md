# Gerenciamento de Memória do Guest

O Xbox 360 possui 512 MB de memória GDDR3 unificada compartilhada entre CPU e GPU. O espaço de endereçamento virtual da CPU é de 32 bits (`0x00000000` a `0xFFFFFFFF`).

## Layout de Memória Virtual

- `0x82000000 - 0x83000000`: Seções de código `.text` e dados `.rdata`, `.data` do executável `default.xex`.
- `0x83000000 - 0x84000000`: Seção `.bss` e dados globais não inicializados.
- `0x70000000 - 0x7FFFFFFF`: Stacks das threads do guest (alocadas dinamicamente para cada thread criada).
- `0x00010000 - 0x1FFFFFFF`: Heap do guest e buffers dinâmicos (`XexAllocatePool`, `NtAllocateVirtualMemory`).
- `0xC0000000 - 0xDFFFFFFF`: Faixas físicas mapeadas para GPU / comandos de renderização Direct3D.

## Endianness

> [!WARNING]
> O Xenon é **Big-Endian**, enquanto o processador hospedeiro x86-64 do PC é **Little-Endian**.
> Todas as leituras e escritas de 16, 32 e 64 bits em `GuestMemory` utilizam rotinas de conversão de bytes (`read_be32`, `write_be32`, `read_be16`, `write_be64`).

## Falhas de Leitura e Escrita Inválida

Se uma instrução da CPU tentar acessar um endereço que não foi alocado nem mapeado na memória virtual do guest, `GuestMemory` recusa a operação e notifica imediatamente a CPU.
Essa interrupção aciona o **Xenon RE Lab**, que registra todo o contexto da CPU e da thread para investigação forense.
