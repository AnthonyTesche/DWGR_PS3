# Instruções do projeto

## Objetivo
- O alvo ativo do port é *Drakengard 3* (PS3 USA, BLUS31197), para execução no navegador por WebAssembly. O usuário confirmou que tem permissão para usar as cópias locais fornecidas.
- Use este repositório como base de emulação PS3 e mantenha o port focado em fazer o jogo real iniciar e ficar jogável no browser; demonstrações visuais, mockups e telas de launcher não contam como conclusão.
- Preserve os avisos e obrigações da licença GPL-2.0 da base RPCS3. Não redistribua firmware, imagem, arquivos do jogo, chaves ou outros dados fornecidos pelo usuário.
- Não afirme boot, renderização, desempenho ou jogabilidade sem evidência observada no browser com este jogo.
- Não implemente mecanismos para contornar DRM, criptografia, autenticação, proteções anticópia ou restrições da plataforma. O uso local autorizado da cópia não autoriza compartilhar chaves ou dados protegidos.
- O arquivo `Drakengard 3 (USA) (En,Fr).7z` fornecido pelo usuário é um dump de diretório PS3, não uma ISO. Ele pode ser inspecionado e extraído para testes locais; mantenha dump, imagem convertida e outputs fora do repositório e não os distribua.
- A cópia anterior de *Dynasty Warriors: Gundam Reborn* foi usada para diagnóstico histórico; não presuma que seus resultados de boot se aplicam a *Drakengard 3*.

## Estado e descoberta
- Antes de alterar código, examine apenas arquivos de texto relevantes do projeto: instruções locais, README, manifests, configuração de build e fontes.
- A cópia do jogo é entrada binária: leia nomes e metadados de forma direcionada; extraia somente para operação local necessária e nunca carregue conteúdo binário extenso no contexto.
- A base de emulação é uma fork de RPCS3 neste próprio repositório; preserve sua licença, histórico e alterações locais. Não sincronize ou sobrescreva mudanças do usuário.
- Confirme a estrutura existente e siga as convenções já estabelecidas. Não invente comandos, dependências, versões ou arquitetura como se já estivessem configurados.
- Se a árvore estiver vazia ou só houver material excluído, crie apenas o que a tarefa pede e registre decisões arquiteturais em documentação curta quando necessário.
- Para decisões ainda abertas, escolha a opção mais simples que mantenha módulos substituíveis e interoperabilidade web.

## Organização recomendada
- Mantenha responsabilidades separadas: `web/` para interface e integração do navegador; `engine/` para lógica determinística; `wasm/` para fontes e bindings compilados; `assets/` para recursos autorizados; `tests/` para testes; `docs/` para decisões e especificações.
- Adapte esses nomes à estrutura existente; não mova arquivos apenas para cumprir este exemplo.
- Defina fronteiras explícitas entre renderização, simulação, entrada, áudio, carregamento de recursos e persistência.
- Prefira módulos pequenos e coesos, APIs estreitas e dependências direcionais. Evite estado global, ciclos de dependência e abstrações sem uso concreto.
- Mantenha formatos de dados versionados e documente apenas contratos necessários para interoperabilidade.

## Qualidade de código
- Escreva código claro, idiomático e consistente com a linguagem e o formatter já adotados no repositório.
- Use nomes que expressem intenção; funções curtas com uma responsabilidade; tipos explícitos nas fronteiras; tratamento de erros próximo à origem.
- Valide entrada externa e limites de buffers, índices, tamanhos e conversões numéricas.
- Evite duplicação, código morto, comentários que apenas repetem o código, dependências desnecessárias e configurações mágicas sem nome.
- Preserve APIs e comportamento existentes salvo quando a tarefa exigir mudança. Faça alterações pequenas e localizadas.
- Nunca faça refatoração ampla, reformat geral ou alteração de arquivos gerados sem necessidade direta.

## WebAssembly e navegador
- Trate WebAssembly como módulo computacional; mantenha DOM, acessibilidade, navegação e integração de dispositivos na camada web apropriada.
- Prefira ABI simples, estável, versionada e de baixo custo; minimize chamadas JS↔Wasm e cópias de memória.
- Documente propriedade, duração e limites de buffers compartilhados. Nunca retenha ponteiros após o tempo de vida acordado.
- Não assuma disponibilidade de `SharedArrayBuffer`, threads, SIMD, WebGPU, gamepad ou extensões. Detecte capacidades e ofereça fallback quando viável.
- Respeite políticas de segurança do navegador, CSP, CORS, isolamento de origem e carregamento seguro; não use `eval` ou execução dinâmica de código.
- Evite bloquear a thread principal. Use workers somente quando a arquitetura e compatibilidade do projeto justificarem.
- Projete carregamento progressivo, cancelamento, falhas recuperáveis e mensagens compreensíveis ao usuário.
- Não inclua dados ou recursos de jogo sem origem e licença verificadas.

## Desempenho e memória
- Meça antes de otimizar; priorize gargalos observados e metas de frame time, latência e memória documentadas.
- Evite alocações por frame, cópias repetidas, parsing no caminho crítico, conversões de formato recorrentes e trabalho síncrono na inicialização.
- Reutilize buffers e recursos com ownership claro; limite caches e forneça descarte explícito de recursos GPU/áudio.
- Use precisão numérica e estruturas de dados adequadas ao domínio; não sacrifique correção por micro-otimizações especulativas.
- Mantenha builds de desenvolvimento depuráveis e builds de produção otimizados; não remova símbolos ou diagnósticos sem configuração apropriada.
- Registre resultados de benchmark com máquina, navegador, configuração e workload para permitir comparação reproduzível.

## Segurança e dados
- Não execute binários, scripts, instaladores ou conteúdo embutido em arquivos compactados desconhecidos.
- Não inclua segredos, tokens, chaves privadas, credenciais ou dados pessoais no código, logs, testes, commits ou exemplos.
- Trate arquivos do usuário e recursos remotos como entrada não confiável; limite tamanho, formato e tempo de processamento.
- Prefira dependências mantidas e necessárias; fixe versões via mecanismo já adotado e evite baixar ou executar dependências sem revisão.
- Persistência no navegador deve ser mínima, versionada e resiliente a quota, corrupção e limpeza pelo usuário.

## Testes e validação
- Ao alterar comportamento, execute o menor conjunto de verificações já disponível e relevante: formatter/linter, compilação e testes direcionados.
- Não alegue que uma verificação passou se ela não foi executada. Relate comandos, resultados e limitações de forma sucinta.
- Teste contratos entre JavaScript e Wasm, carregamento e falhas, limites de memória e pelo menos um navegador-alvo quando a infraestrutura existente permitir.
- Use testes determinísticos para lógica de simulação; se houver aleatoriedade, permita seed controlável.
- Não adicione infraestrutura de testes ou dependências grandes para uma mudança trivial sem necessidade demonstrável.

## Alterações e entrega
- Antes de editar, identifique os arquivos diretamente relacionados; depois revise o diff e remova alterações incidentais.
- Não sobrescreva mudanças do usuário nem modifique arquivos alheios à tarefa.
- Não gere ou versione artefatos compilados, caches, builds ou grandes arquivos binários salvo se o projeto exigir explicitamente.
- Não adicione dumps de jogo, firmware, arquivos `.rap`/`.ird`, chaves ou artefatos da cópia do usuário ao Git ou ao site publicado.
- Ao concluir, resuma arquivos alterados, decisões importantes e verificações executadas. Seja breve e específico.
- Quando faltar requisito essencial ou houver risco de alterar dados existentes, preserve o estado e peça esclarecimento; para escolhas reversíveis, adote o padrão mais simples e documente-o.

## Eficiência para agentes
- Leia primeiro este arquivo e instruções de diretório mais próximas; consulte arquivos adicionais apenas quando necessários à tarefa.
- Pesquise com padrões específicos e limite resultados; não despeje árvores extensas nem conteúdo de arquivos binários no contexto.
- Não releia arquivos já compreendidos sem mudança relevante. Use resumos curtos de descobertas e decisões.
- Faça uma alteração coesa por vez e valide apenas o escopo afetado, ampliando a checagem quando o risco ou impacto exigir.
- Evite produzir documentação duplicada, planos longos, comentários óbvios ou relatórios que repitam diffs.
- Não crie agentes, processos ou ferramentas auxiliares para tarefas simples. Divida trabalho apenas quando houver subtarefas independentes e benefício concreto.
