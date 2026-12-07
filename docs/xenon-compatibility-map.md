# Mapa de compatibilidade Xenon para o Runner

Este documento orienta a implementacao do runtime que falta para o Forza Horizon chegar ao menu. Os projetos em `research/references/` sao fontes de consulta isoladas; nenhum codigo deles foi incorporado ao Runner.

## Evidencia nova: a falha atual toca um shader

O XEX carregado contem a palavra `0x102A1101` em uma estrutura que depois vai parar em um caminho de calculo de endereco, causando a leitura invalida em `0x5BAF8B85`. A referencia FH1 ReImagined identifica `0x102A1101` como magic de shader de vertice D3D Xbox 360 (e `0x102A1100` como shader de pixel). O formato comeca com um cabecalho de `0x24` bytes; seus campos seguintes sao tamanhos/offsets da parte virtual, tabela de constantes, definicoes e descricao do shader.

Isso explica que a palavra nao e um ponteiro comum, mas ainda nao prova por que o caminho em `0x829EDE0C` a usa como deslocamento. O proximo passo e conferir o tipo/forma do objeto no caller e implementar o comportamento correspondente (provavelmente caminho de shader/objeto D3D), em vez de mapear `0x5BAF8B85`.

A tentativa 41 mostrou o registro de origem em `0x8219EA9C`: `00007050 00001009 70153003 00001200`; depois a montagem do registro gravou `0x70153003` em `0x6017BFC4` e a copia escreveu-o em `0x4B857840`. A tentativa segue parando em `lwz` no PC `0x82A7D784`; nenhum frame foi exibido.

## O que o caminho de recompilacao ensina

FH1 ReImagined e XenonRecomp convertem PowerPC para codigo nativo antes da execucao. Isso ajuda a analisar instrucoes e limites de descoberta de funcoes, mas nao oferece um runtime intercambiavel: o projeto FH1 depende de kernel/XAM, memoria, audio, entrada e GPU Xenos durante a execucao. A arquitetura funcional requer as duas partes:

1. CPU Xenon correta: instrucoes, registradores, flags, excecoes e sincronizacao.
2. Plataforma Xbox 360: exports do kernel/XAM, enderecamento de memoria e hardware como Xenos/XMA.

O Runner atualmente usa interpretacao. A diferenca principal nao e apenas velocidade: o fluxo do jogo depende de uma implementacao substancial do runtime e da GPU.

## Matriz CPU / plataforma

| Area | Contrato a implementar/validar | Estado local / evidencia |
|---|---|---|
| GPR e ABI | 32 GPRs de 64 bits; instrucoes PPC de 32 bits e operacoes de 64 bits precisam ter extensao e overflow corretos; `r1`, `r2`, `r13`, LR, CTR, CR e XER preservam convencoes do guest. | Interpretador existe; continuar auditoria diferencial por instrucao. |
| Big-endian | Load/store escalares leem/escrevem bytes BE; vetores seguem o layout Xenon/VMX128 (nao converter lanes por intuicao). | `GuestMemory` BE ja implementado. |
| PPC integer | Rotacoes e mascaras PPC usam bit numbering MSB-first (`rlwinm` etc.); shifts, carry, compares e update forms como `stwu` devem atualizar apenas o destino arquitetural. | `rlwinm` e `stwu` ja foram exercitados no boot, ainda faltam vetores de conformidade amplos. |
| FPU | FMA, NaN, signed zero, arredondamento, excecoes e flush-to-zero diferem do host. | Risco relevante para fisica/boot mais adiante. |
| VMX128 | 128 registradores de 128 bits; codificacao estendida de VD/VA/VB; loads/stores left/right, permutes, packs, sums e lanes devem respeitar ordem Xenon e excecoes numericas. | Boot usa extensoes; formato alto do registrador e alguns opcodes ja foram corrigidos. |
| Threads/atomicos | Scheduler, wait objects, critical sections, interlocked operations, barriers e TLS devem preservar sincronizacao real do guest. | HLE parcial; 19 threads observadas, varios HLEs simplificados ainda exigem auditoria. |
| Memoria virtual/fisica | Aliases de `0xA0000000..0xBFFFFFFF`, `0xC0000000..0xDFFFFFFF` e `0xE0000000..0xFFFFFFFF`; allocator fisico respeita page size, limites, alinhamento e alias para mesma memoria. | Implementacao atual cria paginas esparsas por endereco retornado, sem um modelo unificado comprovado de aliases. |
| Exports kernel/XAM | Ordinais, retorno, structs BE, status NT, eventos e efeitos laterais; nao retornar sucesso generico sem cumprir contrato. | Import resolution funciona, mas HLE ainda incompleto. |
| GPU Xenos | D3D9 Xbox 360, command processor PM4, shader microcode, textura/tile, EDRAM, resolve/readback e apresentacao. | Ring e buffers sao detectados; PM4/Xenos nao e executado. |
| Outros coprocessadores | XMA/audio e XAM/media/Kinect imports precisam de stub com resultado correto ou implementacao minima rastreavel. | Parcial; XMediaFacade e arquivos auxiliares carregam. |

## Ordem de trabalho sugerida para chegar ao menu

1. Identificar o objeto shader em torno de `0x6017EAC8` e o caller do caminho que para em `0x82A7D784`; confirmar se `0x102A1101` e magic de vertex shader nesse contexto.
2. Corrigir o contrato de memoria/alocacao ou o fluxo do parser somente depois de confirmar qual objeto deveria existir e onde.
3. Executar novamente e registrar o primeiro novo PC/erro. Avanco de instrucoes sem nova etapa funcional nao e criterio de progresso.
4. Implementar a fatia minima do caminho D3D/Xenos que produz o menu: shader fetch, estado PM4, target de render, resolve e apresentacao.
5. Validar visualmente o frame real; a tela de diagnostico nao conta.

## Referencias locais baixadas

- `research/references/FH1-ReImagined.zip` e extraido em `research/references/FH1-ReImagined/`.
- `research/references/XenonRecomp.zip` e extraido em `research/references/XenonRecomp/`.
- `research/references/Xenia.zip` e extraido em `research/references/Xenia/`.

Fontes publicas consultadas:

- [FH1 ReImagined README](https://github.com/FH1-ReImagined/ForzaHorizon1-ReImagined): recompilacao estatica e arquitetura geral.
- [FH1 formato de shaders](https://github.com/FH1-ReImagined/ForzaHorizon1-ReImagined/blob/main/docs/shader_prebuild.md): magic e layout do blob de shader.
- [XenonRecomp README](https://github.com/hedge-dev/XenonRecomp): limites de conversao PPC e ausencia de runtime.
- [Xenia memory map](https://github.com/xenia-project/xenia/blob/master/src/xenia/memory.cc) e [Xbox kernel memory](https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xboxkrnl/xboxkrnl_memory.cc): aliases e alocacao fisica como referencia de comportamento.
