# Progresso do boot do Forza Horizon

## Meta

Chegar ao menu principal e mostrar a imagem real do jogo. A meta continua aberta.

## O que os numeros significam

O runtime chama o escalonador em fatias de 25 milhoes de instrucoes para poder
devolver o controle e atualizar a janela. O programa chama o escalonador de
novo enquanto o guest nao parar; nao existe limite total de 25 milhoes. O
checkpoint JSON integral agora e salvo a cada 30 segundos, para reduzir a
gravacao repetida de relatorios durante a emulacao.

Milhoes de instrucoes executadas nao significam que a imagem esta avancando.
Para o menu, precisamos de comandos GPU executados, um back-buffer renderizado
e um frame apresentado.

## Evidencias

- A tentativa 7 passou de 1,45 bilhao de instrucoes. Nenhum frame foi visto.
- A tentativa 8 chegou a 475 milhoes. Seu relatorio de eventos PM4 tinha campos
  desalinhados devido a uma mudanca diagnostica e nao e valido para conferir
  enderecos.
- A tentativa 9 corrigiu os campos PM4 e chegou a 375 milhoes no ultimo
  checkpoint consultado. O scanner encontrou o ring buffer em `0x0B4312C0`,
  72 cabecalhos PM4 e cinco buffers indiretos de 11, 71, 74, 13 e 48 dwords.
  Estes sao dados de diagnostico; o Runner ainda nao executa os comandos Xenos.
- A tentativa 10 chegou a cerca de 525 milhoes antes de ser substituida para
  adicionar estado das threads ao relatorio. Os checkpoints mostraram 19
  threads: 14 e 18 continuavam ativas; varias outras aguardavam handles/eventos.
- A tentativa 11 inclui o estado de espera multipla e a checagem de objetos do
  kernel em enderecos de heap. No checkpoint de 2,15 bilhoes, 14 e 18 ainda
  alternavam entre chamadas de critical section, `NtReadFile` e `NtYieldExecution`;
  a thread 19 permanecia em espera num evento nao sinalizado em `0x601603CC`.
  Isso ainda nao revelou novos comandos GPU nem mostrou um frame.
- Nao houve novas escritas do ponteiro do ring, `VdSwap` ou frame do jogo no
  relatorio consultado. A janela permanece aberta na tela diagnostica.

## Atualizacao: tentativas 17 a 27

- A tentativa 17 parou em VMX128. A decodificacao de `lvsl128` e o destino
  estendido do formato VX128_1 foram corrigidos usando a tabela de instrucoes
  do Xenia. A tentativa 22 passou desse ponto e executou cerca de 38,46 milhoes
  de instrucoes.
- O fluxo chega a inicializacao da GPU, escreve o ponteiro do ring PM4 e
  percorre comandos e buffers indiretos. Ainda nao existe um executor PM4,
  render target funcional ou frame apresentado.
- A tentativa 22 parou numa leitura de `lwz` em `0x82A7D784`, usando o endereco
  `0x5BAF8B85`. O rastro mostrou que o titulo formou esse ponteiro a partir do
  valor `0x102A1101`, carregado do campo `0x6017EAC8`, mais um deslocamento de
  indice. O rastreador de escrita confirmou que o campo recebeu esses bytes
  numa escrita do proprio titulo em `0x823F3268`. A origem semantica desse valor
  ainda precisa ser entendida; nao foi tratado como falta de heap.
- A implementacao de `rlwinm` foi corrigida para a numeracao de bits PowerPC e
  as operacoes imediatas de 32 bits agora descartam os 32 bits altos. Isso
  removeu uma falha anterior de endereco zero durante a inicializacao. Mesmo
  assim, as tentativas 26 e 27 voltaram a parar na leitura de `0x5BAF8B85`.
- Portanto, chegar a 38 milhoes nesta execucao nao e evidencia de progresso
  continuo: o titulo ainda falha antes de renderizar. A janela nao mostrou o
  menu.

## Arquivos da execucao

- Relatorio ao vivo: `%LOCALAPPDATA%\YnixLabs\Xbox360Runner\re_reports\latest_runtime_progress.json`
- Saida e erros por tentativa: `logs/menu_attemptN.log` e
  `logs/menu_attemptN.err.log`
- Meta e etapas: [first-frame-roadmap.md](first-frame-roadmap.md)
- Estado historico e porting: [forza-horizon-porting.md](forza-horizon-porting.md)

## Proximo passo tecnico

Identificar o significado e a procedencia do valor `0x102A1101` usado como
ponteiro pelo titulo, corrigir essa etapa do boot e continuar ate novas
inicializacoes. Em seguida, implementar a execucao de PM4 e os recursos
D3D/Xenos necessarios para desenhar e apresentar o menu.

## Atualizacao: tentativa 28

- O diagnostico filtrado confirmou `r0 = 0x102A1101` na instrucao `stw` em
  `0x82A7DA64`, que escreve esse valor no campo `0x6017C050`. A rotina tambem
  recebeu a origem em `r4 = 0x8219EB30`; isso sugere copia de uma tabela/objeto
  do proprio XEX, mas o significado do campo ainda nao foi confirmado.
- A tentativa 28 executou 38.494.453 instrucoes e parou novamente em
  `0x82A7D784`, lendo de `0x5BAF8B85` sem mapeamento. Nenhum menu foi mostrado.
- O proximo diagnostico precisa seguir a origem dos bytes copiados de
  `0x8219EB30` e validar o estado do VMX128 em `0x823F324C`, sem criar um
  mapeamento de memoria ou trocar o valor apenas para ultrapassar a falha.

## Referencia consultada: FH1 ReImagined

- O projeto publico descreve uma recompilacao estatica do codigo PowerPC original para C++, feita a partir de uma copia propria do jogo; ele nao e um emulador Xenon reutilizavel. Portanto, serve para conferir formato/versao do XEX, arquivos e etapas gerais de inicializacao, mas nao para copiar uma correcao de CPU ou HLE.
- A documentacao identifica o titulo 4D5309C9 e o entry point 0x82A6FBC0, que coincidem com o XEX local. Isso valida que estamos executando o modulo esperado; nao explica o ponteiro atual.
- A referencia de memoria do Xenia documenta aliases para faixas de memoria fisica (incluindo 0xA0000000->0), confirmando que enderecos fisicos e virtuais precisam de tratamento coerente. No Runner, 0x4B857840 esta dentro da alocacao fisica de 0x42E00000 com tamanho 0x13630000 e le a palavra 0x70153003; o valor subsequente ainda precisa ser rastreado como dado produzido pelo guest.
- Tentativas 32-34 repetiram a falha em 0x82A7D784 / 0x5BAF8B85, sem menu. Proximo passo: auditar leitura/escrita e aliases do bloco fisico 0x42E00000, comparando bytes antes/depois das rotinas do guest, sem inventar mapeamentos.

## Atualizacao: tentativa 36

- Corrigido o logger de leitura: ele chamava `read_be32` dentro de `read_bytes`, causando recursao quando o endereco monitorado era lido. A nova captura nao faz chamadas aninhadas.
- O rastro agora provou a origem do primeiro dado: a pagina fisica `0x4B857840` comeca zerada quando a rotina em `0x829EDF48` a examina; em seguida o proprio titulo grava `0x70153003` nesse endereco a partir do PC `0x82A7D9F4`. A leitura recursiva posterior encontra exatamente `0x70153003`.
- A falha final continua em `0x82A7D784` ao ler `0x5BAF8B85` (38.494.453 instrucoes); menu nao exibido. O proximo passo e analisar a instrucao e os registradores em `0x82A7D9F4` para validar se a escrita inicial e a semantica do bloco fisico estao corretas.

## Atualizacao: tentativas 37-39

- Corrigi a leitura da tentativa 37: `stwu r7,4(r3)` escreve em `EA=r3+4`. A linha com `r3=0x4B857840` nao escreveu no endereco `0x4B857840`; a escrita nesse endereco usou `r3=0x4B85783C`, `r7=0x70153003` e origem `0x6017BFC4`.
- A tentativa 39 rastreou a origem: `0x6017BFC4` foi inicialmente zerado pelo titulo em `0x82C67054`, recebeu `0x000000C6` pela rotina em `0x82A7DCFC`, e depois `0x70153003` pela rotina em `0x82A7DA6C`. O `stw` em `0x82A7D9F4` copia esse valor para a alocacao fisica em `0x4B857840`.
- Build nativa compila; execucao ainda falha em `0x82A7D784` tentando ler `0x5BAF8B85`. O menu nao apareceu. Proximo passo: descobrir de onde `0x82A7DA6C` obtem `0x70153003` e validar o estado/campos vizinhos usados na caminhada recursiva.

## Atualizacao: tentativa 41 e mapa Xenon

- A tabela estatica ao redor de `0x8219EA9C` contem o registro `00007050 00001009 70153003 00001200`. O terceiro campo e copiado para memoria fisica via rotina do jogo.
- Consulta ao fonte publico de FH1 ReImagined encontrou que `0x102A1101` e o magic de shader de vertice D3D9/Xbox 360; `0x102A1100` e o de pixel shader. O cabecalho de shader tem 0x24 bytes e campos de tamanhos/offsets. Portanto, o valor que aparece como parte de um calculo de endereco e um tipo de dado reconhecido, nao um ponteiro generico. Ainda nao esta provado qual caminho do parser deveria consumi-lo.
- Nova referencia: [xenon-compatibility-map.md](xenon-compatibility-map.md) descreve as areas CPU, memoria, kernel e GPU e registra as limitacoes dos projetos recompilados. Os ZIPs oficiais foram baixados e extraidos em `research/references/`; codigo nenhum foi copiado ao Runner.
- A tentativa 41 continua parando em `0x82A7D784`, leitura nao mapeada `0x5BAF8B85`; nenhum frame/menu. Proximo passo: identificar o objeto e o caller que interpreta a magic do shader, depois implementar o caminho correto do objeto/D3D.

## Atualizacao: auditoria da tentativa 42 e da memoria fisica

- A tentativa 42 reproduziu a mesma falha: thread 18, `lwz r6,0(r4)` em `0x82A7D784`, com `r4=0x5BAF8B85`. A pilha passa por `0x829EDE4C -> 0x82A7D730`; a rotina de copia recebe destino `0x6017E7A4`, origem invalida e tamanho 12.
- O rastro registra `r9=0x4B8578E0` e `r7=0x102A1101`; a instrucao PPC `add r26,r9,r7` produz `0x5BAF89E1`, que mais tarde vira `r4=0x5BAF8B85`. Isso localiza o erro antes da rotina de copia: um campo com magic de shader esta sendo consumido como deslocamento nessa caminhada.
- A auditoria da referencia Xenia confirmou que `MmAllocatePhysicalMemoryEx` arredonda tamanho/alinhamento pelo page size (4 KiB, 64 KiB ou 16 MiB), escolhe uma janela guest (`0xE...`, `0xA...` ou `0xC...`) e traduz seus aliases para um heap fisico compartilhado. O Runner ainda devolve enderecos sequenciais `0x41...`; isso e uma diferenca de compatibilidade a corrigir, mas a evidencia atual nao demonstra que ela cause o `add` com `0x102A1101`.
- Nenhuma alteracao de memoria foi aplicada nesta etapa: mapear `0x5BAF8B85` como RAM esconderia a origem sem validar o contrato do objeto. Tambem nao houve novo build ou execucao, pois o codigo do Runner nao mudou.
- Proximo passo: rastrear como o objeto em `0x6017E760` e seu campo em `0x6017EAC8` foram montados e identificar o tipo de cada campo. Em paralelo, implementar e validar aliases do alocador fisico como uma mudanca separada e rastreavel.

## Atualizacao: tentativa 43 - origem do campo identificada

- Adicionei captura temporaria de escritas em `0x6017EAC8`, compilei `x360core.dll` e executei a tentativa 43. O processo terminou com a mesma falha em `0x82A7D784`; nenhum frame/menu.
- A captura prova que `0x102A1101` nao apareceu por leitura de memoria nao inicializada: o guest escreveu o campo em `0x6017EAC8` a partir dos registradores VMX128 na instrucao em `0x823F3268` (`stvx128`/variante de store). Os 8 bytes seguintes foram `00000090`; depois o objeto recebeu outros campos em stores VMX128 da mesma rotina.
- O objeto base e `0x6017E760`; `0x6017EAC8` fica no deslocamento `0x368`. Mais tarde, a funcao em `0x829EDE0C` le essa magic como `r7` e soma a um ponteiro `r9=0x4B8578E0`, criando a origem invalida. Portanto, a proxima investigacao deve seguir a origem do vetor que chega ao store VMX128 em `0x823F3268` e o contrato/layout do objeto que o consumidor em `0x829EDE0C` espera.
- Evidencia de allocacao fisica segue separada: a diferenca do Runner frente ao Xenia continua confirmada como incompatibilidade potencial, sem nexo causal demonstrado para este campo especifico. Nao fiz alias ou mapeamento artificial.
- A captura temporaria foi adicionada em `native/src/guest_memory.cpp`; manter ate a origem do vetor ser explicada, depois remover junto das outras instrumentacoes de diagnostico.

## Atualizacao: VMX128 e progresso ate a tentativa 52

- A tentativa 48 comprovou o erro de extensao de registradores: com `VDh` nos bits 2-3, a carga em `0x823F324C` vai para `v63` (antes ia incorretamente para `v127`). `vperm128` em `0x823F3264` usa `v63`, `v62` e o vetor seletor `v0`; o objeto resultante foi montado sem a magic como deslocamento do bloco e o boot passou do erro anterior em `0x82A7D784`.
- Implementado `vperm128` em `native/src/xenon_cpu.cpp` com o formato `VX128_2`, mais o decode correto de `VDh` para loads/stores `VX128_1`. A execucao avancou de 38.494.453 para 40.203.104 instrucoes.
- Implementado `vmladduhm` (produto unsigned de meias-palavras, soma lane-wise e truncamento modulo 16 bits) e `stvewx128` (selecao de lane pelo endereco e store BE). A tentativa 51 passou do primeiro opcode desconhecido; a 52 alcancou 40.401.008 instrucoes.
- A parada atual e `0x82401A18`, opcode `0x13FFF935`, subcampo `0x10000131`, nao identificado nos mapas gerados do Xenia. O PC esta em codigo executavel e o proximo passo e verificar se alguma escrita do guest modifica essa palavra antes da execucao; se nao, mapear o formato Xenon correspondente com referencia primaria e implementar sua semantica.
- Nenhuma destas execucoes apresentou frame/menu. O relatorio por tentativa continua em `logs/menu_attempt48.log` ate `logs/menu_attempt52.log` e arquivos `.err.log` correspondentes.

## Atualizacao: tentativa 53 - opcode atual confirmado no texto do XEX

- A instrumentacao monitorou qualquer escrita guest que cruzasse o endereco de codigo `0x82401A18`; nenhuma ocorreu antes da parada. Assim, `0x13FFF935` pertence ao fluxo de codigo carregado, nao foi criado pelo store `stvewx128` desta execucao.
- A tentativa 53 reproduziu a parada em `0x82401A18`, apos 40.401.008 instrucoes, sem progresso adicional frente a tentativa 52. Registradores no ponto: `r3=0x6015D580`, `r8=0x02D00000`, `r9=0x82000000`, `r10=0x8222A460`, `r12=0x82467778`.
- O bloco proximo parece um prologo/rotina de contexto com instrucoes `lvlx128`, `lvx128` e outras operacoes vetoriais; a palavra isolada nao aparece nos mapas de instrucoes locais do Xenia. Nao implementei uma semantica inventada. Proximo passo: cruzar esse padrao com decodificadores Xenon independentes/assembler e documentacao VMX128; depois implementar o opcode com operandos completos ou corrigir a classificacao da rotina.

## Atualizacao: tentativa 54

- A rotina `vmladduhm` agora decodifica os registradores VMX128 estendidos (VDh, VA128 e VB128) e o seletor de VC de 3 bits, conforme o formato descrito pelo Xenia/VMX128. Build nativo compilou.
- A tentativa 54 repetiu o estado da 52/53: 40.401.008 instrucoes e parada em `0x82401A18` por `0x13FFF935`. Essa mudanca nao avancou a execucao; manter a operacao documentada e revisar o restante quando o opcode desconhecido estiver identificado.
- Confirmado: nenhuma escrita do guest tocou `0x82401A18` antes da parada. Sem frame/menu.

## Atualizacao: tentativas 55-72 - boot chega a falha de recurso

- A tentativa 55 avancou ate 40.401.017 instrucoes e identificou `0x10006B2E` como `vmaddfp`; as tentativas 56-57 corrigiram tambem a classificacao de `srad` e chegaram a 66.433.115 instrucoes. O limite de 25/50 milhoes exibido pelo Runner e apenas o tamanho do bloco de execucao/relato; o contador total nao reinicia. A parada atual e a leitura nula em `0x82D81124`.
- As tentativas 58-71 instrumentaram o fluxo Xenon ao redor da falha. Em `0x82D87D14`, o jogo inicializa uma saida em zero; `WaitForLoad` em `0x82E61748` recebe o slot `0x83486728`, encontra nele o recurso `0x605A0200` e retorna falso. O estado no objeto e `6`, a chave e do tipo `0` e a vtable e `0x82249B44`. O proprio caminho do jogo rejeita essa classe/estado, deixa a saida nula e o chamador passa `r4=0` para `0x82D81118`, que dereferencia o argumento. A causa imediata e um recurso marcado como falho; ainda falta identificar por que esse recurso falha e qual e o tratamento correto nesse chamador.
- A referencia local FH1 ReImagined documenta `WaitForLoad` retornando falso no estado 6 e chave tipo 0 como cor de fabrica/recurso mantido em memoria. Usei isso apenas para interpretar o estado; nenhum codigo foi copiado. Como este chamador nao foi ligado a um dos pontos especificos de fallback da referencia, nao apliquei uma substituicao especulativa de recurso.
- A tentativa 72 registrou `cache:\` como dispositivo logico desde a criacao do VFS. Isso removeu a falha inicial de `STATUS_OBJECT_PATH_NOT_FOUND` antes do link simbolico de Cache0, mas nao alterou a parada principal: 66.433.115 instrucoes em `0x82D81124`, sem frame/menu.
- Builds nativas compilaram para as tentativas 58-72. Evidencias completas em `logs/menu_attempt58.*` ate `logs/menu_attempt72.*`; relatorio atual em `%LOCALAPPDATA%/YnixLabs/Xbox360Runner/re_reports/4D5309C9_2DC7007B_20261130_131524.json`.
- Proximo passo: seguir a origem e a vida util do recurso `0x605A0200` (slot `0xC6`), descobrir qual operacao o marca como falho e qual conteudo/arquivo ou subsistema cria esse tipo 0. Manter a falha nula explicita; nao mapear o endereco zero nem inventar um recurso. O menu ainda nao apareceu.

## Atualizacao: tentativas 83-109 - primeiro frame e recursos seguintes

- A tentativa 83 confirmou no worker T14 a mensagem `Failed to load game:\media\renderscenarios\1-car_321_and_postrace.xml (XML Resources)`. O ZIP `media\renderscenarios.zip` contem o membro `1-Car_321_and_PostRace.xml` com compressao LZX/XMem (ZIP method 21), que as ferramentas ZIP padrao do Windows nao conseguem extrair. Extraí os membros do arquivo usando um decodificador auxiliar compilado fora do Runner; nenhum codigo dos repositorios de referencia foi integrado ao Runner. O diretório de trabalho do jogo agora contem `media\renderscenarios\` com os XML extraidos.
- A tentativa 84 passou de 100 milhoes de instrucoes e apresentou o erro de CPU `stwbrx` em 0x82A4D5B8; a tentativa 85 implementou a escrita com bytes invertidos e chegou a 155.546.220 instrucoes. A parada seguinte estava numa rotina de processamento de memoria com tamanho enorme.
- A tentativa 90 corrigiu o campo MB das instrucoes MD-form `rldicl/rldic*`: o bit MB[5] e separado dos cinco bits inferiores. Antes, a mascara deixava escapar bits altos e produzia um comprimento absurdo. A execucao deixou de chegar a leitura fora da memoria e apresentou o primeiro `VdSwap` (frame 1), mas parou numa trap causada pelo campo Xenon `unknown_0x8A` de `X_VIDEO_MODE` igual a zero.
- A tentativa 94 preencheu os 0x30 bytes de `X_VIDEO_MODE`, incluindo `unknown_0x8A=0x4A` e `unknown_0x01=1`, valores confirmados no layout/documentacao local de Xenia. Isso passou da trap. Em seguida, as tentativas 95-103 implementaram `lfsux`, `RtlFillMemoryUlong`, `eqv`, `KeDelayExecutionThread`, `lhax`, `vaddubs128` e `vaddsbs128`, com operandos VMX128 estendidos.
- A tentativa 100 apresentou `VdSwap` frame 2; a tentativa 103 chegou a 77.165.741 instrucoes e parou em `lwz r5,4(r9)` em 0x82471248, thread T14, com `r9=0`. O objeto local `0x625E5200` tem campos +8/+0xC nulos; o chamador esta no fluxo de carregamento do jogo. Isso ainda precisa de causa confirmada. A tentativa 109 reproduziu a mesma falha, sem variacao.
- Os blocos de 25 milhoes continuam sendo fatias do loop, nao limite de instrucoes. O contador total agora alcanca 77 milhoes antes da falha e dois frames foram pedidos pelo guest. A janela do Runner ainda desenha apenas o painel de estado, nao o framebuffer do jogo; portanto os frames confirmam `VdSwap`, mas nao comprovam visualmente que o menu principal foi apresentado.
- O erro atual esta registrado em `logs/menu_attempt109.log` e `logs/menu_attempt109.err.log`; os relatórios detalhados continuam em `%LOCALAPPDATA%/YnixLabs/Xbox360Runner/re_reports/`. O menu principal ainda nao foi validado. Proximo passo: rastrear como T14 cria/popula o nó em `0x625E5200` e relaciona-lo ao arquivo/recurso requisitado, sem forcar o ponteiro nulo nem mapear memoria adicional.

## Atualizacao: tentativas 110-126 - memoria, XAM e progresso para alem de 200M

- A tentativa 119 confirmou que a consulta ao indice `0xAAE3` encontra um registro valido (`0x0E0F1022`); o deslocamento do registro aponta para dado ainda nao mapeado em `0x5C92B060`. As tentativas 115-119 tambem confirmaram que as alocacoes virtuais 4K/64K avancam conforme as faixas reservadas, mas o endereco calculado permanece fora das paginas comprometidas. Nenhum asset extraido da mudanca de layout.
- Para isolar essa dependencia, a tentativa 120 mapeou zero-inicializada uma unica pagina 4K apenas quando o PC `0x823FF9EC` acessa `0x5C92B060`. Isso levou o boot a 211.813.953 instrucoes. **E uma sonda temporaria, nao uma correcao de memoria ou recurso**; o conteudo correto ainda precisa ser localizado. A mesma sonda e o mesmo acesso continuam presentes nas tentativas 121-126.
- A tentativa 121 identificou `xam.xex!0x0282` como `XamGetSystemVersion`; implementado retorno sem argumentos `DWORD(void)` igual a zero, conforme a tabela publica de imports e a implementacao de referencia consultada. Na tentativa 122 o boot chegou a `xam.xex!0x0001` (`NetDll_WSAStartup`), versao Winsock 2.2. A tentativa 123, apos inicializar a WSADATA guest (preservando `vendor_info_ptr`), passou dessa API e identificou `op31 xo=84`.
- A tentativa 125 passou as instrucoes atomicas `ldarx/stdcx.` com reserva e store condicional de 64 bits; identificou em seguida `xam.xex!0x025C` (`XamContentCreateEnumerator`). A tentativa 126 implementou enumerador vazio de pacotes de conteudo locais, escreve tamanho de buffer `items * 0x134`, entrega handle e responde `ERROR_NO_MORE_FILES` ao `XamEnumerate` para esse handle.
- A tentativa 126 avancou ate 213.677.463 instrucoes e parou em `lwz r8,0(r11)` no PC `0x823E5200`, com `r11=0`. O caller e `0x823E4EE0`; ainda nao foi determinado se essa rotina esta ligada a enumeracao ou a outro estado do heap. Evidencia em `logs/menu_attempt110.*` a `logs/menu_attempt126.*`.
- Todas as tentativas 110-126 apresentaram os mesmos dois pedidos `VdSwap`, sem validacao de framebuffer real. A janela continua exibindo o painel diagnostico. Proximo passo: desassemblar o caminho `0x823E4EE0..0x823E52D0`, rastrear o objeto nulo e confrontar os buffers/out params do enumerador; depois substituir a sonda por backing correto, e continuar a fatia GPU/Xenos ate o menu desenhado.

## Atualizacao: tentativas 127-131 - origem da falha de heap

- A tentativa 127 adicionou dump restrito ao ponto `0x823E5200`; tentativas 128-131 reproduziram o mesmo estado em 213.677.463 instrucoes. A tentativa 128 monitorou stores em `0x3E02DA60..0x3E02DA6F`: o guest grava words nos enderecos `+0`, `+4` e `+8` a partir de `0x82C70C18`, e grava um byte de flags em `+5` a partir de `0x823E51D8`. Nenhum store preenche `+0x0C`, cujo valor lido em `0x823E5200` e nulo.
- A tentativa 131 mostrou que a rotina de inicializacao e chamada para estruturas dentro da pagina guest `0x3E02D000` (base `r31=0x3E02D900` na inicializacao correspondente). A rotina zera varios campos e cria sincronizacao, enquanto o codigo de tratamento mais tarde assume que o elo em `+0x0C` esta ligado. Ainda falta identificar qual inicializador deveria estabelecer esse elo ou se a rotina trata memoria liberada/corrompida.
- Este rastro afasta a hipotese de que o erro atual seja simplesmente um asset de arquivo ausente. Nao alterei o ponteiro/lista para mascarar a falha. Relatorios em `logs/menu_attempt127.*` a `logs/menu_attempt131.*`; o ultimo build reproduz a falha no mesmo PC.
- Os scripts pontuais que estavam em `logs/` foram movidos para `scripts/archive_extraction/`; o script de busca agora recebe `media_root` por argumento. `scripts/README.md` registra os caminhos. O menu principal segue sem validacao visual.

## Atualizacao: tentativas 132-138 - cabeçalho do bloco e enumeracao XAM

- As tentativas 132-134 reproduziram o stop em `0x823E5200`. A captura no chamador mostrou `XMem` recebendo o bloco `0x3E02DA60`; os 32 bytes sao `size=0`, flags 0, links `Flink=0`/`Blink=0` e campos posteriores distintos de zero. Portanto, inserir um `Blink` artificial esconderia um cabeçalho sem alocacao valida.
- A comparacao das flags confirmou `AllocationType=0x901000 = MEM_COMMIT | MEM_TOP_DOWN | MEM_NOZERO` (referencia: constantes XMem e rotina `NtAllocateVirtualMemory` do Xenia). O Runner antes criava paginas zeradas mesmo em `MEM_NOZERO` e apagava totalmente o backing ao decommit. Implementei reutilizacao do backing de paginas descommitadas quando `MEM_NOZERO` esta ativo; `MEM_RELEASE` descarta o cache. A tentativa 135 repetiu o mesmo bloco/falha: o caso atual usa paginas que nao tinham backing anterior, entao esta correcao de contrato nao resolve esse cabeçalho especifico.
- As tentativas 136-138 confirmaram que o jogo chama `XamContentCreateEnumerator` e depois `XamEnumerate` para user `0xFE`, device 0, tipo 1, flags 0 e cinco itens. O buffer e valido (`0x7163D780`, tamanho `0x604`), o contador e zerado, e o retorno `ERROR_NO_MORE_FILES` (18) segue a implementacao de referencia. O codigo do jogo confere esse status e toma o ramo de enumeracao vazia; nao ha evidencia de que esse retorno cause o cabeçalho zerado.
- Tentativa 138 terminou novamente em 213.677.463 instrucoes, PC `0x823E5200`, mesmo `Blink=0`. Evidencias em `logs/menu_attempt132.*` a `logs/menu_attempt138.*`; nao ha menu nem framebuffer real. Proximo passo: rastrear como o item `0x3E02DA70` entrou na lista percorrida pelo gerenciador e por que o cabecalho de 16 bytes anterior esta zerado, sem fabricar os links.

## Atualizacao: tentativas 139-144 - chamador do XMemFree

- A tentativa 139 ampliou o watch para `0x3E02DA60..0x3E02DA7F`: o construtor em `0x82C70C18..20` grava tres zeros em `DA60..DA68`; o payload recebe tambem flags em `0x823E50D8` e valores em `+0x14`/`+0x1C`. O padrao coincide com a posicao onde XMemFree espera o cabecalho, mas ainda nao prova que esses bytes sejam metadados de alocacao.
- A tentativa 142 confirmou o caminho: a funcao em `0x823E8438` recebe o heap `0x40100000` e o ponteiro `0x3E02DA70`, calcula o cabecalho `0x3E02DA60` e chama a rotina de liberacao. O crash ocorre ao atualizar o elo `Blink` nulo em `0x823E5200`.
- A tentativa 143 desassemblou o chamador `0x8240A9B8`: ele carrega o heap em `0x832DF040+0x2C`, passa a opcao 0 e o item em `r31`. A liberacao parte de um gerenciador do jogo, nao da enumeracao XAM (o jogo ja percorreu o ramo vazio). Dois `VdSwap` foram emitidos, mas a janela ainda mostra o painel do Runner e nao o menu.
- A tentativa 144 capturou `owner=0x832DF040`, heap `0x40100000` e item `0x3E02DA70`. A area anterior ao item permanece toda zero; o payload contem dados e o ponteiro `0x8222B274`. O Runner repete a falha em 213.677.463 instrucoes, `lwz` de endereco zero no PC `0x823E5200`.
- Build nativo recompilado e DLL implantada antes da tentativa 144. A captura foi adicionada em `native/src/xenon_cpu.cpp`. Proximo passo: identificar o tipo/vida util do objeto `0x832DF040` e a origem da entrada `0x3E02DA70`; corrigir o contrato que leva o gerenciador a liberar uma entrada sem cabecalho XMem valido. Nao ignorar a liberacao nem fabricar metadados. O menu principal segue sem validacao visual.
- As tentativas 145-146 recompilaram e reproduziram o mesmo stop, sem avancar alem de 213.677.463 instrucoes. As tabelas virtuais apontam para o metodo do gerenciador `0x8240A938`; ele recebe opcao 0 e encaminha o item ao heap. A vtable do item (`0x8222B274`) tem destrutor em `0x82C71F50`, que chama limpeza de base em `0x82C71800` e pode liberar um recurso por `0x823FD208`. Isto identifica a cadeia de destruicao, mas nao explica ainda por que o item entregue ao XMem nao tem cabecalho valido.
- O log mais recente e `logs/menu_attempt146.*`. A proxima captura inclui o chamador que solicitou o destrutor (`0x824092CC`) e seu contexto (`0x823F3554`) para rastrear quem removeu o item da colecao e qual estado/transicao iniciou a limpeza. Os dois `VdSwap` continuam sem imagem do jogo; nao ha menu validado.
- As tentativas 147-148 confirmaram que `0x823F3550` chama a limpeza com `r31=0x3E02DA70`; a palavra em `r31-4` e zero, entao nao ha ajuste de ponteiro. A rotina que preparou a regiao em `0x82C70C18` escreve campos em `r31+0x160`; com a base de objeto `0x3E02D900`, isso e exatamente `0x3E02DA60`. Portanto, a area que parecia cabecalho XMem tambem e um campo zerado pelo construtor de outra estrutura. Ainda nao se sabe se existe sobreposicao/corrupcao ou se o tipo de heap espera outro contrato; nao e seguro inserir um cabecalho.
- O codigo de `0x823F353C..3550` testa flags do item e faz o despacho do destrutor; `0x82409268` escolhe o metodo virtual de limpeza no gerenciador `0x832DF040`, que acaba chamando XMemFree. O erro persiste em `logs/menu_attempt148.*`. A proxima investigacao deve seguir quem aloca/inicializa a estrutura base `0x3E02D900`, o significado do campo `+0x160` e as transicoes que selecionam `0x3E02DA70` para destrucao. Ha um commit da pagina `0x3E02D000`, mas nenhum `NtAllocateVirtualMemory` especifico para o item; o menu segue sem validacao visual.
- Correcao de interpretacao para as notas 132-134: `0x3E02DA60` e o endereco que XMemFree interpreta como cabecalho, mas o construtor tambem o escreve como campo `+0x160` da estrutura em `0x3E02D900`. Assim, os zeros nao comprovam metadado de bloco ausente; as notas antigas descreviam uma hipotese, nao a causa confirmada.
- As tentativas 149-151 ampliaram o rastreio do construtor. As strings de tipo que ele usa sao `Version` e `Forza.WebServices`, e a estrutura base `0x3E02D900` e preparada na mesma pagina guest `0x3E02D000` que o sistema acabou de comprometer.
- A tentativa 151 estendeu o watch ate `0x3E02DA8F`: houve um `sth 0x0C00` em `DA80` por `0x82CC6114`, depois a construcao escreveu ali a vtable `0x8222B274`. A tentativa 152 capturou registradores para toda execucao dessa rotina e gerou log repetitivo de 17 MB; interrompi essa execucao diagnostica antecipadamente. A tentativa 153 filtrou o ponto especifico e repetiu o boot completo: `r3=3E02D000`, flags `0x00901000`, valor `0x0C00`, destino `3E02DA80`, LR `0x82CC60F0`. Ainda nao esta identificado se esse store pertence a um descritor de memoria, bloco do heap ou outro dado interno; nao alterei o comportamento.
- A tentativa 153 recompilou a DLL e reproduziu 213.677.463 instrucoes, mesmo PC de falha e dois pedidos `VdSwap`. Proximo passo: desassemblar a rotina auxiliar `0x82CC5CF0` e seguir o chamador da inicializacao de arena que escreve em `DA80`, para verificar se `XMemFree` e o criador do objeto discordam sobre a mesma regiao. Nenhum menu principal ou framebuffer do jogo foi validado.
- A tentativa 154 desassemblou `0x82CC5CF0`. Ela recebe endereco/tamanho/flags de memoria e chama `NtAllocateVirtualMemory` (`0x830ED170`), confirmando que este fluxo trata reserva/commit de memoria virtual; a rotina de `0x82CC6114` escreve entradas de estado durante esse processo. O boot completo ainda parou em `0x823E5200` apos 213.677.463 instrucoes. Falta determinar o layout dessas entradas e como a construcao do objeto em `0x3E02D900` pode compartilhar o endereco `0x3E02DA80`; nao apliquei uma correcao especulativa.
- A tentativa 155 desassemblou o destrutor e a funcao `0x823FD208`: ela encaminha o ponteiro ao metodo de limpeza do gerenciador global `0x832DF040`, que usa o heap `0x40100000` e termina no XMemFree interno. O objeto passa por `0x82C71F50`/`0x82C71800`; isso confirma que a liberacao e uma acao deliberada do ciclo de vida do objeto. A execucao manteve 213.677.463 instrucoes, PC `0x823E5200` e os mesmos dois `VdSwap`.
- Proximo passo: rastrear a criacao/registro da instância liberada e determinar se `0x3E02DA70` e uma alocacao XMem independente ou um subobjeto da estrutura iniciada em `0x3E02D900`. A regiao anterior e escrita pelo construtor e nao pode ser tratada como cabecalho valido sem essa prova. O menu principal e o framebuffer real continuam ausentes.
- Correcao das tentativas 145-155: a vtable `0x8222B274` aparece nos bytes proximos a `0x3E02DA70`, mas o stack real da falha nao atravessa `0x82C71F50` nem o destrutor em `0x82C71800`. Essa associacao nao esta provada e nao deve ser usada como tipo confirmado do item liberado.
- As tentativas 156-158 nao observaram chamada de `0x82C70FF0` para nenhum objeto em `0x3E02D000..0x3E02DFFF`; a limpeza da colecao desse construtor tambem nao e causa confirmada. A falha permanece em `0x823E5200`.
- A tentativa 159 revelou que o chamador `0x82BA90A0` remove um no de lista duplamente ligada: ajusta o ponteiro em 16 bytes, religa os vizinhos pelos campos `+8/+0xC` e depois chama `0x823F3508` com flag `0x13`. O stack passa por esse caminho ate o XMemFree. Na tentativa 160 um logger no store de magic `0x87654321` em `0x82BA9090` nao disparou, embora o retorno `0x82BA90A4` esteja na pilha; sera preciso localizar a entrada alternativa/ramo dinamico antes de afirmar que o bloco foi marcado como liberado. Ambos os boots reproduziram 213.677.463 instrucoes e a mesma falha.
- As tentativas 161-166 capturaram a chamada virtual de remocao em `0x82F89E58`: owner `0x834C4E28`, item `0x3E02DA70`, `r4=0`, `r5=0x010000FF`, destino `0x82BA90D8`. O callback testa o bit 11 de `r4` e, com o valor observado, desvia para `0x82BA9018`. Isto confirma o despacho, mas ainda nao identifica o tipo do owner nem a origem/alocacao do item.
- As tentativas 167-168 recompilaram e executaram o Runner. Ambas repetiram 213.677.463 instrucoes, dois pedidos `VdSwap` e a falha `lwz r8,0(r11)` em `0x823E5200` (`r11=0`). A tentativa 167 desassemblou `0x82BA8FC0..90F8`: em `0x82BA9034..903C`, o byte global em `0x83348DC0` decide se o item e removido da lista. A tentativa 168 leu o estado e confirmou esse byte como zero; portanto o fluxo observado salta diretamente ao caminho comum de liberacao em `0x82BA9094`, sem passar pelo unlink nem pelo store de magic em `0x82BA9090`. O XMem recebe heap `0x40100000` e ponteiro `0x3E02DA70`; o elo nulo persiste.
- O watch de escrita confirma que `0x3E02DA70..DA7F` tambem recebe campos durante construcao em `0x82C70CEC..D08`, com vtable instalada em `0x82C70B88`; a area esta dentro do objeto iniciado em `0x3E02D900`. Isso torna necessario rastrear o ownership e ciclo de vida dessa instancia antes de concluir se a liberacao e valida ou se um ponteiro interno esta sendo passado ao XMem. Nao inserir cabecalho/lista artificial, nao ignorar o free e nao atribuir um tipo sem prova. Nenhum menu/framebuffer do jogo foi validado.
- Referencias externas foram consultadas apenas para contexto: XenonRecomp descreve recompilacao PPC para C++, sem fornecer runtime; Xenia identifica o ordinal XAM `0x48A` como `XMemFree`; Forza Horizon 1: ReImagined descreve uma recompilacao estatica nativa. Essas referencias nao foram copiadas nem usadas como prova do layout/contrato do objeto local. Links: https://github.com/hedge-dev/XenonRecomp, https://github.com/xenia-project/xenia/blob/master/src/xenia/kernel/xam/xam_table.inc, https://github.com/FH1-ReImagined/ForzaHorizon1-ReImagined.
- A tentativa 169 recompilou e executou o Runner e reproduziu o mesmo stop em 213.677.463 instrucoes. O dump dos 4 KiB apontados pelo campo `owner+0x48` nao encontrou `0x3E02DA70` como palavra dentro dos slots observados; portanto a fila ainda nao esta identificada como origem do ponteiro. Dois pedidos `VdSwap` continuam sem imagem real nem menu. Proximo passo: rastrear o produtor/campo que entrega `0x3E02DA70` ao callback `0x82BA90D8` e validar a origem da alocacao contra o heap `0x40100000`; a simples falha de `XMemFree` nao justifica ignorar a liberacao nem fabricar metadados.
- As tentativas 170-172 recompilaram e repetiram a falha em 213.677.463. A captura no inicio do consumidor `0x82F89D8C` mostrou entrada `owner=0x834C4E28`, ponteiro `0x3E02DA80` e retorno `0x82F89D88`. O estado em `0x82F89DD0..DD4` mostra `r30` mudar de `0x3E02DA80` para `0x3E02DA70`; portanto o valor entregue a `XMemFree` e calculado pelo consumidor com ajuste de 16 bytes. Correcao: `0x3E02DA70` nao e o ponteiro original da chamada virtual; e o endereco ajustado a partir de `0x3E02DA80`. Ainda falta validar se a area `0x3E02DA60` e um cabecalho XMem valido ou dado sobreposto.
- A tentativa 173 capturou a construcao da instancia externa em `0x3E02D900` (vtable escrita por `0x82C70B88`, com entrada `r3=0x3E02D91C`, retorno `0x82C70B78`) e repetiu a falha. A captura nao correspondeu ainda a chamada que instala a vtable em `0x3E02DA80`; o construtor tem varias instancias/enderecos dentro da faixa comprometida. Proximo passo: observar a chamada do construtor cujo `this` e `0x3E02DA80` e sua origem, depois seguir quem aloca esse bloco no heap `0x40100000`. Continua sem menu ou framebuffer real.
- As tentativas 174-175 repetiram o stop em 213.677.463. A entrada do construtor em `0x82C70B50` para `this=0x3E02DA80` veio do chamador `0x82511074`; imediatamente antes, `0x82511050` pediu `0x180` bytes por `0x82C0F6C0` e recebeu exatamente `0x3E02DA80`. No retorno da alocacao, antes do construtor, os 16 bytes `0x3E02DA60..6F` ja eram zero; o padrao em `0xDA70..7F` era `01000000 00000000 01000000 00000000`. A execucao seguinte mostra que o consumidor ajusta `DA80 -> DA70`, e a rotina XMem depois trata `DA60` como bloco/lista, cujo elo permanece zero. Isto estreita a falha para a relacao entre o allocator chamado por `0x82C0F6C0` e a heap global usada na liberacao; ainda nao prova se o allocator escolheu heap incorreta ou se a cabecalho foi corrompido por construcao/vida util. Proximo passo: desassemblar a implementacao em `0x8240AC00` e validar o contrato de heap e prefixo que ela retorna. Sem menu/framebuffer validado.
- As tentativas 176-178 ampliaram o dump da implementacao do gerenciador. `0x8240AC00` encaminha a alocacao pelo objeto global `0x832DF040`; o metodo de alocacao do objeto obtem o subheap `0x8349FF80` e chama seu metodo em `0x8240ACB0` para o pedido de `0x180` bytes. Na tentativa 178 o metodo retornou `0x3E02DA80`; a falha final e a mesma, em `0x823E5200`. Falta examinar `0x8240ACB0` para determinar se e um pool de tamanho fixo e qual estrutura de prefixo ele deve inicializar.
- A tentativa 179 instalou um watch de escrita para a flag de modo em `0x83348DC0`; nenhuma escrita ocorreu durante o boot, e seu valor lido continua zero. Isso indica estado zero-inicializado, mas nao prova que zero seja o modo correto para esta instancia. A tentativa 180 capturou o dispatch: objeto de subheap `0x8349FF80`, tamanho `0x180`, destino `0x8240ACB0`, resultado `0x3E02DA80`. O bloco `0x3E02DA60..6F` permanece zero no retorno. Proximo passo: analisar a rotina do subheap e comparar as gravacoes/retornos da alocacao com o contrato que o callback de liberacao usa; nao force a flag.
- As tentativas 181-182 desassemblaram o subheap allocator em `0x82410630`. Ele seleciona classes/tabelas de blocos e, quando necessario, chama a rotina de commit virtual; isso indica bookkeeping do subheap fora do prefixo do objeto. O boot continua no mesmo stop. O caminho de liberacao ainda precisava ser identificado antes de atribuir o problema a uma heap diferente.
- A tentativa 183 capturou esse despacho: `0x8240A9D8` resolve o mesmo subheap `0x8349FF80` para o ponteiro `0x3E02DA70`, e o metodo virtual de liberacao selecionado pelo slot +20 e `0x82409110`. Esse metodo termina no caminho que chega ao XMemFree interno e falha em `0x823E5200`; agora o alvo de subheap pode ser examinado diretamente. O boot repetiu 213.677.463 instrucoes. Proximo passo: desassemblar `0x82409110` e registrar parametros/resultados ate a chamada XMem, para achar a primeira divergencia no bookkeeping.

## Atualizacao: tentativas 184-187 - dispatch do subheap e sincronizacao

- As tentativas 184-186 detalharam a chamada do predicado `0x82409110`: o dispatch recebe `0x3E02DA70`, valor recusado como pertencente ao subheap, e seguiria para o fallback XMem que parava em `0x823E5200`.
- A tentativa 187 usou uma sonda temporaria no dispatch para apresentar `0x3E02DA80`, endereco originalmente retornado pelo allocator. O caminho passou pela falha anterior e avancou mais 23.515 instrucoes, ate 213.700.978, onde parou em `xboxkrnl!0x0141` (`PC 0x831ECE8C`, `LR 0x823F94AC`). Isso demonstra que esse ponteiro permite prosseguir por esse caso; ainda nao estabelece uma correcao geral para ownership/free.
- A tabela oficial de exports do Xenia identifica `0x0141` como `RtlTryEnterCriticalSection`. Implementado o contrato nao bloqueante no kernel do Runner: retornar BOOLEAN 1 ao adquirir/reentrar, 0 se ocupado ou argumento invalido, atualizando owner/recursao/lock count. A tabela foi consultada somente como referencia, sem copiar codigo.
- A sonda de heap permanece explicitamente temporaria para a proxima execucao. A execucao 187 ainda exibiu apenas o painel do Runner; menu principal e framebuffer real nao validados.
- A tentativa 188 compilou a implementacao de `RtlTryEnterCriticalSection` e atravessou a parada anterior; alcancou 214.178.658 instrucoes e parou em `xboxkrnl!0x00AF` (`KeWaitForMultipleObjects`).
- A tentativa 189 implementou espera multipla sobre ponteiros para objetos dispatcher guest, incluindo WaitAny/WaitAll e consumo de objetos de sincronizacao; compilou e chegou a 214.180.937 instrucoes. A proxima importacao e `xboxkrnl!0x01FF` (`XAudioGetSpeakerConfig`), chamada com um DWORD de saida local.
- Adicionada resposta stereo (`0x00000001`) e `S_OK` para inicializacao basica de audio; isso ainda precisa de validacao de execucao. Os frames `VdSwap` continuam sendo pedidos do guest, nao prova de imagem apresentada. Menu principal nao validado.
- A tentativa 190 passou por `XAudioGetSpeakerConfig`, alcançou 214.180.955 instrucoes e parou em `xboxkrnl!0x01F3` (`XAudioRegisterRenderDriverClient`). O chamador fornece um par callback/contexto e um out-param para o handle do driver.
- Para a inicializacao sem backend de audio, o Runner agora registra ate oito clientes como handles `0x4155xxxx` sem invocar callback de audio; isso permite ao jogo inicializar o subsistema. `XAudioGetSpeakerConfig` retorna a configuracao padrao `0x00010001`, alinhada ao export de referencia do Xenia. A reproduzir na proxima execucao.
- A tentativa 191 atravessou o registro de cliente de audio, confirmou `KeSetEvent` no caminho e parou em 214.181.795 instrucoes em `xboxkrnl!0x01F8` (`XAudioGetVoiceCategoryVolume`, categoria 1, out-param float). Adicionado retorno de volume 1.0f e sucesso. Sem callback/mix de audio; falta validar nova execucao.
- A tentativa 192 compilou e atravessou `XAudioGetVoiceCategoryVolume`; avancou a 214.478.543 instrucoes. A limpeza de um item distinto (`0x3E0995C8`, ajustado pelo guest para `0x3E0995B8`) terminou em `lbz` invalido no XMem (`PC 0x823E84DC`, endereco calculado `0xFE8995AD`). O diagnostico anterior esta preso ao bloco DA80; a proxima tentativa registra predicado de ownership e ponteiro efetivamente enviado ao fallback para instancias na faixa 0x3E000000.
- A tentativa 193 reproduziu 214.478.543 instrucoes e o stop em `0x823E84DC`, com `0xFE8995AD`. A sonda ampla mostrou o predicado do subheap retornando verdadeiro para muitos objetos `0x3E...`; portanto, esses enderecos estao sendo roteados ao metodo do subheap. O objeto `0x3E0995C8` e ajustado para `0x3E0995B8`, mas o caminho seguinte ainda chega ao XMem generico com `0xFE8995B8`. A tentativa 194 vai capturar os registradores logo apos o ajuste e os argumentos exatos do fallback para localizar onde surge o prefixo `FE`.
- A tentativa 194 confirmou o ponto em que a faixa `0xFE` aparece: o guest entrega ao gerenciador `r31=0xFE8995B8` para o fallback XMem, enquanto `r5` preserva `0x3E0995B8`. A instrucao anterior do guest le o primeiro DWORD no objeto `0x3E0995B8` e o fluxo mais adiante usa esse dado como ponteiro de liberacao. Portanto, o valor invalido e conteudo/encadeamento guest antes do fallback, nao uma extensao de endereco introduzida pelo host. A proxima tentativa observa quem escreve a vizinhanca de `0x3E0995B8` e o valor armazenado antes do destrutor.
- A tentativa 195 repetiu o estado em 214.478.543 instrucoes. A leitura de `0x3E0995B8` antes da falha mostra dados de objeto (nao o ponteiro `0xFE8995B8`), e nao houve store observado nessa janela exata durante a vida da instancia. O valor de liberacao parece surgir mais adiante no fluxo de limpeza; aumentei a captura dos registradores/instrucoes desse trecho para acompanhar a transformacao no guest.
- A tentativa 196 repetiu 214.478.543 instrucoes e a falha `0xFE8995AD`. O watch da instancia identificou stores de inicializacao em `0x82F8FE84..FE9C`: a area `0x3E0995A8..D7` recebe floats `1.0`, links `0x3E0995CC` e vtable `0x8227B7A0`. O trace mostra a funcao em `0x82F89DD8..E40` calculando campos derivados desse objeto; o endereco FE nao e copiado diretamente do primeiro DWORD. A captura seguinte segue ate o call em torno de `0x82F89E5C`, que leva ao dispatch de liberacao.
- A tentativa 197 novamente parou em 214.478.543. O trace estendido provou que o callback de remocao `0x82BA90D8` recebe `r3=0x3E0995B8` e `r4=0x3F800000`, calculado por `0x82F89E54` como `flags & 1.0f`. O retorno ao caller ocorre em `0x82F89E5C`; em seguida a rotina cai no free invalido. Vou registrar a rotina `0x82BA90D8..` para entender esse argumento e o ponteiro que ela envia ao heap.
- A tentativa 198 reconfirmou que `0x82BA90D8` faz a remocao/list unlink e, no modo observado, segue `0x82BA9018 -> 0x823F3508` com `r5=0x3E0995B8`. O byte global de modo continua zero, entao o caminho nao desliga a lista antes de destruir o item. A proxima captura abre `0x823F3508`, chamada com flag `0x13`, para determinar onde converte o objeto em `0xFE8995B8` antes do free.
- A tentativa 199 confirmou a cadeia da desalocacao: `823F3508` recebe `r5=0x3E0995B8`, le `0x3F800000` em `-4` (campo de float do subobjeto) e calcula `0xFE8995B8`. A evidencia de construcao mostra a vtable do objeto completo em `0x3E0995C8` e prefixo zero em `0x3E0995C4`. Adicionada uma sonda estrita na chamada de free: so tenta restaurar `+16` quando o endereco calculado cai na faixa invalida, o candidato tem prefixo zero e vtable legivel. A proxima execucao valida se o heap aceita o ponteiro restaurado.
- A tentativa 200 aceitou o candidato C8 (prefixo zero e vtable valida), mas o predicado de subheap o recusou; o fallback XMem entao interpretou os floats do objeto como metadados e chegou a `0x823E5104` (`0x3E0D8DBD`). Isso mostra que corrigir o objeto completo para C8 ainda usa o allocator errado. Na tentativa 201, a sonda passa o ponteiro ajustado B8 diretamente ao dispatcher global, para verificar se o subheap reconhece e libera o bloco sem ler o prefixo XMem.
- A tentativa 201 foi compilada, mas interrompida manualmente aos 50 s, quando havia chegado a 150 milhoes de instrucoes; nao conta como falha do guest nem como validacao da sonda, que ainda nao havia sido alcancada.
- A tentativa 202 executou ate 214.478.636 instrucoes e reproduziu a falha de liberacao. A sonda identificou objeto `0x3E0995C8` com vtable valida, mas o ponteiro interior `0x3E0995B8` nao pertence ao subheap `0x8349FF80`. O fallback XMem le `0x3F800000` em `B8-4` e usa esse float como ponteiro de lista, parando em `0x823E5200`. A tentativa 200 com `C8` tambem desviou ao fallback e falhou. Portanto, nao e seguro forcar B8/C8 no XMem nem ignorar a liberacao: falta identificar qual heap/pool alocou a instancia e qual ponteiro base seu contrato exige. A meta segue sem menu validado; o painel do Runner e os dois pedidos VdSwap nao comprovam imagem do jogo.
- A tentativa 203 experimentou o candidato `A8` (`B8-0x10`) com a validação estrita da vtable. O fallback continuou falhando em `0x823E5200` ao ler `0x3F800000`; no estado interno o XMem chegara a `0x3E099598`, portanto esse ajuste de ponteiro também não serve. O dump de bytes revelou `0x3E0083A0` em `A4`, floats de `A8..C4` e vtable em `C8`; isso prova que `A8` não contém um cabeçalho XMem válido. A sonda de escrita de tentativa anterior mostra que os campos são gravados pelo guest em `0x82F8FE78..FE9C` e depois por `0x82FA3154..3184`; falta seguir o construtor até a alocação/objeto proprietário. Removi a alteração de registrador: a sonda fica apenas observacional até conhecermos o contrato. Sem menu validado.
- A tentativa 204 voltou ao caminho original sem mutacao e repetiu a falha em 214.478.543 (`0x823E84DC`, endereco `0xFE8995AD`). A sonda do construtor, em `0x82F8FE78`, registrou `this=0x3E0995C8`, base preservada em `r31=0x3E099560` e chamador `0x82F91678`. O chamador pediu 412 bytes (`0x19C`) em `0x82F89ED8`; o construtor posiciona o objeto em `base+0x68`, enquanto a lista remove `base+0x58`. Isso identifica a alocacao proprietaria, diferente dos candidatos internos B8/C8/A8. Tentativa 205 testara unicamente o inicio rastreado da alocacao (`B8-0x58`) para o free dessa instancia; ainda nao validado.
- A tentativa 205 testou a base rastreada `0x3E099560`. O predicado de subheap também a recusou; o fallback XMem avançou 84 instruções e falhou em `0x823E4FF4` ao ler `0x11C`. O dump mostra `0x19C` em `base-0x10`, campos zero no prefixo imediato e uma vtable em `base`; a rotina genérica não aceita esse bloco como ponteiro livre. A alteração de registrador foi removida. A próxima coleta desmontará a rotina `0x82F89ED8` que atendeu ao pedido de 412 bytes para descobrir como ela marca/aloca esse bloco e qual caminho o libera.
- A tentativa 206 confirmou que, sem a sonda mutante, o mesmo free inválido retorna em 214.478.543 instruções. A captura identificou `0x82F89ED8` como wrapper que repassa a alocação de 412 bytes ao manager de recursos `0x834C4E28`; a alocação passa pelo método `0x82F89AD0` e bookkeeping de pool, portanto o fallback XMem é incompatível. Na tentativa 207 vou coletar vtable e campos desse manager para encontrar o método de liberação pareado.
- A tentativa 207 não avançou além de 214.478.543; o contexto de arena `0x834C4E28` começa zerado e não possui vtable na palavra inicial. O bloco alocado tem uma vtable própria (`0x8227B870`) na base `0x3E099560`. A próxima coleta lê os slots dessa vtable para identificar um destrutor ou método de retorno ao pool; nenhuma substituição de ponteiro fica ativa.
