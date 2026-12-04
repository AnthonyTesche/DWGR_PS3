# Estado do port: Drakengard 3

Alvo ativo: versão PS3 USA, ID `BLUS31197`. O arquivo local fornecido, `Drakengard 3 (USA) (En,Fr).7z`, é um dump de diretório PS3, não uma imagem de disco. O firmware e os arquivos do jogo permanecem fora do repositório.

## Estado atual

- O dump foi extraído para uso local e convertido em uma imagem ISO9660/Joliet com estrutura de disco PS3. A imagem de teste fica em `/private/tmp/Drakengard3-BLUS31197.iso` e não deve ser versionada nem distribuída.
- O PUP local instala pelo fluxo do navegador e a ISO é reconhecida. A leitura do disco chega à execução do PPU principal; o cache de leitura de 64 KiB reduziu o tempo de varredura inicial de vários minutos para cerca de 30 segundos.
- O jogo ainda não iniciou a renderização. O PPU chega ao EBOOT e executa código de inicialização; neste boot não ocorreu `checkStackCookie()` nem apareceu frame.
- O word de proteção do heap Emscripten (`0x63736d65`, `emsc`) muda para `0x6b12xxxx`. O último probe localizou a primeira observação da mudança no PPU principal após 12.288 retornos ao dispatcher, com `CIA=0x89a10`; o último bloco contém stores a partir de `0x19c01f0`. O histórico dos últimos 64 stores do PPU aponta para endereços guest válidos (`0x19c01f0–0x19c026c`, faixa linear `0x54c01f0–0x54c026c`), portanto ainda não identificou a escrita que atinge `HEAPU32[0]`.
- Foi corrigido o despacho inicial HLE para não formar `CIA-4` quando CIA é zero e `vm::get_addr(nullptr)` agora retorna zero, como sua documentação já especificava. Esse ajuste não resolveu sozinho a corrupção. As limpezas diretas de memória VM em `vm.cpp` passaram a validar o intervalo completo em WebAssembly.
- A etiqueta de compilação exibida na página pode continuar mostrando o horário de compilação de `Main.cpp`, mesmo quando o WASM relinka com alterações de outros arquivos. Hashes dos artefatos local e servido foram iguais; cache antigo não explica o resultado observado.
- Não há defeito confirmado na ISO. A ISO é reconhecida e chega ao EBOOT; a corrupção continua sendo investigada no runtime/port.
- A PC `0xe993ac` contém `lhzu r0,2(r3)`, seguido de teste e retorno ao mesmo endereço se o caractere não for NUL. É uma varredura de texto largo, não evidência suficiente de um wait flag. O probe de escrita a tratava como espera e precisa ser interpretado como uma medição provisória.
- A telemetria do cartão de boot foi corrigida: `samples` agora conta snapshots completos e CIA/GPR são lidos no mesmo intervalo. A captura antiga `CIA=0xe993ac`/`r3=0x15e52d4` era incoerente, porque CIA era atualizada em todo despacho e os registradores somente a cada 1024; ela não prova que o PPU estivesse preso na varredura de texto.
- O cartão de carregamento agora reporta cada leitura de disco (`#`, bytes, offset e leitura vazia/erro) em vez de apenas a primeira. Isso distingue uma espera do PPU por uma resposta Range de uma rotina travada. O build de produção do frontend compilou com um aviso de variável `initResult` não usada em `Rpcs3Module.ts`.
- Após reconstruir `Rpcs32048`, uma execução chegou novamente a `0xe993ac`; ainda não foi confirmado avanço dessa rotina nem apareceu frame. Uma recarga posterior ficou na inspeção ISO (`progress=396`) antes de criar a thread PPU. A porta HTTP local `127.0.0.1:8008`, que fornece a ISO por Range, recusou conexão. Uma tentativa de bind local foi bloqueada pelo sandbox; o primeiro pedido de permissão elevada foi rejeitado porque escutaria em todas as interfaces. O retry com `--bind 127.0.0.1` encontrou a porta reservada, mas sem serviço acessível. O boot recente é inconclusivo por falta do servidor local, não por defeito confirmado na ISO.
- `build_wasm.sh 2048` compila e linka o alvo WebGPU de 2048 MB. Compilar não demonstra que o jogo seja jogável.

## Próximos passos

1. Encontrar a operação que altera `HEAPU32[0]`; o histórico atual cobre stores PPU traduzidos, mas não identifica a escrita culpada.
2. Corrigir a corrupção do heap e remover as sondas temporárias que não forem necessárias.
3. Manter a telemetria de CIA/GPR coerente e, quando o Range server local estiver disponível, repetir o boot; acompanhar a rotina em `0xe993ac` somente se ela reaparecer com snapshots coerentes.
4. Confirmar que o boot progride e então investigar criação de SPU, comandos RSX, apresentação WebGPU, entrada e áudio.
5. Validar entrada e áudio, depois medir memória e desempenho no navegador alvo.

## Verificações realizadas

- `build_wasm.sh 2048`: compilação e link concluídos, WASM de aproximadamente 12.9 MB.
- Browser (4 dez. 2026): o build `Rpcs32048` compilou e foi implantado; a recarga exibiu `progress=396` sem servidor acessível em `127.0.0.1:8008`, sem thread PPU nem frame. Compilar não confirma jogo jogável.
- Builds com sondas VM/PPU: `build_wasm.sh 2048` compilou e implantou o artefato de aproximadamente 13.1 MB; `git diff --check` passou antes das últimas sondas de histórico.
- Browser em `127.0.0.1:3030`: PUP instalado e ISO reconhecida; PPU principal chegou ao EBOOT e depois abortou em `checkStackCookie()`. O histórico dos stores PPU não mostrou endereço linear próximo de zero; sem frames e sem jogo jogável ainda.
- Não versionar dumps, PUP, imagem convertida, chaves nem arquivos derivados da cópia do usuário.
