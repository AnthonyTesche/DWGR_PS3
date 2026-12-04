# Estado do port: Drakengard 3

Alvo ativo: versão PS3 USA, ID `BLUS31197`. O arquivo local fornecido, `Drakengard 3 (USA) (En,Fr).7z`, é um dump de diretório PS3, não uma imagem de disco. O firmware e os arquivos do jogo permanecem fora do repositório.

## Estado atual

- O dump foi extraído para uso local e convertido em uma imagem ISO9660/Joliet com estrutura de disco PS3. A imagem de teste fica em `/private/tmp/Drakengard3-BLUS31197.iso` e não deve ser versionada nem distribuída.
- O PUP local instala pelo fluxo do navegador e a ISO é reconhecida. A leitura do disco chega à execução do PPU principal; o cache de leitura de 64 KiB reduziu o tempo de varredura inicial de vários minutos para cerca de 30 segundos.
- O jogo ainda não iniciou a renderização. A captura no navegador mostra o PPU principal em `CIA=0xe993ac`, repetindo a espera por zero em `r3+2` (`0x0065`), sem threads PPU/SPU de trabalho nem frames.
- Em boots anteriores, o primeiro word do heap Emscripten, esperado como `0x63736d65` (`emsc`), mudou para valores da família `0x6b12xxxx`; uma dessas execuções abortou em `checkStackCookie()`. O boot mais recente ficou bloqueado no loader por mais de três minutos com `heap0=0x6b121260`, sem mostrar o abort nessa sessão.
- O watcher do worker de disco e as sondas de alias/escrita PPU/SPU/mapeamento da VM não relataram destino que alcance o byte zero. A build atual ampliou a sonda para traduções maiores que 32 bits e escritas diretas de VM via `g_sudo_addr`/memcpy; não houve alerta visível e a origem permanece desconhecida. Não há defeito confirmado na ISO.
- Esta captura indica um bloqueio de inicialização no runtime/boot atual; não prova que a ISO esteja defeituosa. O diagnóstico da cópia anterior de *Dynasty Warriors: Gundam Reborn* é histórico e não se aplica automaticamente a este alvo.
- `build_wasm.sh 2048` compila e linka o alvo WebGPU de 2048 MB. Compilar não demonstra que o jogo seja jogável.

## Próximos passos

1. Instrumentar as escritas de baixo nível que ainda não passam por `vm::base` nem `vm::write8`, incluindo cópias e acessos via `g_sudo_addr`, e localizar o endereço de origem que altera o cookie.
2. Corrigir a corrupção do heap e retirar as sondas temporárias que não forem necessárias.
3. Identificar a rotina que mantém a espera em `0xe993ac` e seguir a criação de workers PPU/SPU; corrigir a sincronização sem forçar flags da memória do jogo.
4. Repetir o boot, confirmar que progride e então investigar criação de SPU, comandos RSX, apresentação WebGPU, entrada e áudio.
5. Validar entrada e áudio, depois medir memória e desempenho no navegador alvo.

## Verificações realizadas

- `build_wasm.sh 2048`: compilação e link concluídos, WASM de aproximadamente 12.9 MB.
- Browser (3 dez. 2026): PUP instalado, ISO reconhecida, PPU chegou a `0xe993ac`; após 3 minutos, a espera por zero em `r3+2` (`0x0065`) persistiu, `heap0=0x6b121260`, sem frames. Esta sessão não registrou abort.
- Builds com sondas VM: `build_wasm.sh 2048` compilou duas vezes e implantou WASM de aproximadamente 13.6 MB; `git diff --check` passou.
- Browser em `127.0.0.1:3041`: firmware instalado e imagem reconhecida; execução em `CIA=0xe993ac`, `heap0=0x6b120f03`; uma execução anterior abortou em `checkStackCookie()`. A repetição na build atual em `127.0.0.1:3030` permaneceu parada no loader. Sondas de alias e worker de disco não localizaram a origem; sem frames.
- Não versionar dumps, PUP, imagem convertida, chaves nem arquivos derivados da cópia do usuário.
