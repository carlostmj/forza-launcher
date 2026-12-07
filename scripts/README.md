# Scripts Python

Scripts auxiliares para análise e diagnóstico do código PowerPC/XEX. Eles são
executados manualmente e não são necessários para compilar ou iniciar o Runner.

## Análise

Os scripts ficam em `scripts/analysis/`:

- `check_rlwinm.py`, `check_savegpr.py`: verificações pontuais de instruções e rotinas.
- `decode_block.py`, `test_disasm.py`, `disasm_caller.py`, `find_caller.py`, `find_disasm.py`: desmontagem e inspeção de blocos/caller.
- `search_88.py`, `search_all_88.py`, `search_out_88.py`: buscas de padrões `0x88`.
- `sim_func.py`: simulação auxiliar de função.

Execute a partir da raiz do projeto, por exemplo:

```powershell
python .\scripts\analysis\check_rlwinm.py
```

Alguns scripts podem conter caminhos ou endereços de análise específicos; confira
o conteúdo antes de reutilizá-los para outro XEX.

## Extração de mídia

Utilitários de diagnóstico de arquivos ZIP/XMem ficam em
`scripts/archive_extraction/`. O extrator mantido para uso repetível fica em
`tools/extract_xmem_archives.py`; ele valida tamanho e CRC dos membros extraídos.
Exemplo:

```powershell
python .\tools\extract_xmem_archives.py --help
python .\scripts\archive_extraction\find_archive_members.py "C:\caminho\Forza Horizon\media"
```

Os scripts em `scripts/archive_extraction/` são auxiliares específicos de
investigação; confira os argumentos antes de executá-los.
