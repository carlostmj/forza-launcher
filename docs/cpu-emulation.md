# Emulação da CPU Xenon (PowerPC 64-bit)

A CPU do Xbox 360 ("Xenon") é baseada na arquitetura IBM PowerPC de 64 bits com extensões VMX128 (vetoriais de 128 registradores de 128 bits).

## Arquitetura e Registradores

- **GPR (General Purpose Registers):** `r0` até `r31` (64-bit cada, armazenados em `cpu.gpr[32]`).
  - `r1`: Stack Pointer (GSP)
  - `r2`: Table of Contents (TOC) pointer
  - `r3..r10`: Passagem de parâmetros e retornos de funções.
  - `r13`: Ponteiro para o TEB/PCR do guest (Thread Environment Block).
- **SPRs (Special Purpose Registers):**
  - `LR`: Link Register (endereço de retorno).
  - `CTR`: Count Register (contador para loops e jumps indiretos `bcctr`).
  - `CR`: Condition Register (32 bits divididos em 8 campos `cr0` a `cr7` de 4 bits cada).
  - `XER`: Fixed-Point Exception Register (bits de Carry e Overflow: `SO`, `OV`, `CA`).
- **VMX128:** 128 registradores vetoriais SIMD de 128 bits (`cpu.vr[128]`).

## Convenção de Numeração de Bits PowerPC vs x86

> [!IMPORTANT]
> Na arquitetura IBM PowerPC, os bits são numerados do **Mais Significativo (MSB)** para o **Menos Significativo (LSB)**:
> - Bit 0 = MSB (`0x80000000` em 32-bit ou `0x8000000000000000` em 64-bit)
> - Bit 31 = LSB (`0x00000001` em 32-bit)
>
> Em x86/C++, o bit 0 é tradicionalmente o LSB. No emulador `xenon_cpu.cpp`, as máscaras e shifts convertem rigorosamente essa notação.

### Condition Register (CR)
Cada campo do CR possui 4 bits:
- Bit 0: **LT** (Less Than / Menor que zero)
- Bit 1: **GT** (Greater Than / Maior que zero)
- Bit 2: **EQ** (Equal / Igual a zero)
- Bit 3: **SO** (Summary Overflow)

Para instruções com o bit de gravação ativado (`Rc=1`, ex: `rlwinm.`, `add.`, `subf.`):
- `cr0` é atualizado comparando o resultado com 0.
- Bit EQ é ligado se o resultado for 0.

### Instruções de Rotação e Máscara (`rlwinm` / `rlwimi`)
- `rlwinm rA, rS, SH, MB, ME`:
  1. Rotaciona `rS` à esquerda por `SH` bits (32 bits).
  2. Aplica a máscara gerada de `MB` até `ME`.
  3. Se `MB <= ME`, a máscara é contígua entre `MB` e `ME`.
  4. Se `MB > ME`, a máscara envolve o fim do registro (bits de `0..ME` e `MB..31` são 1, o intervalo central é 0).
  5. Escreve o resultado em `rA` com zeros nos 32 bits superiores.
  6. Se `Rc=1`, atualiza `CR0`.
