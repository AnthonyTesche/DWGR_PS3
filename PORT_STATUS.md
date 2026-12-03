# Estado do port: Dynasty Warriors: Gundam Reborn

Alvo confirmado: versão PS3 europeia BLES02057, disponível localmente no arquivo multipartido `Dynasty.Warriors.Gundam.Reborn.PS3-DUPLEX/`.

## Estado atual

- O arquivo local foi reconhecido como 65 volumes RAR e extraído integralmente para `/private/tmp/dwg3-reborn/` (cerca de 11 GB extraídos). A extração inclui `PS3_GAME/USRDIR/EBOOT.BIN`, `LINKDATA_PS3/` e `PS3_UPDATE/PS3UPDAT.PUP`. Os binários permanecem fora do repositório.
- A base está na fork RPCS3 em `main`. O alvo wasm 2048 compila e linka com `HAS_EMUCORE`; compilação/link não demonstram inicialização do jogo.
- O UI atual aceita arquivos `.iso`, `.bin`, `.pkg`, `.elf` e `.self`; não oferece seletor de diretório de jogo. A ponte C++ `JsDiscFile` é uma ponte de leitura de imagem de disco, não de árvore de arquivos extraída.
- A interface aceita um `.PUP` selecionado pelo usuário e chama a rotina nativa do RPCS3 (`pup_object`, `SCEDecrypter`, `tar_object`). O PUP é gravado em blocos no MEMFS e os arquivos de firmware ficam em MEMFS, sem persistência entre recargas. Na validação browser com o PUP local de 204 MB, o runtime wasm encerrou durante o upload/processamento antes de retornar status; a instalação não está confirmada.
- A inicialização da pasta de jogo extraída segue sem suporte. A ponte existente lê imagens de disco sob demanda; ela não mapeia diretórios locais nem lê `LINKDATA_PS3`.
- O CMake do alvo wasm tem `HAS_EMUCORE` e caminho para `Emu.BootGame`, porém o checkout raso atual aponta para um commit inicial e inclui código marcado como POC/stub. A documentação de roadmap do próprio fork enumera bloqueios em execução PPU/SPU, inicialização de firmware, comandos RSX e desempenho.

## Próximas etapas técnicas

1. Fixar uma revisão da fork em que o core emulador e o fluxo de boot estejam realmente integrados; verificar todos os patches locais antes de atualizar o checkout.
2. Substituir MEMFS por armazenamento persistente apropriado (OPFS/WasmFS ou outro backend compatível com pthreads) para firmware e dados do usuário, sem empacotar conteúdo protegido no site ou no Git.
3. Implementar carregamento da pasta de jogo via File System Access API/OPFS e adaptadores de filesystem no RPCS3, ou suportar uma imagem de disco PS3 válida por leitura sob demanda. Não copiar gigabytes para MEMFS.
4. Inicializar RPCS3 e carregar BLES02057; corrigir primeiro erros determinísticos de boot observados nos logs.
5. Confirmar comandos RSX reais, apresentação WebGPU e entrada do usuário. Medir memória e desempenho no navegador alvo; só então otimizar PPU/SPU e considerar AOT/JIT.
6. Não distribuir jogo, firmware, chaves ou dados protegidos. A entrega futura deve receber dados locais do usuário e manter as licenças do emulador.

## Verificação alcançada

`unar` listou 65 volumes e completou a extração. `build_wasm.sh 2048` compilou e linkou o core wasm com os bindings do instalador; `npm run build` produziu a interface de produção. O app inicializou no browser, mas a instalação do PUP falhou por encerramento do runtime e o jogo ainda não foi iniciado; este port não está jogável. Próximo passo: reduzir o custo de upload (IndexedDB/OPFS ou stream de arquivo) e instrumentar o runtime para capturar o ponto de encerramento antes de tentar instalar novamente.
