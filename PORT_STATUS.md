# Estado do port: Dynasty Warriors: Gundam Reborn

Alvo confirmado: versão PS3 europeia BLES02057, disponível localmente no arquivo multipartido `Dynasty.Warriors.Gundam.Reborn.PS3-DUPLEX/`.

## Estado atual

- O arquivo local foi reconhecido como 65 volumes RAR e extraído integralmente para `/private/tmp/dwg3-reborn/` (cerca de 11 GB extraídos). A extração inclui `PS3_GAME/USRDIR/EBOOT.BIN`, `LINKDATA_PS3/` e `PS3_UPDATE/PS3UPDAT.PUP`. Os binários permanecem fora do repositório.
- A base está no commit `fa2a7bb` da fork. O build local atual gera `Rpcs31024.wasm` (~14 MB), mas compilação/link não demonstram inicialização do jogo.
- O UI atual aceita arquivos `.iso`, `.bin`, `.pkg`, `.elf` e `.self`; não oferece seletor de diretório de jogo. A ponte C++ `JsDiscFile` é uma ponte de leitura de imagem de disco, não de árvore de arquivos extraída.
- A configuração do browser busca firmware em `js/rpcs3_browser/public/dev_flash/`, que não existe neste checkout. O `PS3UPDAT.PUP` do jogo é instalador de firmware, não uma pasta `dev_flash` pronta para o emulador.
- O CMake do alvo wasm tem `HAS_EMUCORE` e caminho para `Emu.BootGame`, porém o checkout raso atual aponta para um commit inicial e inclui código marcado como POC/stub. A documentação de roadmap do próprio fork enumera bloqueios em execução PPU/SPU, inicialização de firmware, comandos RSX e desempenho.

## Próximas etapas técnicas

1. Fixar uma revisão da fork em que o core emulador e o fluxo de boot estejam realmente integrados; verificar todos os patches locais antes de atualizar o checkout.
2. Definir um fluxo de firmware local do usuário, com instalação/importação persistente no navegador e sem empacotar firmware no site ou no Git.
3. Implementar carregamento da pasta de jogo via File System Access API/OPFS e adaptadores de filesystem no RPCS3, ou suportar uma imagem de disco PS3 válida por leitura sob demanda. Não copiar gigabytes para MEMFS.
4. Inicializar RPCS3 e carregar BLES02057; corrigir primeiro erros determinísticos de boot observados nos logs.
5. Confirmar comandos RSX reais, apresentação WebGPU e entrada do usuário. Medir memória e desempenho no navegador alvo; só então otimizar PPU/SPU e considerar AOT/JIT.
6. Não distribuir jogo, firmware, chaves ou dados protegidos. A entrega futura deve receber dados locais do usuário e manter as licenças do emulador.

## Verificação alcançada

`unar` listou 65 volumes e completou a extração. `build_wasm.sh 1024` compilou o core e linkou o módulo wasm. O jogo ainda não foi iniciado no browser; portanto, este port não está jogável.
