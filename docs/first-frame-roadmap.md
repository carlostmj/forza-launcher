# Meta: menu principal do Forza Horizon

Este e o roteiro ativo para alcancar e exibir o menu principal real do Forza Horizon.

## Criterio de conclusao

- A imagem do menu principal aparece na janela.
- O frame vem do back-buffer do jogo, nao da tela de diagnostico do Runner.
- O runtime chega ao menu sem falha do guest.

Abrir a janela, avancar instrucoes ou chamar `VdSwap` sem a imagem correta nao conclui a meta.

## Estado observado

- O XEX carrega e o runtime executa codigo do titulo. A janela aberta ainda e diagnostica.
- O HLE de critical sections foi corrigido: `0x012E` inicializa critical sections, `0x012F` inicializa com spin count, e `0x012B` e `RtlImageXexHeaderField`. A [tabela de exports do Xenia](https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xboxkrnl/xboxkrnl_table.inc) confirma esses ordinais.
- A fatia de `25.000.000` instrucoes e so uma chamada do escalonador para atualizar a janela. O loop repete as fatias e nao tem limite total. Uma tentativa chegou a 1,45 bilhao; outra passou de 475 milhoes. O numero de instrucoes sozinho nao comprova progresso ate o menu.
- O scanner localiza o ring buffer e le cabecalhos PM4, incluindo chamadas a buffers indiretos. Ainda nao executa comandos Xenos, cria render targets ou desenha pixels.
- O checkpoint `latest_runtime_progress.json` agora e salvo a cada 30 segundos para diminuir o custo de I/O. Os logs de execucao ficam em `logs/`.
- Uma tentativa intermediaria usou campos de diagnostico deslocados; seu relatorio PM4 nao e valido. A correcao foi compilada e uma nova tentativa foi iniciada para produzir dados confiaveis.
- Nenhum `VdSwap` ou frame do jogo foi observado ate agora.

## Etapas

1. [x] Reproduzir desde o inicio com log e relatorio correspondentes; capturar chamadas, threads e eventos GPU.
2. [ ] Corrigir erros de CPU Xenon/VMX128 com semantica validada.
3. [ ] Validar sincronizacao do kernel, eventos e threads.
4. [ ] Validar leitura de arquivos e dados de inicializacao do jogo.
5. [ ] Implementar inicializacao D3D, formatos, texturas e render targets.
6. [ ] Interpretar comandos PM4, estado da GPU Xenos e back-buffer.
7. [ ] Apresentar o back-buffer real na janela e comprovar o primeiro frame.
8. [ ] Continuar ate o menu principal e confirmar a imagem visualmente.

## Regra de progresso

Marcar uma etapa como concluida somente com evidencia reproduzivel. Registrar o build, PC, total de instrucoes, resultado e caminho do relatorio em `forza-horizon-porting.md`.

## Atualizacao do estado em 30/11/2026

- Build atual parou na tentativa 127 em 213.677.463 instrucoes, PC `0x823E5200`, ao ler `r11=0` durante insercao/ajuste de um bloco de heap. O caminho ainda precisa ser rastreado.
- Existem dois eventos `VdSwap`, mas a janela mostra apenas o painel diagnostico. O back-buffer e o menu real seguem sem renderizacao/validacao; o PM4/Xenos ainda nao e executado.
- A falha `0x823FF9EC` segue ultrapassada por uma sonda temporaria de pagina zerada em `0x5C92B060`; ela nao substitui o asset/backing que falta.
- Veja [runtime-progress.md](runtime-progress.md) para as tentativas 110-127 e [graphics-and-gpu.md](graphics-and-gpu.md) para o estado do renderizador.

Tentativas 127-131 repetem o null no heap em `0x823E5200`; stores observados
preenchem `0x3E02DA60` nos offsets `+0,+4,+8`, mas nao `+0x0C`. O proximo
marco e resolver a inicializacao/lista de heap antes de retomar GPU.

O boot alcancou 213.677.463 instrucoes nas tentativas 132-138 e repete o stop
em `0x823E5200`: cabeçalho de bloco size 0, links nulos. XAM content enumeration
foi validada e o ramo vazio lida com `ERROR_NO_MORE_FILES`; o objeto ruim vem
de outra estrutura que ainda precisa ser rastreada. Veja [runtime-progress.md](runtime-progress.md).
