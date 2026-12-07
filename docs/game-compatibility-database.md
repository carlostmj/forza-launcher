# Banco de compatibilidade de jogos

O `Xbox360Runner` mantém o catálogo deste runtime em:

```text
%LOCALAPPDATA%\YnixLabs\Xbox360Runner\game_compatibility.json
```

Cada perfil é identificado pelo par Title ID e Media ID. O Runner atualiza o
perfil ao carregar e executar um XEX e guarda versão/entry point/tamanho do XEX,
bibliotecas e ordinais importados, requisitos padrão de stack/heap, dispositivos
montados, estado gráfico observado, problemas, contagem de frames, Stop Reason e
relatório RE Lab.

O Xenon RE Lab exporta descobertas de APIs por biblioteca e ordinal, incluindo
assinatura, confiança, PC/LR e notas. Entradas com confiança `Unknown` são
registradas como imports ainda não implementados. Só descobertas `Confirmed`
com assinatura entram em `SharedApis`; no carregamento de outro XEX, o Runner
mostra conhecimento confirmado associado às bibliotecas importadas. Isso serve
como evidência reutilizável e não injeta automaticamente uma implementação no
kernel.

Consultar perfis e conhecimento compartilhado:

```powershell
Xbox360Runner.exe --list-game-profiles
Xbox360Runner.exe --show-game-profile 0x4D5309C9 0x2DC7007B
Xbox360Runner.exe --list-shared-apis
```

Um campo vazio significa “ainda não catalogado”. Uma descoberta em um jogo não
prova compatibilidade geral; confirme a semântica e registre evidência antes de
promovê-la a `Confirmed`.
