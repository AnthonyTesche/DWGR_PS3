# RPCS3-WASM — Port WebAssembly/WebGPU para *Drakengard 3*

Port experimental do [**RPCS3**](https://github.com/RPCS3/rpcs3) (emulador open-source de PlayStation 3) compilado para **WebAssembly** com renderização via **WebGPU**, focado em fazer ***Drakengard 3*** (`BLUS31197`, Unreal Engine 3) iniciar, renderizar e rodar diretamente no navegador.

> **Aviso legal:** este repositório contém apenas código-fonte do emulador e da interface web. Nenhuma imagem de jogo (ISO), arquivo de jogo, firmware (`PS3UPDAT.PUP`), chave ou dado protegido é incluído ou redistribuído. Você precisa fornecer sua própria cópia autorizada do jogo e o firmware oficial do PS3 localmente.

---

## Status atual

Estado observado no navegador (build `Rpcs32048.wasm` + WebGPU):

### O que já funciona
- **Boot completo até a cena de título:** instala `PS3UPDAT.PUP`, carrega o `EBOOT.BIN` e módulos PRX, inicializa a Unreal Engine 3 (`PS3TOC.TXT`, `COALESCED_INT.BIN`, `STARTUP.XXX`, `TITLE.XXX`, `HUD_COMMON_SF.XXX`, `CHARTEXTURES.TFC`) sem crashes ou erros de validação WebGPU.
- **PPU / SPU / SPURS em WebAssembly:** execução multi-thread via `pthread` + `SharedArrayBuffer`, suporte a `libsre.sprx` em modo LLE para descompressão `Spurs2 Zlib` de assets da UE3, `futex` nativo do Emscripten e reserva de memória ajustada para o `FPS3HostMemoryAllocator` (256 MiB).
- **Renderização 3D real no `<canvas>` via WebGPU:** interpretador CPU de Vertex Programs RSX (`RSXVertexExec.h`) + interpretador WGSL de Fragment Programs (`GSH_WebGPUJs.cpp`), suporte a 8 unidades de textura, decodificação de texturas PS3 (incluindo DXT1/3/5 e Morton) e Render-to-Texture (RTT). Já renderiza a **silhueta 3D completa da Zero** (malha esquelética com capa, espada e flor) na tela de carregamento.
- **Streaming de ISO e persistência local:** leitura sob demanda via HTTP `Range` (`server.py` + `DiscImageDevice.ts`), índice ISO em `O(1)`, cache LRU e persistência de `/dev_hdd0` em `IDBFS` (IndexedDB) para evitar reextrações longas a cada boot.

### O que ainda falta
- **Correção visual completa da cena de título:** ajustar o fallback de texturas Y/U/V do fundo/vídeo (atualmente renderiza fundo magenta na tela de carregamento) e os estados de shader/blend na transição para `TITLE.XXX` / `CHARTEXTURES.TFC`.
- **Desempenho:** atualmente roda em modo interpretador (sem LLVM JIT) a ~0.8–1.0 FPS; otimizações como `-msimd128` e redução de overhead no pipeline ficam para a etapa seguinte à tela de título completa.
- **Áudio:** substituir o backend nulo por saída via WebAudio.
- **Controles:** validar mapeamento de teclado e Gamepad API após estabilizar o vídeo e o menu.

---

## Arquitetura

```text
rpcs3-wasm/
├── rpcs3/
│   ├── Emu/Cell/          # Núcleo PPU, SPU, LV2 e módulos (LLE libsre, futex, memória)
│   ├── Emu/RSX/           # Thread RSX e registradores/métodos GCM
│   └── ui_js/
│       ├── Main.cpp           # Loop principal Emscripten, inicialização WebGPU e telemetria
│       ├── WebGPUGSRender.*   # Captura de draws/clears/texturas/FP do RSX (thread RSX)
│       ├── RSXVertexExec.h    # Interpretador CPU de Vertex Programs NV40/RSX
│       ├── WebGPUCmdStream.h  # Fila de comandos entre thread RSX e thread principal
│       └── GSH_WebGPUJs.*     # Executor WebGPU + interpretador WGSL de Fragment Programs
├── js/rpcs3_browser/
│   ├── src/App.tsx            # Interface React, canvas WebGPU e gerenciamento do boot
│   ├── src/Rpcs3Module.ts     # Carregamento do módulo WASM, IDBFS e dispositivo WebGPU
│   ├── src/DiscImageDevice.ts # Streaming HTTP Range + cache LRU de blocos da ISO
│   └── server.py              # Servidor HTTP local (Range + endpoint restrito de firmware)
└── build_wasm.sh              # Script de compilação CMake/Ninja/Emscripten por variante
```

---

## Pré-requisitos

| Ferramenta | Finalidade |
| --- | --- |
| [Emscripten SDK (`emsdk`)](https://emscripten.org/docs/getting_started/downloads.html) | Compila o núcleo C++ para WebAssembly com pthreads |
| CMake + Ninja | Sistema de build do alvo `wasm-core` e `ui_js` |
| Python 3 | Script de build e servidor HTTP `Range` local (`server.py`) |
| Node.js (18+ recomendado) | Front-end React (`js/rpcs3_browser`) |
| Navegador com **WebGPU** e **`SharedArrayBuffer`** | Execução do emulador (ex.: Chrome/Chromium/Edge recentes) |

---

## Como compilar e executar

### 1. Compilar o núcleo WebAssembly

Os artefatos `.wasm` e `.js` gerados **não são versionados no Git**. Compile a variante desejada antes de iniciar o front-end:

```bash
# Ative o ambiente do Emscripten SDK
source /caminho/para/emsdk/emsdk_env.sh

# Compile a variante de 2048 MB (recomendada para Drakengard 3)
./build_wasm.sh 2048
```

Variantes suportadas por `./build_wasm.sh`:

| Variante | Memória | Observações |
| --- | --- | --- |
| `512` | 0.5 GB | Otimizada para tamanho (`-Oz`), para dispositivos com pouca RAM |
| `1024` | 1.0 GB | Padrão mínimo para testes leves |
| `2048` | 2.0 GB | **Recomendada para *Drakengard 3*** (folga para RAM/VRAM + cache + Emscripten) |
| `Dyna` | Dinâmica | Memória expansível sob demanda |

O script copia automaticamente `Rpcs3<variante>.js` e `Rpcs3<variante>.wasm` para `js/rpcs3_browser/src/` e `js/rpcs3_browser/public/`.

### 2. Iniciar o servidor local de ISO e firmware

Sirva a sua cópia local da ISO e o `PS3UPDAT.PUP` (mantidos fora do repositório) na porta `8008`:

```bash
python3 js/rpcs3_browser/server.py 8008 \
  --directory /caminho/para/pasta-da-iso \
  --firmware /caminho/para/PS3UPDAT.PUP
```

O `server.py` aceita conexões apenas em loopback (`127.0.0.1`), libera CORS somente para as portas locais `3030` e `3032`, e expõe `/_firmware/PS3UPDAT.PUP` (e opcionalmente `--dev-flash` com uma allowlist restrita de 10 módulos).

### 3. Iniciar o front-end React

```bash
cd js/rpcs3_browser
npm install
npm start
```

Abra no navegador:

```text
http://localhost:3030/?ram=2048&webgpu=true&loadFixedRom=true&game=drakengard3
```

- O valor de `ram` precisa corresponder à variante compilada no passo 1.
- O servidor de desenvolvimento configura automaticamente os headers `Cross-Origin-Opener-Policy: same-origin` e `Cross-Origin-Embedder-Policy: require-corp` (`config-overrides.js`), obrigatórios para `SharedArrayBuffer` e pthreads em WebAssembly.

### Build de produção do front-end

```bash
cd js/rpcs3_browser
npm run build
```

Qualquer servidor usado para hospedar o build de produção também **precisa** enviar os headers `COOP` e `COEP` acima.

---

## Build nativo (desktop)

Para instruções de compilação desktop do RPCS3 upstream, consulte [BUILDING.md](BUILDING.md).

---

## Licença e créditos

A maior parte deste projeto é licenciada sob a **GNU General Public License v2.0 (`GPL-2.0-only`)** — consulte [LICENSE](LICENSE) para detalhes.

Todo o crédito pela base de emulação do PlayStation 3 pertence à equipe e contribuidores do [**RPCS3**](https://rpcs3.net/) ([GitHub](https://github.com/RPCS3/rpcs3)).
