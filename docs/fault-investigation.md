# Laboratório de Investigação de Falhas (Xenon RE Lab)

O **Xenon RE Lab** é um subsistema forense integrado diretamente ao `x360core.dll` (`xenon_re_lab.cpp` e `xenon_re_lab.hpp`). Ele é acionado automaticamente em qualquer violação de acesso à memória (leitura, escrita ou busca de instrução não mapeada).

## As 9 Seções do Relatório de Falha

Quando ocorre uma falha, o relatório detalhado é impresso no `stderr` com 9 blocos de análise:

1. **Janela de Desmontagem:** Exibe a instrução faltante e as 30 instruções anteriores executadas pela thread, permitindo ver o fluxo exato de controle que antecedeu o erro.
2. **Instrução Decodificada e Endereço Efetivo (EA):** Desmontagem mnemônica completa com os registradores envolvidos e a fórmula de cálculo do endereço (ex: `lbzx r23, r10, r11` -> `EA = r10 + r11`).
3. **Valores de Todos os GPRs:** Estado de `r0` a `r31` no exato momento da falha.
4. **Registradores de Controle (SPRs):** Valores de `LR`, `CTR`, `CR` e `XER`.
5. **Histórico de Alterações dos Registradores Envolvidos:** Rastreia as últimas instruções que escreveram nos registradores usados no cálculo do endereço.
6. **Região de Memória de Origem dos Ponteiros:** Classifica onde cada ponteiro relevante se localiza (`.text`, `.rdata`, `.bss`, `Stack`, `Heap` ou `Unmapped`).
7. **Últimas Chamadas de APIs do Kernel:** Histórico das chamadas HLE efetuadas recentemente (`NtCreateEvent`, `KeSetEvent`, `XexGetProcedureAddress`, etc.).
8. **Thread Responsável:** ID da thread do guest, identificador do handle e endereço do stack base.
9. **Mapeamentos de Memória Próximos:** Procura no catálogo de memória páginas ativas imediatamente antes e depois do endereço de falha para determinar se ocorreu transbordamento de buffer (*buffer overflow*) ou acesso a ponteiro nulo/lixo.
