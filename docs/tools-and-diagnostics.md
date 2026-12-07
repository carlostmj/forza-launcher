# Ferramentas de Diagnóstico e Engenharia Reversa

Este documento explica como utilizar as ferramentas de análise estática e dinâmica disponíveis em `native/tools/` para investigar o executável `default.xex` do Forza Horizon.

---

## 1. Ferramentas Disponíveis

### `dump_code.exe` (Desmontador PowerPC Específico)
- **Código:** `native/tools/dump_code.cpp`
- **Função:** Permite desmontar qualquer intervalo de endereços virtuais (`0x82000000..0x82E00000`) diretamente da memória do executável decriptado.
- **Como Usar:**
  Altere os endereços de início e fim no `main()` de `dump_code.cpp`:
  ```cpp
  for (uint32_t pc = 0x82A41E40; pc <= 0x82A41F80; pc += 4) {
      uint32_t insn = 0;
      mem.read_be32(pc, insn);
      std::printf("0x%08X: %s\n", pc, x360::disassemble_ppc_insn(pc, insn).c_str());
  }
  ```
  Compile e execute:
  ```powershell
  cd "C:\Users\Carlos\Desktop\Forza Horizon PC\Xbox 360 Runner\native"
  clang++ -O2 -std=c++23 -Iinclude -o tools/dump_code.exe tools/dump_code.cpp src/aes128.cpp src/xex2_loader.cpp src/guest_memory.cpp src/xenon_re_lab.cpp -static
  .\tools\dump_code.exe
  ```

### `dump_table.exe` (Analisador de Tabelas e Ponteiros)
- **Código:** `native/tools/dump_table.cpp`
- **Função:** Varre a memória do executável procurando tabelas de despacho de funções, referências cruzadas (xref) a funções e tabelas de constantes em `.rdata` e `.data`.

---

## 2. Inspeção Dinâmica com o Xenon RE Lab

Quando ocorrer uma falha durante a execução do jogo via `Xbox360Runner.exe`, examine o arquivo de log gerado no diretório do executável:
`re_lab_fault_investigation.log`

Ele contém o estado dos 32 registradores GPRs, SPRs (`LR`, `CTR`, `CR`, `XER`), histórico de 30 instruções e mapeamentos próximos ao endereço de falha.
