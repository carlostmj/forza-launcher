# Status e Porting do Forza Horizon (Xbox 360)

Este documento documenta o histórico de engenharia reversa, os marcos já alcançados e os desafios ativos até a renderização do primeiro frame (`VdSwap`).

## Estado da execução em 29/11/2026

A meta atual é alcançar o menu principal, não apenas abrir a janela. O HLE de
critical sections foi corrigido após comparar os ordinais com a tabela de
exports do [Xenia](https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xboxkrnl/xboxkrnl_table.inc):
`0x012E` (`RtlInitializeCriticalSection`) e `0x012F`
(`RtlInitializeCriticalSectionAndSpinCount`) agora inicializam a estrutura;
`0x012B` é `RtlImageXexHeaderField`.

Na execução com essa correção, o título passou de 1,7 bilhão de instruções e
inicializou os engines e o ring buffer da GPU. O checkpoint mais recente registra
quatro eventos GPU (um `engine_init`, um `ring_buffer_init` e duas escritas MMIO),
sem pacotes PM4 identificados, `VdSwap` ou frame apresentado. A janela continua
mostrando a tela de diagnóstico do Runner. O checkpoint fica em
`%LOCALAPPDATA%\YnixLabs\Xbox360Runner\re_reports\latest_runtime_progress.json`.

---

## 1. Marcos Técnicos Conquistados

| Marco | Status | Detalhes |
|---|---|---|
| **Leitura e Decriptação do XEX2** | CONCLUÍDO | Decodificação de arquivos XEX2 com compressão básica e criptografia retail AES-128. |
| **Mapeamento de Memória Virtual** | CONCLUÍDO | Mapeamento das seções `.text`, `.rdata`, `.data`, `.pdata` do `default.xex`. |
| **Kernel HLE (High-Level Emulation)** | CONCLUÍDO | Mais de 60 chamadas do `xboxkrnl.exe` e `xam.xex` implementadas com sincronização de objetos. |
| **Virtual File System (VFS)** | CONCLUÍDO | Mapeamento de `game:\`, `\device\cdrom0\`, `\device\image\` para os arquivos reais no PC. |
| **Carregamento de Mídia do Jogo** | CONCLUÍDO | O jogo acessa com sucesso arquivos de mídia como `media\wheels\for_gt_05.zip`. |
| **Escalonamento Concorrente** | CONCLUÍDO | Até 19 threads ativas no escalonador cooperativo da CPU. |
| **Profundidade de Instruções** | **Mais de 1,7 bilhão de passos** | Execução longa com inicialização de engines e ring buffer observada; sem frame. |
| **Xenon RE Lab** | CONCLUÍDO | Investigação forense automática com desmontagem, histórico de 30 instruções, mapeamentos e callstack unwind. |

---

## 2. Falha histórica em `0x82A41F78`

### Contexto
Durante a execução da Thread T18, a função em `0x82A41E40` realiza o cálculo de propriedades e alinhamento de texturas Direct3D com base na tabela de formatos de textura do Xbox 360 localizada em `0x820025D8`.

### A Instrução Faltante
```assembly
0x82A41F78: lbzx r23, r10, r11
```
- `r11 = 0xFFFFFFFF820025D9`: Aponta para a tabela de propriedades de formato (1 byte por propriedade, 2 bytes por entrada de formato) em `.rdata`.
- `r10 = r26 << 1`: Deslocamento calculado via `rlwinm r10, r26, 1, 0, 30`.
- `r26 = 0xFFFFFFFF83315D38`: Em vez de conter o índice inteiro do formato (ex: `0x1A`), `r26` continha o endereço de um scratch buffer alocado na seção `.bss`.
- Como resultado:
  $$\text{EA} = 0x0662BA70 + 0x820025D9 = 0x8862E049$$
  O endereço `0x8862E049` não está mapeado no `GuestMemory`, disparando a interrupção de acesso inválido.

### Descobertas Forenses Recentes
1. **Tabela de Despacho em `0x82390000`:**
   Existe uma tabela com centenas de pares de ponteiros de funções (`fn`, `flags`) para tratamento de superfícies e formatos:
   - `0x8239CAC0: fn=0x82A41E40 flags=0x40006E03`
   - `0x8239CC38: fn=0x82A48608 flags=0x400BDF03`
   - `0x8239CC90: fn=0x82A4D298 flags=0x4000C003`
2. **Buffers de Scratch em `0x833158F8..0x83315E38`:**
   A função `0x82A48608` gerencia 6 buffers temporários colocados nos registradores `r14..r19`. O registrador `r18` aponta especificamente para `0x83315D38`.
3. **Tabela de Tamanho em `0x82002218`:**
   A tabela em `0x82002218` armazena os tamanhos de blocos e bytes por pixel de cada formato.

### Próximos Passos para Resolução
- Verificar onde a função chamadora em `0x82A4D298` ou `0x82A011D4` armazena o índice de formato no stack antes de chamar `0x82A41E40`.
- Corrigir a preservação dos registradores não-voláteis (`r14..r31`) e garantir que sign-extension de 32 para 64 bits não corrompa os cálculos de endereço de formato.
- Avançar até a chamada da rotina de swap de buffers gráficos (`VdSwap`) para exibir o primeiro frame renderizado.

## Estado da execucao em 30/11/2026

O registro mais recente e a tentativa 127, build `native/build-menu`, que
executou 213.677.463 instrucoes e parou em `0x823E5200` ao ler `r11=0` numa
rotina de heap. As tentativas 120-127 passam da falha de recurso em
`0x823FF9EC` apenas com uma sonda temporaria que mapeia uma pagina zerada em
`0x5C92B060`; essa pagina ainda nao contem o recurso correto e nao e uma
correcao final. Foram tambem implementados HLEs usados no caminho de boot para
`XamGetSystemVersion`, `NetDll_WSAStartup`, `NetDll_XNetStartup` e
`XamContentCreateEnumerator`, alem de `ldarx/stdcx.`.

O titulo emite dois pedidos `VdSwap`, mas a janela segue exibindo o painel de
diagnostico do Runner. Nao ha framebuffer, menu principal ou renderizacao
Xenos validados. O historico numerado de tentativas esta em
[`runtime-progress.md`](runtime-progress.md); evidencias 110-127 ficam em
`logs/menu_attempt110.*` a `logs/menu_attempt127.*`.

Atualizacao posterior: tentativas 127-131 repetem a falha de heap em `0x823E5200`.
O guest grava `+0,+4,+8` do bloco `0x3E02DA60`, mas a rotina posterior espera
um elo valido em `+0x0C`. Veja [runtime-progress.md](runtime-progress.md).

Tentativas 132-138: o titulo chama a enumeracao de conteudo com parametros
validos e trata corretamente `ERROR_NO_MORE_FILES`. A falha de heap persiste: o
bloco `0x3E02DA60` tem size 0 e links `Flink/Blink` nulos. A tentativa 135
incluiu semantica de `MEM_NOZERO` e backing cache para paginas descommitadas,
mas o bloco continuou igual porque essa pagina nao havia sido descommitada.
