# Estado do port: Drakengard 3

## Referência: Skate 3 no navegador

- A página `skate.aaddpp.lol` se identifica como um jogo de fãs; as fontes consultadas descrevem uma reimplementação Rust/WebGPU que carrega dados preparados do Skate 3. Não é uma execução de RPCS3, não é um port do binário de PS3 e não encontrei um repositório público verificável do código específico do site aaddpp.
- O projeto público relacionado `SK8-ENGINE/skate-3-rust-engine` é uma reimplementação Rust/Bevy baseada em pesquisa sobre a versão Xbox 360. É GPL-3.0-only, enquanto esta base RPCS3 é GPL-2.0-only; não importar nem vincular seu código nesta árvore. Seu trabalho de engenharia reversa e seus dados são específicos ao Skate 3 e não resolvem a falha de boot do Drakengard 3.
- Aplicação ao port atual: manter o caminho de emulação RPCS3 para executar o jogo PS3 real. A referência demonstra uma estratégia alternativa de reimplementar um jogo em outro engine, mas não fornece uma correção compatível para a corrupção do heap observada aqui.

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
- Uma sonda no `LHZU` de `0xe993ac` registrou 4.987 execuções, e a telemetria de branches registrou 141.924 branches; o último foi `0xe993b4 → 0xe993ac`, o retorno do teste de string ao load. Após 5 s, ambos os contadores continuavam iguais, sem progresso visual. O contador não descreve o cursor de cada iteração, então não conclui que a string em si seja a causa. O estado congelado pode ser uma falha/trap do worker PPU: o frontend já suprimia alguns overlays wasm e ainda não mostrava o erro na tela.
- O loading foi ajustado para capturar erros wasm fatais de `error`, `unhandledrejection` e `onAbort` e exibi-los no cartão. O frontend compilou; a próxima inicialização deve confirmar se chega uma mensagem de erro ou se o worker fica ativo sem novas instruções.
- Após reconstruir `Rpcs32048`, uma execução chegou novamente a `0xe993ac`; ainda não foi confirmado avanço dessa rotina nem apareceu frame. Uma recarga posterior ficou na inspeção ISO (`progress=396`) antes de criar a thread PPU. A porta HTTP local `127.0.0.1:8008`, que fornece a ISO por Range, recusou conexão. Uma tentativa de bind local foi bloqueada pelo sandbox; o primeiro pedido de permissão elevada foi rejeitado porque escutaria em todas as interfaces. O retry com `--bind 127.0.0.1` encontrou a porta reservada, mas sem serviço acessível. O boot recente é inconclusivo por falta do servidor local, não por defeito confirmado na ISO.
- `build_wasm.sh 2048` compila e linka o alvo WebGPU de 2048 MB. Compilar não demonstra que o jogo seja jogável.
- A falha fatal foi reproduzida com o cartão mostrando telemetria completa: `HEAPU32[0]` começa em `0x63736d65` e passa a `0x6b12xxxx`; o PPU principal chega ao `EBOOT` e entra na rotina de varredura de string `0xe993ac`, sem frames. O último abort informa `Runtime error: The application has corrupted its heap memory area (address zero)!`.
- A leitura da ISO continua completando (`#46`, 184.327/184.327 bytes no offset `0x2045200`), e o worker do disco não registrou escrita sobre a palavra zero. O snapshot capturado após corrupção mostrou `vmBase=0x03b00000`, PPU `CIA=0x89a10`, opcode `stw r7,0(r5)`, `r5=0x019c02d0`; o destino traduzido fica dentro da VM e não explica o endereço linear zero.
- As sondas pós-store para stores normais do PPU e `DCBZ` não encontraram a transição do cookie. A captura inicial observou a palavra já corrompida no store PPU `CIA=0xe9c7e0`, `EA=0x50040b40`, que também não é um alias do endereço zero. Isso aponta para uma escrita anterior fora desses caminhos, mas ainda não identifica a origem.
- O painel de erro agora conserva e exibe a telemetria nativa e o estado de leitura do disco. A sonda compara a palavra do heap após stores até detectar a primeira corrupção e então desliga a leitura por store; também captura a folga da pilha WebAssembly ao atingir a profundidade 999.
- O build com sondagem extra de pré-store compilou, mas deixou o renderer do browser sem responder antes de retornar o estado do boot. A sonda de pré-store foi removida e o build leve recompilado com sucesso. Não foi possível verificar o novo contador de folga da pilha nesta última tentativa.

## Próximos passos

1. Encontrar a operação que altera `HEAPU32[0]`; os stores PPU normais, `DCBZ` e o worker do disco não explicam a primeira alteração observada.
2. Corrigir a corrupção do heap e remover as sondas temporárias que não forem necessárias.
3. Repetir o boot com o loading exibindo erros wasm e usar a sonda de branches para diferenciar crash do worker de espera/loop; remover as sondas temporárias após localizar o primeiro ponto de divergência.
4. Confirmar que o boot progride e então investigar criação de SPU, comandos RSX, apresentação WebGPU, entrada e áudio.
5. Validar entrada e áudio, depois medir memória e desempenho no navegador alvo.

## Verificações realizadas

- `build_wasm.sh 2048`: compilação e link concluídos, WASM de aproximadamente 12.9 MB.
- Browser (4 dez. 2026): o build `Rpcs32048` compilou e foi implantado; a recarga exibiu `progress=396` sem servidor acessível em `127.0.0.1:8008`, sem thread PPU nem frame. Compilar não confirma jogo jogável.
- Builds com sondas VM/PPU: `build_wasm.sh 2048` compilou e implantou o artefato de aproximadamente 13.1 MB; `git diff --check` passou antes das últimas sondas de histórico.
- Builds de instrumentação (4 dez. 2026): `build_wasm.sh 2048` compilou e implantou o artefato de aproximadamente 13.4 MB. O boot instrumentado reproduziu o cookie de heap alterado; nenhuma transição foi atribuída a stores PPU comuns ou `DCBZ`. A sonda dupla por store foi removida por custo excessivo, e a sonda restante agora se desliga depois da primeira observação. O renderer do browser não respondeu às capturas seguintes; o artefato mais recente compilou com sucesso, mas ainda não foi validado no browser.
- Browser em `127.0.0.1:3030`: PUP instalado e ISO reconhecida; PPU principal chegou ao EBOOT e depois abortou em `checkStackCookie()`. O histórico dos stores PPU não mostrou endereço linear próximo de zero; sem frames e sem jogo jogável ainda.
- Não versionar dumps, PUP, imagem convertida, chaves nem arquivos derivados da cópia do usuário.
