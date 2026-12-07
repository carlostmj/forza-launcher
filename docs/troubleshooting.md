# Guia de Resolução de Problemas (Troubleshooting)

Este guia foi elaborado para que futuros desenvolvedores e agentes de IA compreendam a metodologia de diagnóstico e correção de falhas de CPU, memória e kernel no emulador Xenon para Forza Horizon.

---

## 1. Falhas de Memória (Memory Errors)

### Sintoma: `INVALID MEMORY READ` / `INVALID MEMORY WRITE`
O emulador interrompe a execução com código de parada `CpuStopReason::UnmappedMemory` ou `CpuStopReason::UnmappedFetch`.

#### Como Diagnosticar:
1. **Verifique o Relatório Forense Automático do Xenon RE Lab:**
   - O relatório completo é gerado no console (`stderr`) e salvo automaticamente em:
     `C:\Users\Carlos\Desktop\Forza Horizon PC\Xbox 360 Runner\src\Xbox360Runner\bin\Release\net10.0\re_lab_fault_investigation.log`.
2. **Identifique o Endereço de Falha (Target Addr):**
   - Na Seção 2 (`DECODED INSTRUCTION & EFFECTIVE ADDRESS BREAKDOWN`), veja a fórmula do cálculo do endereço efetivo (ex: `EA = rA + rB` ou `EA = rA + disp`).
3. **Classifique a Causa Raiz:**
   - **Caso A (Offset fora de buffer / Page Boundary):** Se o endereço estiver a poucos bytes ou páginas de uma faixa já alocada (verifique a Seção 9 `NEARBY MEMORY MAPPINGS`), a causa mais provável é falta de alocação de guard page ou tamanho insuficiente do heap.
   - **Caso B (Ponteiro Nulo ou Baixo - `0x00000000..0x00010000`):** Uma função anterior retornou `NULL` ou falhou silenciosamente, e o código tentou dereferenciá-la. Verifique o valor de retorno (`r3`) das últimas chamadas de API do kernel na Seção 7.
   - **Caso C (Ponteiro Inválido por Sign Extension - `0xFFFFFFFF8xxxxxxx`):** Em PowerPC 64-bit, ponteiros de 32 bits no espaço superior (`>= 0x80000000`) podem ser inadvertidamente convertidos com sinal (`int32_t` para `int64_t`), preenchendo os 32 bits superiores com `0xFFFFFFFF`. Se uma instrução como `rlwinm` ou `add` somar esse registrador sem truncar para 32 bits, o endereço efetivo resultante é corrompido.
   - **Caso D (Troca de Registradores / Erro de Lógica):** Um registrador que deveria conter um índice inteiro (ex: 0..63) contém um ponteiro para um buffer de memória `.bss` (ex: `0x83315D38`), gerando um endereço resultante em faixas inexistentes (`0x8862E049`).

---

## 2. Falhas do Processador (Processor / CPU Emulation Errors)

### Sintoma A: `CpuStopReason::UnsupportedInstruction`
A CPU encontrou um opcode ou extensão de instrução ainda não implementada no interpretador `xenon_cpu.cpp`.

#### Como Corrigir:
1. Veja o log de erro: `Unsupported opX xo=Y (0xINSN) at PC 0xADDR`.
2. Consulte o manual oficial *PowerPC Microprocessor Family: The Programming Environments for 32-Bit Microprocessors* ou o manual de extensões VMX128 da IBM.
3. No arquivo `native/src/xenon_cpu.cpp`, adicione o caso correspondente no `switch (op)` ou `switch (xo)` do interpretador.
4. Lembre-se sempre de:
   - Respeitar a convenção de bits PowerPC (Bit 0 é o MSB!).
   - Se a instrução possuir o bit de gravação (`Rc=1`), atualizar o Condition Register com `update_cr0(cpu.cr, ...)`.
   - Considerar se a operação afeta bits do `XER` (`CA` carry, `OV` overflow, `SO` summary overflow).

### Sintoma B: Loops Infinitos ou Desvios Incorretos
O jogo entra em loop ou salta para rotinas de tratamento de erro (`0x80004005` / `E_FAIL`).

#### Como Diagnosticar:
1. Verifique as instruções de comparação (`cmp`, `cmpi`, `cmpl`, `cmpli`).
2. Confirme o comportamento da função de avaliação de desvio `eval_bo_bi(bo, bi, cr, ctr)`:
   - `bo`: Bits de controle de decremento de `ctr` e teste de condição `cr`.
   - `bi`: Índice do bit no Condition Register (`0..31`).
3. Verifique se instruções com `.` (ex: `rlwinm.`, `and.`, `add.`) atualizaram corretamente o campo `cr0` (especialmente o bit EQ / bit 2).

---

## 3. Falhas do Kernel e APIs HLE

### Sintoma: Threads Congeladas em Wait (`Waiting on handle 0x...`)
Todas as threads do guest ficam suspensas aguardando objetos de sincronização (`STATUS_WAIT_0`).

#### Como Diagnosticar:
1. Veja a Seção 8 do relatório do Xenon RE Lab (`THREAD EXECUTION STATE & SCHEDULER OVERVIEW`).
2. Se múltiplas threads estiverem esperando pelo mesmo handle de evento ou semáforo, verifique se a thread produtora chamou `KeSetEvent`, `NtSetEvent` ou `NtReleaseSemaphore` e se o sinalizador foi mantido de acordo com `manual_reset`.
3. Para chamadas não implementadas, procure por logs com a tag `[STUB]` ou `[UNIMPLEMENTED]` no console.
