# Estado do port: Drakengard 3

Alvo ativo: versão PS3 USA, ID `BLUS31197`. O arquivo local fornecido, `Drakengard 3 (USA) (En,Fr).7z`, é um dump de diretório PS3, não uma imagem de disco. O firmware e os arquivos do jogo permanecem fora do repositório.

## Estado atual

- O dump foi extraído para uso local e convertido em uma imagem ISO9660/Joliet com estrutura de disco PS3. A imagem de teste fica em `/private/tmp/Drakengard3-BLUS31197.iso` e não deve ser versionada nem distribuída.
- O PUP local instala pelo fluxo do navegador e a ISO é reconhecida. A leitura do disco chega à execução do PPU principal; o cache de leitura de 64 KiB reduziu o tempo de varredura inicial de vários minutos para cerca de 30 segundos.
- O jogo ainda não iniciou a renderização. O PPU chega ao EBOOT e executa código de inicialização, mas a página aborta em `checkStackCookie()` antes de qualquer frame.
- O word de proteção do heap Emscripten (`0x63736d65`, `emsc`) muda para `0x6b12xxxx`. O último probe localizou a primeira observação da mudança no PPU principal após 12.288 retornos ao dispatcher, com `CIA=0x89a10`; o último bloco contém stores a partir de `0x19c01f0`. O histórico dos últimos 64 stores do PPU aponta para endereços guest válidos (`0x19c01f0–0x19c026c`, faixa linear `0x54c01f0–0x54c026c`), portanto ainda não identificou a escrita que atinge `HEAPU32[0]`.
- Foi corrigido o despacho inicial HLE para não formar `CIA-4` quando CIA é zero e `vm::get_addr(nullptr)` agora retorna zero, como sua documentação já especificava. Esse ajuste não resolveu sozinho a corrupção. As limpezas diretas de memória VM em `vm.cpp` passaram a validar o intervalo completo em WebAssembly.
- A etiqueta de compilação exibida na página pode continuar mostrando o horário de compilação de `Main.cpp`, mesmo quando o WASM relinka com alterações de outros arquivos. Hashes dos artefatos local e servido foram iguais; cache antigo não explica o resultado observado.
- Não há defeito confirmado na ISO. A ISO é reconhecida e chega ao EBOOT; a corrupção continua sendo investigada no runtime/port.
- Esta captura indica um bloqueio de inicialização no runtime/boot atual; não prova que a ISO esteja defeituosa. O diagnóstico da cópia anterior de *Dynasty Warriors: Gundam Reborn* é histórico e não se aplica automaticamente a este alvo.
- `build_wasm.sh 2048` compila e linka o alvo WebGPU de 2048 MB. Compilar não demonstra que o jogo seja jogável.

## Próximos passos

1. Encontrar a operação que altera `HEAPU32[0]`; o histórico atual cobre stores PPU traduzidos, mas não identifica a escrita culpada.
2. Corrigir a corrupção do heap e remover as sondas temporárias que não forem necessárias.
3. Identificar a rotina que mantém a espera em `0xe993ac` e seguir a criação de workers PPU/SPU; corrigir a sincronização sem forçar flags da memória do jogo.
4. Repetir o boot, confirmar que progride e então investigar criação de SPU, comandos RSX, apresentação WebGPU, entrada e áudio.
5. Validar entrada e áudio, depois medir memória e desempenho no navegador alvo.

## Verificações realizadas

- `build_wasm.sh 2048`: compilação e link concluídos, WASM de aproximadamente 12.9 MB.
- Browser (3 dez. 2026): PUP instalado, ISO reconhecida, PPU chegou a `0xe993ac`; após 3 minutos, a espera por zero em `r3+2` (`0x0065`) persistiu, `heap0=0x6b121260`, sem frames. Esta sessão não registrou abort.
- Builds com sondas VM/PPU: `build_wasm.sh 2048` compilou e implantou o artefato de aproximadamente 13.1 MB; `git diff --check` passou antes das últimas sondas de histórico.
- Browser em `127.0.0.1:3030`: PUP instalado e ISO reconhecida; PPU principal chegou ao EBOOT e depois abortou em `checkStackCookie()`. O histórico dos stores PPU não mostrou endereço linear próximo de zero; sem frames e sem jogo jogável ainda.
- Não versionar dumps, PUP, imagem convertida, chaves nem arquivos derivados da cópia do usuário.
