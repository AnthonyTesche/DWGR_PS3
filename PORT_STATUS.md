# Estado do port: Drakengard 3

Alvo ativo: versão PS3 USA, ID `BLUS31197`. O arquivo local fornecido, `Drakengard 3 (USA) (En,Fr).7z`, é um dump de diretório PS3, não uma imagem de disco. O firmware e os arquivos do jogo permanecem fora do repositório.

## Estado atual

- O dump foi extraído para uso local e convertido em uma imagem ISO9660/Joliet com estrutura de disco PS3. A imagem de teste fica em `/private/tmp/Drakengard3-BLUS31197.iso` e não deve ser versionada nem distribuída.
- O PUP local instala pelo fluxo do navegador e a ISO é reconhecida. A leitura do disco chega à execução do PPU principal; o cache de leitura de 64 KiB reduziu o tempo de varredura inicial de vários minutos para cerca de 30 segundos.
- O jogo ainda não iniciou a renderização. O PPU principal fica em `CIA=0xe993ac`, repetindo uma espera por zero em `r3+2`, onde o valor observado é `0x0065`. Não foram observadas escritas que liberem essa espera nem threads PPU/SPU de trabalho ou frames do jogo.
- Esta captura indica um bloqueio de inicialização no runtime/boot atual; não prova que a ISO esteja defeituosa. O diagnóstico da cópia anterior de *Dynasty Warriors: Gundam Reborn* é histórico e não se aplica automaticamente a este alvo.
- `build_wasm.sh 2048` compila e linka o alvo WebGPU de 2048 MB. Compilar não demonstra que o jogo seja jogável.

## Próximos passos

1. Usar a amostra de registradores, memória ao redor de `r3` e instruções em `LR` para identificar a rotina que aguarda a inicialização.
2. Seguir a rotina de criação de workers PPU/SPU e primitivas de sincronização no RPCS3; corrigir a causa no emulador, sem forçar flags da memória do jogo.
3. Repetir um boot curto e confirmar que a espera progride; então investigar criação de SPU, comandos RSX e apresentação WebGPU.
4. Validar entrada e áudio, depois medir memória e desempenho no navegador alvo.

## Verificações realizadas

- `build_wasm.sh 2048`: compilação e link concluídos, WASM de aproximadamente 12.9 MB.
- Browser: PUP aceito, imagem reconhecida, execução chegou ao PPU em `0xe993ac`; após mais de dois minutos, o valor esperado continuava `0x0065`, sem frames observados.
- Não versionar dumps, PUP, imagem convertida, chaves nem arquivos derivados da cópia do usuário.
