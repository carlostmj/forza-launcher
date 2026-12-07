# Subsistema Gráfico e Emulação da GPU (Xenos)

Este documento descreve o funcionamento do subsistema gráfico do Xbox 360, a GPU "Xenos" (ATI/AMD) e a rota para a renderização do primeiro frame (`VdSwap`).

## Estado atual neste Runner

O código atual ainda não implementa o processador de comandos PM4, renderização
Xenos, untile dos buffers ou apresentação de pixels do guest. `VdInitializeEngines`
e `VdInitializeRingBuffer` são registrados como eventos de diagnóstico; as
escritas MMIO são armazenadas na memória guest e anotadas, sem executar comandos
da GPU. `VdSwap` aciona um callback de diagnóstico, não uma cadeia gráfica
completa. A janela Win32 atual mostra estado do runtime até existir uma imagem
real do jogo.

Uma implementação de referência descreve o ring buffer e os comandos PM4 no
[Xenia GPU documentation](https://github.com/xenia-project/xenia/blob/master/docs/gpu.md).

---

## 1. Arquitetura da GPU Xenos

A GPU do Xbox 360 é um processador gráfico customizado com arquitetura de shaders unificados e 10 MB de memória eDRAM de altíssima largura de banda embutida na matriz para operações de ROP (blend, multisampling e depth stencil).

### Componentes Principais
- **Command Ring Buffer (Ring Buffer PM4):**
  - A CPU não desenha diretamente na tela. Em vez disso, o driver Direct3D da CPU escreve pacotes de comandos (Type-0 e Type-3 PM4) em um buffer circular na memória principal do guest.
  - A GPU lê esses pacotes através de um ponteiro de leitura (`RPTR`) e executa comandos como `SET_CONSTANT`, `DRAW_INDEX`, `SET_STATE` e `SWAP`.
- **Registradores de Controle de Exibição (Vd* APIs):**
  - O kernel e a camada gráfica utilizam funções de controle de vídeo:
    - `VdInitGraphicsContainer`: Inicializa o contexto de vídeo e estruturas da GPU.
    - `VdSwap`: Realiza a troca de buffers (Flip / Present) entre o front-buffer e o back-buffer. **Este é o marco final do primeiro frame visível do jogo.**
    - `VdEnableRingBufferPointers`: Conecta os ponteiros de controle de leitura/escrita do Ring Buffer entre CPU e GPU.

---

## 2. Camada de Apresentação no Host (PC)

Para exibir o jogo na tela do Windows PC:
1. **Janela Win32:** Criada pelo `Xbox360Runner` com dimensões padrão de 1280x720; hoje mostra diagnóstico do runtime.
2. **Swap Chain:** Ainda precisa ser implementada para transferir o framebuffer do guest à janela do host.
3. **Tiling / Untiling:** A leitura dos formatos Xenos e a conversão para pixels visíveis também permanecem pendentes.
