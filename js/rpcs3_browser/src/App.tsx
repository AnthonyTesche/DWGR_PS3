import './App.css';
import { ChangeEvent, useState, useEffect, useRef } from 'react';
import { Rpcs3Module } from './Rpcs3Module';
import { useAppDispatch, useAppSelector, bootFile, bootRemoteDisc, installFirmware, init } from "./Actions";
import { getRunnableGame } from './Games';

// Fixed-ROM fileserver — matches Play!'s `loadFixedRomAndState=true` flow
// but on port 8008 (Play! uses :3000 for its CI server). Run a local static
// server in the directory that holds your test ISOs, e.g.:
//   cd ~/roms && python3 -m http.server 8008
// then open the React app with ?loadFixedRom=true.
const FIXED_ROM_BASE = 'http://localhost:8008';

function Stats({ lastInput, gamepad }: { lastInput: string; gamepad: string }) {
  const perfEnabled = new URLSearchParams(window.location.search).get('perf') === 'true';
  const [metrics, setMetrics] = useState({ flips: 0, content: 0, raf: 0, audioState: 'locked', audioFrames: 0, muted: false, buffered: 0, perf: '' });
  const rafFrames = useRef(0);
  const [muted, setMuted] = useState(new URLSearchParams(window.location.search).get('mute') === 'true');
  const mutedRef = useRef(muted);
  mutedRef.current = muted;
  useEffect(() => {
    let rafId = 0;
    let previousRaf = 0;
    let previousFlip = Rpcs3Module?.getFlipCount?.() ?? 0;
    let previousContent = Rpcs3Module?.getContentFrames?.() ?? 0;
    let previousPerf = (Rpcs3Module as any)?.getPerfStats?.() ?? '';
    const countRaf = () => { rafFrames.current++; rafId = requestAnimationFrame(countRaf); };
    rafId = requestAnimationFrame(countRaf);
    const timer = window.setInterval(() => {
      if (perfEnabled) (Rpcs3Module as any)?.setPerfTelemetryEnabled?.(true);
      const flip = Rpcs3Module?.getFlipCount?.() ?? 0;
      const content = Rpcs3Module?.getContentFrames?.() ?? 0;
      const perfRaw = perfEnabled ? ((Rpcs3Module as any)?.getPerfStats?.() ?? '') : '';
      const perfValues = perfRaw.split(',').map((value: string) => Number(value) || 0);
      const oldPerfValues = previousPerf.split(',').map((value: string) => Number(value) || 0);
      const perfDelta = perfValues.map((value: number, index: number) => Math.max(0, value - (oldPerfValues[index] || 0)));
      const rsxMsPerCall = perfDelta[5] ? perfDelta[4] / perfDelta[5] / 1e6 : 0;
      const prepMsPerCall = perfDelta[7] ? perfDelta[6] / perfDelta[7] / 1e6 : 0;
      const perf = perfEnabled ? `PPU ${perfDelta[0] ? Math.round(100 * perfDelta[1] / perfDelta[0]) : 0}% · SPU ${perfDelta[2] ? Math.round(100 * perfDelta[3] / perfDelta[2]) : 0}% · RSX CPU ${rsxMsPerCall.toFixed(2)} ms/call (prepare ${prepMsPerCall.toFixed(2)} ms/call) · WebGPU CPU ${(perfDelta[9] ? perfDelta[8] / perfDelta[9] / 1e6 : 0).toFixed(2)} ms/call` : '';
      const flipDelta = Math.max(0, flip - previousFlip);
      const audio = (window as any).__rpcs3Audio?.getStats?.() ?? {};
      const next = {
        flips: flipDelta,
        content: Math.max(0, content - previousContent),
        raf: rafFrames.current - previousRaf,
        audioState: audio.state || 'locked',
        audioFrames: audio.producedFrames || 0,
        muted: Boolean(audio.muted ?? mutedRef.current),
        buffered: audio.bufferedFrames || 0,
        perf,
      };
      previousFlip = flip;
      previousContent = content;
      previousPerf = perfRaw;
      previousRaf = rafFrames.current;
      setMetrics(next);
      const canvas = document.getElementById('outputCanvas');
      if (canvas) {
        Object.assign(canvas.dataset, {
          browserRafFps: String(next.raf), flipFps: String(next.flips), contentFps: String(next.content),
          audioState: next.audioState, audioFrames: String(next.audioFrames), audioMuted: String(next.muted),
          gamepad: gamepad === 'nenhum' ? 'disconnected' : 'connected', lastInput,
          perfEnabled: String(perfEnabled), perf,
        });
      }
    }, 1000);
    return () => {
      cancelAnimationFrame(rafId);
      clearInterval(timer);
    };
  }, [gamepad, lastInput, perfEnabled]);
  const toggleMute = () => {
    void (window as any).__rpcs3Audio?.start?.();
    const next = !muted;
    setMuted(next);
    (window as any).__rpcs3Audio?.setMuted?.(next);
  };
  return (
    <div className="telemetry" aria-label="Telemetria do emulador">
      <div className="telemetry__fps" aria-live="polite">
        <span><b>{metrics.flips}</b> flip/s</span><span><b>{metrics.content}</b> conteúdo/s</span><span><b>{metrics.raf}</b> RAF/s</span>
      </div>
      <div className="telemetry__status">
        <span>Áudio {metrics.audioState}{metrics.muted ? ' · mudo' : ''} · {metrics.audioFrames.toLocaleString()} frames · buffer {metrics.buffered}</span>
        <button type="button" onClick={toggleMute} onPointerDown={() => { void (window as any).__rpcs3Audio?.start?.(); }}>{muted ? 'Ativar som' : 'Silenciar'}</button>
      </div>
      <div className="telemetry__input">Gamepad: {gamepad} · Último input: {lastInput || '—'}</div>
      {perfEnabled && <div className="telemetry__input">{metrics.perf || 'Coletando perfil de desempenho…'}</div>}
    </div>
  );
}

const BOOT_STAGES = [
  { codes: [0, 1, 2, 3, 4, 10, 11], title: 'Preparando o emulador', detail: 'Iniciando o runtime e preparando o boot do PS3' },
  { codes: [12, 20, 22, 23, 24, 25, 26, 39, 390, 391, 392, 393, 394, 395, 396], title: 'Abrindo a imagem do jogo', detail: 'Lendo a estrutura da imagem e os dados do disco' },
  { codes: [31, 32, 21, 34, 35, 36, 37, 38, 229, 2294, 230, 231, 232, 2321, 2322, 2323, 2324, 2325, 2326, 2327, 2328, 233, 2331, 2332, 2333, 2334, 2335, 2336, 234, 2341, 2342, 2343, 2344, 235, 236, 2381, 2382, 23821, 23822, 23823, 2383, 2384, 2385], title: 'Localizando os arquivos do jogo', detail: 'Preparando caminhos, configuração e executável' },
  { codes: [237, 2371, 2372, 2373, 2374, 238], title: 'Montando o disco', detail: 'Reconhecendo o sistema de arquivos e montando o conteúdo' },
  { codes: [239, 2391, 2392, 2393, 2394, 2395, 2396, 2397, 23971, 239711, 239712, 239713, 239714, 239715, 239716, 239717, 239718, 239719, 239720, 239721, 239722, 239723, 239724, 23972, 23973, 23974, 23975, 23976, 23977, 23978, 23979, 23981, 23982, 23983, 23984, 23985, 23986, 23987, 23988, 23989, 23990, 23991, 23992, 23993, 23994, 239800, 239801, 239802, 239803, 239804, 239805, 239806, 239807, 239808, 239809, 239815, 23995, 23996, 23997, 23998, 239991, 239992, 239993, 239994, 239995, 239996, 239997, 239998, 239999, 239910, 239911, 239912, 239913, 239914, 239915, 239916, 239917, 239918, 239919, 239920, 239921, 239922, 239923, 239924, 239925, 239926, 239927, 239928, 239929, 239940, 239941, 239942, 239943, 239944, 239945, 239946, 239948, 239949, 2399420, 2399421, 2399422, 2399423, 2399424, 2399425, 2399426, 2399427, 2399428, 2399429, 2399430], title: 'Carregando o executável', detail: 'Preparando o sistema PS3 e carregando os módulos do jogo' },
  { codes: [5, 6, 7, 80, 81, 82, 83, 84, 85, 86, 87], title: 'Iniciando o jogo', detail: 'Aguardando o primeiro quadro renderizado' },
];

const BOOT_PROGRESS_DETAILS: Record<number, string> = {
  7: 'BootGame terminou; iniciando a execução do processo PS3',
  80: 'Emulador entrou no estado de execução',
  81: 'Thread RSX solicitou início da thread PPU principal',
  82: 'Nenhuma thread PPU principal pronta; ajustando o relógio do jogo',
  83: 'Ajuste do relógio concluído; finalizando solicitação de execução',
  84: 'Thread PPU principal sinalizada pelo RSX',
  85: 'Thread PPU principal executando código do jogo',
  86: 'Liberando scheduler LV2 para acordar threads PS3',
  87: 'Scheduler ativo; inicializando a cena',
  390: 'Verificando o arquivo de imagem',
  391: 'Validando o tamanho do ISO',
  392: 'Arquivo ISO reconhecido',
  393: 'Criando o leitor de disco',
  394: 'Leitor pronto; validando o sistema de arquivos',
  395: 'Lendo o primeiro setor ISO9660',
  396: 'Setor lido; continuando a montagem',
  229: 'Procurando EBOOT.BIN no disco',
  2294: 'Executável do jogo selecionado',
  230: 'Verificação do executável concluída',
  231: 'Lendo PARAM.SFO do jogo',
  232: 'Metadados do jogo carregados',
  2321: 'Aplicando configuração para este jogo',
  2322: 'Configuração aplicada',
  2323: 'Consultando configuração do jogo',
  2324: 'Configuração selecionada',
  2325: 'Procurando perfil personalizado',
  2326: 'Abrindo arquivo de perfil',
  2327: 'Perfil personalizado verificado',
  2328: 'Ajustes preparados',
  233: 'Preparando o boot do executável',
  2331: 'Lendo o título localizado do jogo',
  2332: 'Título localizado; preparando subsistemas',
  2333: 'Inicializando o sistema de patches',
  2334: 'Carregando patches globais',
  2335: 'Carregando patches específicos do jogo',
  2336: 'Patches preparados',
  234: 'Verificando patches do jogo',
  2342: 'Preparando a montagem direta do ISO',
  2343: 'Validando o modo de inicialização',
  2344: 'Conferindo os caminhos do sistema',
  235: 'Localizando o disco do jogo',
  236: 'Disco do jogo localizado',
  2371: 'Validando o diretório virtual do disco',
  2372: 'ISO pronto para montar em /dev_bdvd',
  2373: 'Disco virtual pronto para leitura',
  2374: 'Preparando metadados do disco',
  2381: 'Verificando tipo de imagem do jogo',
  2382: 'Checando compatibilidade do firmware',
  23821: 'Lendo versão mínima exigida pelo jogo',
  23822: 'Comparando versão do firmware instalado',
  23823: 'Compatibilidade do firmware conferida',
  2383: 'Preparando caminho do executável',
  2384: 'Abrindo arquivo principal do jogo',
  2385: 'Lendo cabeçalho do executável',
  237: 'Montando diretórios do disco',
  238: 'Arquivos do disco acessíveis',
  239: 'Abrindo EBOOT.BIN',
  2391: 'Arquivo EBOOT.BIN acessível',
  2392: 'Lendo cabeçalho do executável',
  2393: 'Cabeçalho do executável lido',
  2394: 'SELF descriptografado',
  2395: 'Preparando análise PPU',
  2396: 'Estrutura ELF analisada',
  2397: 'Executável pronto para iniciar',
  23971: 'Inicializando memória virtual do PS3',
  23972: 'Memória virtual pronta',
  239711: 'Preparando memória virtual',
  239712: 'Validando regiões da memória',
  239713: 'Limpando tabelas de memória',
  239714: 'Criando regiões de memória do PS3',
  239715: 'Reservando memória do sistema',
  239716: 'Preparando memória compartilhada',
  239717: 'Preparando travas de memória',
  239718: 'Finalizando tabelas da VM',
  239719: 'Mapeando hooks do sistema',
  239720: 'Hooks do sistema mapeados',
  239721: 'Alocando memória principal',
  239722: 'Memória principal pronta',
  239723: 'Alocando memória de vídeo',
  239724: 'Região de stack pronta',
  23973: 'Preparando módulos do sistema PS3',
  23974: 'Restaurando estado da emulação',
  23975: 'Preparando callback de inicialização',
  23976: 'Sistema pronto para carregar o PPU',
  23977: 'Preparando módulo principal do jogo',
  23978: 'Carregando imagem do jogo na memória',
  23979: 'Imagem PPU carregada',
  23981: 'Validando o carregador PPU',
  23982: 'Preparando instruções do processador',
  23983: 'Instruções do processador prontas',
  23984: 'Preparando módulo principal',
  23985: 'Carregando vínculos de bibliotecas',
  23986: 'Analisando segmentos PPU',
  23987: 'Lendo próximo segmento do jogo',
  23988: 'Reservando memória para o segmento',
  23989: 'Região de memória reservada',
  23990: 'Alocando segmento na VM',
  23991: 'Registrando segmento PPU',
  23992: 'Preparando cópia dos dados do segmento',
  23993: 'Copiando segmento para a memória do PS3',
  23994: 'Segmento carregado na memória',
  239800: 'Validando segmentos do ELF',
  239801: 'Validando primeiro segmento PPU',
  239802: 'Validando segmento PPU 2',
  239803: 'Validando segmento PPU 3',
  239804: 'Validando segmento PPU 4',
  239805: 'Validando segmento PPU 5',
  239806: 'Validando segmento PPU 6',
  239807: 'Validando segmento PPU 7',
  239808: 'Validando segmento PPU 8',
  239809: 'Segmentos ELF validados',
  239815: 'Objeto ELF confirmado',
  23995: 'Segmentos PPU processados',
  23996: 'Lendo tabela de seções ELF',
  23997: 'Seção ELF lida',
  23998: 'Seções ELF carregadas',
  239991: 'Finalizando hash do executável',
  239992: 'Hash PPU calculado',
  239993: 'Verificando patches do executável',
  239994: 'Patches do executável verificados',
  239995: 'Inicializando módulos HLE',
  239996: 'Módulos HLE inicializados',
  239997: 'Verificando conteúdo SPU embutido',
  239998: 'Registro PPU pronto',
  239999: 'Metadados do processo carregados',
  239910: 'Lendo programas ELF adicionais',
  239911: 'Lendo segmento adicional 1',
  239912: 'Lendo segmento adicional 2',
  239913: 'Lendo segmento adicional 3',
  239914: 'Lendo segmento adicional 4',
  239915: 'Lendo segmento adicional 5',
  239916: 'Lendo segmento adicional 6',
  239917: 'Lendo segmento adicional 7',
  239918: 'Lendo segmento adicional 8',
  239919: 'Lendo segmento adicional 9',
  239920: 'Segmentos adicionais processados',
  239921: 'Segmento adicional 1 processado',
  239922: 'Segmento adicional 2 processado',
  239923: 'Segmento adicional 3 processado',
  239924: 'Segmento adicional 4 processado',
  239925: 'Segmento adicional 5 processado',
  239926: 'Segmento adicional 6 processado',
  239927: 'Segmento adicional 7 processado',
  239928: 'Segmento adicional 8 processado',
  239929: 'Segmento adicional 9 processado',
  239940: 'Preparando memória do processo',
  239941: 'Conferindo bibliotecas do firmware',
  239942: 'Preparando objetos do processo',
  239943: 'Objetos do processo prontos',
  239944: 'Carregando bibliotecas do PS3',
  239945: 'Lendo biblioteca do firmware',
  239946: 'Biblioteca do firmware analisada',
  239948: 'Bibliotecas do processo verificadas',
  239949: 'Preparando thread principal do jogo',
  2399420: 'Inicializando o processo RPCS3',
  2399421: 'Módulo principal criado',
  2399422: 'Configurando cache PPU',
  2399423: 'Cache PPU configurado',
  2399424: 'Inicializando objetos de sistema',
  2399425: 'Objetos HLE inicializados',
  2399426: 'Preparando renderizador gráfico',
  2399427: 'Renderizador preparado',
  2399428: 'Teclado e mouse preparados',
  2399429: 'Controle preparado',
  2399430: 'Inicialização do processo concluída',
};

const stageForProgress = (progress: number) => {
  const index = BOOT_STAGES.findIndex(stage => stage.codes.includes(progress));
  return index < 0 ? 0 : index;
};

// The native boot milestones and canvas activity replace the old time-based
// percentage: every label now describes a real RPCS3 transition.
function LoadingGauge() {
  const bootState = useAppSelector((s) => s.rpcs3.value);
  const [nativeProgress, setNativeProgress] = useState(0);
  const [nativeDetail, setNativeDetail] = useState('');
  const [activityDetail, setActivityDetail] = useState('');
  const [runtimeError, setRuntimeError] = useState('');
  const [elapsed, setElapsed] = useState(0);
  const [lastProgressAt, setLastProgressAt] = useState<number>(Date.now());
  const activityRef = useRef({ progress: 0, readProgress: '', files: '', tty: '', samples: '', contentFrames: 0 });
  const [renderDetail, setRenderDetail] = useState('');
  const [done, setDone] = useState(false);
  const [unmount, setUnmount] = useState(false);
  const startRef = useRef<number>(Date.now());
  const bootError = bootState.startsWith('loading failed:') ? bootState.slice('loading failed:'.length).trim() : '';
  const error = bootError || runtimeError;

  useEffect(() => {
    const poll = () => {
      const fatalRuntimeError = (window as any).__rpcs3RuntimeError || '';
      if (fatalRuntimeError) setRuntimeError(String(fatalRuntimeError));
      try {
        if (Rpcs3Module && typeof Rpcs3Module.getBootProgress === 'function') {
          const next = Rpcs3Module.getBootProgress();
          setNativeProgress(next);
          const detail = Rpcs3Module.getBootDetail?.() || '';
          const ppuCia = Rpcs3Module.getBootMainPpuCia?.() || 0;
          const ppuState = Rpcs3Module.getBootMainPpuState?.() || '';
          const ppuThreads = Rpcs3Module.getBootPpuThreads?.() || '';
          const discStatus = Rpcs3Module.discImageDevice?.getStatus?.() || '';
          const ppuLr = ppuState.match(/\bLR=0x([0-9a-f]+)/i)?.[1] || '';
          const instruction = ppuState.match(/\bopcode=0x([0-9a-f]+).*?\br3=0x([0-9a-f]+).*?\br4=0x([0-9a-f]+) r5=0x([0-9a-f]+) r11=0x([0-9a-f]+) r31=0x([0-9a-f]+) mem=([0-9a-f/]+)/i);
          const join = ppuState.match(/\bjoin=([0-9a-f]+)>([0-9a-f]+) targetPc=([0-9a-f]+) state=([0-9a-f]+) entry=([0-9a-f]+) joiner=([0-9a-f]+)/i);
          const mainThread = ppuThreads.match(/\bPPU#0 st=([0-9a-f]+) a=(\d+) pc=([0-9a-f]+) lr=([0-9a-f]+) r11=(\d+) q=(\d+) n=(\d+) fn=([^ ]+)/i);
          const joinTargetIndex = join ? parseInt(join[2], 16) - 0x01000000 : -1;
          const targetThread = joinTargetIndex >= 0
            ? ppuThreads.match(new RegExp(`\\bPPU#${joinTargetIndex} st=([0-9a-f]+) a=(\\d+) pc=([0-9a-f]+) lr=([0-9a-f]+) r11=(\\d+) q=(\\d+) n=(\\d+) fn=([^ ]+)\\(([^)]*)\\)`, 'i'))
            : null;
          const spursMatch = ppuThreads.match(/\bspurs@([0-9a-f]+).*?\brun=([0-9a-f]+) ready=([0-9a-f]+):(\d+) sig=([0-9a-f]+)\/([0-9a-f]+)/i);
          const workload0 = ppuThreads.match(/\bw0:s(\d+)\/m([0-9a-f]+)\/r(\d+)\/p([0-9a-f]+)\/q(\d+)/i);
          const fsMatch = ppuThreads.match(/\bfs\(#(\d+) err=([0-9a-f]+) ([^)]+)\)/i);
          const ttyMatch = ppuThreads.match(/\btty\(#(\d+) ([^)]+)\)/i);
          const progressDetail = ppuCia || next >= 84
            ? `PPU principal ativa · PC 0x${ppuState.match(/\bCIA=0x([0-9a-f]+)/i)?.[1] || Number(ppuCia).toString(16)}${ppuLr ? ` · LR 0x${ppuLr}` : ''}${instruction ? ` · op=0x${instruction[1]} r3/r4/r5/r11/r31=${instruction[2]}/${instruction[3]}/${instruction[4]}/${instruction[5]}/${instruction[6]} mem=${instruction[7]}` : ''}${join ? ` · join ${join[1]}>${join[2]} targetPC=0x${join[3]} state=0x${join[4]} entry=0x${join[5]} joiner=0x${join[6]}` : ''}`
            : detail;
          const threadDetail = mainThread
            ? `PPU#0 st=${mainThread[1]} pc=0x${mainThread[3]} lr=0x${mainThread[4]} fn=${mainThread[8]}`
            : '';
          const targetThreadDetail = targetThread
            ? `join alvo PPU#${joinTargetIndex} st=${targetThread[1]} pc=0x${targetThread[3]} lr=0x${targetThread[4]} fn=${targetThread[8]}/${targetThread[9]}`
            : '';
          const spursDetail = spursMatch
            ? `SPURS run=${spursMatch[2]} ready=${spursMatch[3]}:${spursMatch[4]} sig=${spursMatch[5]}/${spursMatch[6]}${workload0 ? ` w0:s${workload0[1]}/m${workload0[2]}/r${workload0[3]}/p${workload0[4]}/q${workload0[5]}` : ''}`
            : '';
          const fsDetail = fsMatch ? `FS#${fsMatch[1]} err=${fsMatch[2]} ${fsMatch[3]}` : '';
          const ttyDetail = ttyMatch ? `TTY#${ttyMatch[1]} ${ttyMatch[2].slice(0, 100)}` : '';
          const runtimeDetail = [progressDetail, threadDetail, targetThreadDetail, spursDetail, fsDetail, ttyDetail].filter(Boolean).join(' · ');
          setNativeDetail(discStatus ? `${runtimeDetail} · disco ${discStatus}` : runtimeDetail);
          const readState = discStatus.match(/^(reading|read complete) #(\d+)/i);
          const readProgress = readState ? `${readState[1].toLowerCase()}#${readState[2]}` : '';
          const files = ppuThreads.match(/fs\(#(\d+)/)?.[1] || ppuState.match(/fs\(#(\d+)/)?.[1] || '';
          const ttyProgress = ttyMatch ? `${ttyMatch[1]}:${ttyMatch[2]}` : '';
          const samples = ppuState.match(/samples=(\d+)/)?.[1] || '';
          const contentFrames = Number(ppuThreads.match(/\bcf=(\d+)/)?.[1] || 0);
          const wgpMatch = ppuThreads.match(/WGP\[[^\]]+\]/);
          const presentGeo = wgpMatch?.[0].match(/\bg=(\d+)\/(\d+) vp=(\d+),(\d+),(\d+),(\d+) s=([0-9a-f]+)\((\d+)x(\d+)\) p0=\(([^)]+)\) p2=\(([^)]+)\)/i);
          const presentState = wgpMatch?.[0].match(/\bp=(\d+)\/(\d+)\/(\d+) c=(\d+) b=(\d+) a=(\d+) tm=([0-9a-f]+) sk=([0-9a-f]+)\(u(\d+) (\d+)x(\d+)@([0-9a-f]+) f([0-9a-f]+) raw=([0-9a-f/]+)\) t0=([0-9a-f/]+)/i);
          const wgpFields = wgpMatch?.[0].match(/pres=(\S+).*?\bdr=(\d+) cl=(\d+) v=(\d+).*?\btx=(\d+) rtt=(\d+).*?raw=([0-9a-f/]+).*?\bfp=([0-9a-f]+) fc=([0-9a-f]+) fn=(\d+) ft=([0-9a-f]+) fo=([0-9a-f]+) fq=([0-9a-f]+) blit=(\d+) gpu=(\d+) src=([0-9a-f]+)/i);
          const geometrySummary = presentGeo
            ? ` geo=v${presentGeo[1]}@${presentGeo[2]} vp=${presentGeo[3]},${presentGeo[4]},${presentGeo[5]},${presentGeo[6]} p0=${presentGeo[10]} p2=${presentGeo[11]}`
            : '';
          const drawStateSummary = presentState
            ? ` depth=${presentState[1]}/${presentState[2]}/${presentState[3]} cull=${presentState[4]} blend=${presentState[5]} alpha=${presentState[6]} texmask=${presentState[7]} skip=${presentState[8]}(u${presentState[9]} ${presentState[10]}x${presentState[11]}@${presentState[12]} f${presentState[13]} raw=${presentState[14]}) t0=${presentState[15]}`
            : '';
          setRenderDetail(wgpFields
            ? `RSX blit=${wgpFields[14]} surface=0x${wgpFields[16]} draws=${wgpFields[2]} clears=${wgpFields[3]} verts=${wgpFields[4]} texOk=${wgpFields[5]} regs=${wgpFields[7]} FP=${wgpFields[8]} samples=0x${wgpFields[11]} R0=0x${wgpFields[12]} ctrl=0x${wgpFields[9]} ins=${wgpFields[10]} ops=${wgpFields[13]}${geometrySummary}${drawStateSummary}`
            : wgpMatch?.[0].slice(0, 180) || '');
          const cvEl = document.getElementById('outputCanvas');
          if (cvEl) {
            if (wgpMatch) cvEl.setAttribute('data-wgp', wgpMatch[0]);
            const lv2Match = ppuThreads.match(/lv2\[[^\]]+\]/);
            if (lv2Match) cvEl.setAttribute('data-lv2', lv2Match[0]);
            cvEl.setAttribute('data-samples', samples);
          }
          const previous = activityRef.current;
          let activity = '';
          if (next !== previous.progress) activity = `Marco RPCS3 ${next}`;
          else if (readProgress && readProgress !== previous.readProgress) {
            activity = readState?.[1].toLowerCase() === 'reading'
              ? `Lendo bloco do disco (#${readState?.[2]})`
              : `Bloco do disco #${readState?.[2]} concluído`;
          }
          else if (files && files !== previous.files) activity = `Acessando arquivos do jogo (#${files})`;
          else if (contentFrames > previous.contentFrames) activity = `Renderizando quadro (${contentFrames} enviados)`;
          else if (ttyProgress && ttyProgress !== previous.tty) activity = `Log do jogo: ${ttyMatch?.[2].slice(0, 100)}`;
          else if (samples && samples !== previous.samples) activity = `PPU em execução (${samples} amostras)`;
          if (activity) {
            setLastProgressAt(Date.now());
            setActivityDetail(activity);
          }
          activityRef.current = { progress: next, readProgress, files, tty: ttyProgress, samples, contentFrames };
        }
      } catch { /* Runtime errors are surfaced through the boot action state. */ }
      setElapsed(Math.floor((Date.now() - startRef.current) / 1000));
    };
    poll();
    const id = window.setInterval(poll, 500);
    return () => window.clearInterval(id);
  }, []);

  // Require sustained guest draws before hiding the loader. Reading pixels back
  // from a WebGPU canvas is not consistently supported across browser backends.
  useEffect(() => {
    if (done) return;
    const id = setInterval(() => {
      if (activityRef.current.contentFrames >= 8) setDone(true);
    }, 100);
    return () => clearInterval(id);
  }, [done]);

  // Keep the overlay until the scene has settled, but show the error immediately
  // if RPCS3 rejected the boot instead of leaving a permanent spinner.
  useEffect(() => {
    if (done && !error) {
      const t = setTimeout(() => setUnmount(true), 650);
      return () => clearTimeout(t);
    }
  }, [done, error]);

  if (unmount && !error) return null;
  const activeStage = stageForProgress(nativeProgress);
  const timeLabel = `${Math.floor(elapsed / 60)}:${String(elapsed % 60).padStart(2, '0')}`;
  const stalledSeconds = Math.floor((Date.now() - lastProgressAt) / 1000);
  const phaseLabel = nativeProgress >= 84 && nativeDetail
    ? `${BOOT_PROGRESS_DETAILS[nativeProgress] || BOOT_PROGRESS_DETAILS[85]} · ${nativeDetail}`
    : BOOT_PROGRESS_DETAILS[nativeProgress]
    || BOOT_STAGES[activeStage]?.detail
    || nativeDetail
    || 'Aguardando o runtime';
  const progressLabel = nativeProgress > 0 ? `Etapa nativa ${nativeProgress}` : 'Inicializando o runtime';
  const activityLabel = nativeProgress < 0
    ? 'RPCS3 reportou uma falha'
    : stalledSeconds > 30
      ? `Sem atividade observável há ${Math.floor(stalledSeconds / 60)}m ${stalledSeconds % 60}s; última: ${activityDetail || 'aguardando o runtime'}`
      : activityDetail || 'RPCS3 está processando esta etapa';
  return (
    <>
      {/* Opaque full-screen backdrop hides the biome-cycling canvas behind the gauge until settled. */}
      <div className={`loading-backdrop${done ? ' loading-backdrop--done' : ''}`} aria-hidden="true" />
      <div
        className={`loading-gauge${done && !error ? ' loading-gauge--done' : ''}${error ? ' loading-gauge--error' : ''}`}
      role="status"
      aria-live="polite"
      aria-label={error ? 'Falha ao carregar o jogo' : 'Carregando jogo'}
    >
      <div className="loading-gauge__heading">
        <div className="loading-gauge__spinner" aria-hidden="true" />
        <div>
          <div className="loading-gauge__label">{error ? 'Não foi possível iniciar o jogo' : done ? 'Cena renderizada' : 'Carregando jogo'}</div>
          <div className="loading-gauge__elapsed">{error ? 'Verifique o log para mais detalhes' : `Tempo decorrido ${timeLabel}`}</div>
        </div>
      </div>
      {error ? <><div className="loading-gauge__error">{error}</div>{nativeDetail && <div className="loading-gauge__native" aria-live="polite">{nativeDetail}</div>}</> : <>
        <div className="loading-gauge__stages">
          {BOOT_STAGES.map((stage, index) => {
            const complete = done || index < activeStage;
            const active = !done && index === activeStage;
            return <div className={`loading-stage${complete ? ' loading-stage--complete' : ''}${active ? ' loading-stage--active' : ''}`} key={stage.title}>
              <span className="loading-stage__indicator" aria-hidden="true">{complete ? '✓' : active ? <span className="loading-stage__spinner" /> : '·'}</span>
              <span className="loading-stage__copy"><span className="loading-stage__title">{stage.title}</span>{active && <span className="loading-stage__detail">{BOOT_PROGRESS_DETAILS[nativeProgress] || stage.detail}</span>}</span>
            </div>;
          })}
        </div>
        <div className="loading-gauge__native" aria-live="polite">
          <span>{progressLabel}</span><span>{phaseLabel}</span>
        </div>
        <div className="loading-gauge__activity"><span className={`loading-gauge__activity-dot${stalledSeconds > 30 ? ' loading-gauge__activity-dot--stalled' : ''}`} />{activityLabel}</div>
        {renderDetail && <div className="loading-gauge__render" aria-live="polite">{renderDetail}</div>}
      </>}
      </div>
    </>
  );
}

// Shows the wasm's compile time (getBuildTag) in a corner. Its very presence means
// the browser loaded the freshly-built wasm — a stale/old wasm has no getBuildTag,
// so the tag stays hidden. Lets the user confirm they're not on a cached old build.
function BuildTag() {
  const [tag, setTag] = useState<string | null>(null);
  useEffect(() => {
    const id = setInterval(() => {
      const m = Rpcs3Module as { getBuildTag?: () => string } | undefined;
      if (m && typeof m.getBuildTag === 'function') {
        try { const t = m.getBuildTag(); if (t) { setTag(t); clearInterval(id); } } catch { /* not ready */ }
      }
    }, 500);
    return () => clearInterval(id);
  }, []);
  if (!tag) return null;
  return <div className="build-tag">wasm&nbsp;{tag}</div>;
}

function App() {
  const [lastInput, setLastInput] = useState('');
  const [gamepad, setGamepad] = useState('nenhum');
  const state = useAppSelector((s) => s.rpcs3);
  const dispatch = useAppDispatch();

  const urlParams = new URLSearchParams(window.location.search);
  const showFPS = urlParams.get('showFPS') !== 'false';
  const perfEnabled = urlParams.get('perf') === 'true';
  const autoInit = urlParams.get('autoInit') !== 'false';
  // ?loadFixedRom=true — fetch the active game's ROM from a local fileserver
  // and boot it without the user picking a file. Used for compare-mode and
  // automated screenshot/CI runs (matches Play!'s ?loadFixedRomAndState=true
  // pattern). The active game is chosen by ?game=<key>, falling back to the
  // default in Games.ts (TERRARIA). The ROM filename comes from the game's
  // `rom` field, so ?game=terraria fetches FIXED_ROM_BASE + '/terraria.iso'.
  const loadFixedRom = urlParams.get('loadFixedRom') === 'true';
  const fixedGameKey = urlParams.get('game');
  const diagEnabled = urlParams.get('diag') === 'true';
  const clocksParam = Number(urlParams.get('clocks') || '0');
  const vblankParam = Number(urlParams.get('vblank') || '0');

  const [bootHidden, setBootHidden] = useState(false);
  const [fixedRomTriggered, setFixedRomTriggered] = useState(false);
  const [diagRunning, setDiagRunning] = useState(false);

  const runLiveDiagnostics = async () => {
    const mod: any = Rpcs3Module;
    const canvas = document.getElementById('outputCanvas');
    if (!mod || !canvas || diagRunning) return;
    setDiagRunning(true);
    canvas.setAttribute('data-diag-done', 'false');
    canvas.setAttribute('data-diag', 'running');
    const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));
    try {
      mod.setJitEnabled?.(true, true);
      mod.setPerfTelemetryEnabled?.(true);
      await sleep(500);
      const f0 = mod.getFlipCount?.() ?? 0;
      const parseNums = (s: string) => s.split(',').map((v) => Number(v) || 0);
      const p0 = parseNums(mod.getPerfStats?.() ?? '');
      const j0 = parseNums(mod.getJitCounters?.() ?? '');
      const tStart = performance.now();
      const threads: Record<string, { total: number; run: number; states: Record<string, number>; pcs: Record<string, number>; scalls: Record<string, number> }> = {};
      const ppuPcs: Record<string, number> = {};
      const spuPcs: Record<string, number> = {};
      const waitScalls: Record<string, number> = {};
      const rsxStates: Record<string, number> = {};
      for (let i = 0; i < 200; ++i) {
        const snap: string = mod.sampleHotThreads?.() ?? '';
        const [ppuPart = '', spuPart = '', rsxPart = ''] = snap.split('|');
        if (rsxPart) rsxStates[rsxPart] = (rsxStates[rsxPart] || 0) + 1;
        for (const [kind, part, pcMap] of [['P', ppuPart, ppuPcs], ['S', spuPart, spuPcs]] as const) {
          for (const rec of part.split(';')) {
            if (!rec) continue;
            const [, id, runStr, st, pc, sc, r3, fn] = rec.split(':');
            const key = `${kind}:${id}`;
            const cur = threads[key] || (threads[key] = { total: 0, run: 0, states: {}, pcs: {}, scalls: {} });
            cur.total++;
            const tag = fn ? `${fn}@${pc}` : (sc && sc !== '0' ? `sc${sc}(${r3})@${pc}` : pc);
            if (runStr === '1') {
              cur.run++;
              cur.pcs[tag] = (cur.pcs[tag] || 0) + 1;
              pcMap[tag] = (pcMap[tag] || 0) + 1;
            } else {
              const stTag = `${st}:${tag}`;
              cur.states[stTag] = (cur.states[stTag] || 0) + 1;
              if (fn || (sc && sc !== '0')) waitScalls[tag] = (waitScalls[tag] || 0) + 1;
            }
          }
        }
        await sleep(25);
      }
      const p1 = parseNums(mod.getPerfStats?.() ?? '');
      const j1 = parseNums(mod.getJitCounters?.() ?? '');
      const profSec = (performance.now() - tStart) / 1000;
      const dp = p1.map((v, i) => Math.max(0, v - (p0[i] || 0)));
      const dj = j1.map((v, i) => Math.max(0, v - (j0[i] || 0)));
      const topN = (m: Record<string, number>, n: number) =>
        Object.entries(m).sort((a, b) => b[1] - a[1]).slice(0, n);
      const threadSummary = Object.entries(threads)
        .filter(([, v]) => v.run > 0 || Object.keys(v.states).length > 0)
        .map(([k, v]) => ({
          id: k,
          activePct: Number(((v.run * 100) / Math.max(1, v.total)).toFixed(1)),
          topWait: topN(v.states, 2),
          topRun: topN(v.pcs, 3),
        }));
      const result = {
        flipsDelta: (mod.getFlipCount?.() ?? 0) - f0,
        vblanksDelta: dj[5],
        vblanksPerSec: Number((dj[5] / profSec).toFixed(2)),
        rsxFifoStates: rsxStates,
        profileSec: Number(profSec.toFixed(2)),
        jitDeltaPerSec: {
          pjitExecsSec: Math.round(dj[0] / profSec),
          pjitMissesSec: Math.round(dj[1] / profSec),
          pjitCompiled: dj[2],
          pjitHitPct: dj[0] + dj[1] > 0 ? Math.round((dj[0] * 100) / (dj[0] + dj[1])) : 0,
          sjitExecsSec: Math.round(dj[3] / profSec),
          sjitCompiled: dj[4],
        },
        perfDelta: {
          rsxEndCalls: dp[5],
          rsxEndMsPerCall: dp[5] ? Number((dp[4] / dp[5] / 1e6).toFixed(3)) : 0,
          rsxEndTotalMs: Number((dp[4] / 1e6).toFixed(1)),
          rsxPrepCalls: dp[7],
          rsxPrepTotalMs: Number((dp[6] / 1e6).toFixed(1)),
          webgpuCalls: dp[9],
          webgpuMsPerCall: dp[9] ? Number((dp[8] / dp[9] / 1e6).toFixed(3)) : 0,
          webgpuTotalMs: Number((dp[8] / 1e6).toFixed(1)),
        },
        topRunPpu: topN(ppuPcs, 10),
        topRunSpu: topN(spuPcs, 10),
        topWaitScalls: topN(waitScalls, 10),
        threads: threadSummary,
      };
      canvas.setAttribute('data-diag', JSON.stringify(result));
      canvas.setAttribute('data-diag-done', 'true');
    } catch (e: any) {
      canvas.setAttribute('data-diag', 'error:' + String(e));
      canvas.setAttribute('data-diag-done', 'true');
    } finally {
      setDiagRunning(false);
    }
  };

  useEffect(() => {
    if (state.value !== 'unknown') {
      (Rpcs3Module as any)?.setPerfTelemetryEnabled?.(perfEnabled);
      if (clocksParam > 0 || vblankParam > 0) {
        (Rpcs3Module as any)?.setClockConfig?.(clocksParam > 0 ? clocksParam : 0, vblankParam > 0 ? vblankParam : 0);
      }
      (window as any).__rpcs3Module = Rpcs3Module;
    }
  }, [state.value, perfEnabled, clocksParam, vblankParam]);

  // Auto-initialize the WASM module on mount unless explicitly disabled.
  // The Play! flow used dispatch(init()) from index.tsx; here we do the
  // same but defer until after the React tree is mounted so the canvas
  // exists in the DOM before initVmWebGPU goes looking for it.
  useEffect(() => {
    if (autoInit && state.value === 'unknown') {
      dispatch(init());
    }
  // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  // Install the local server's fixed firmware as soon as WASM is initialized.
  const firmwareTriggered = useRef(false);
  useEffect(() => {
    if (state.value !== 'initialized' || firmwareTriggered.current) return;
    firmwareTriggered.current = true;
    dispatch(installFirmware());
  }, [state.value, dispatch]);

  // Once firmware is installed, fetch and boot the fixed ROM exactly once.
  useEffect(() => {
    if (!loadFixedRom) return;
    if (state.value !== 'firmware installed') return;
    if (fixedRomTriggered) return;
    setFixedRomTriggered(true);

    (async () => {
      const game = getRunnableGame(fixedGameKey);
      const url = `${FIXED_ROM_BASE}/${game.rom}`;
      console.log(`[App] loadFixedRom — fetching ${url}`);
      try {
        const response = await fetch(url, { method: 'HEAD' });
        if (!response.ok) {
          console.error(`[App] loadFixedRom failed: HTTP ${response.status} for ${url}`);
          return;
        }
        const size = Number(response.headers.get('content-length'));
        if (!Number.isSafeInteger(size) || size <= 0 || response.headers.get('accept-ranges') !== 'bytes') {
          throw new Error('O servidor local precisa informar Content-Length e suportar HTTP Range.');
        }
        console.log(`[App] loadFixedRom — streaming ${game.rom} (${size} bytes)`);
        dispatch(bootRemoteDisc({ url, name: game.rom, size }));
        setBootHidden(true);
      } catch (e) {
        console.error('[App] loadFixedRom fetch threw:', e);
      }
    })();
  }, [state.value, loadFixedRom, fixedRomTriggered, fixedGameKey, dispatch]);

  const onPickFile = (e: ChangeEvent<HTMLInputElement>) => {
    const file = e.target.files?.[0];
    if (file) {
      dispatch(bootFile(file));
      setBootHidden(true);
    }
  };

  // Route keyboard input from the whole page to the emulator while it is
  // running. Editable controls keep their normal browser behavior.
  useEffect(() => {
    const controls = new Set(['ShiftRight', 'Backspace', 'Enter', 'NumpadEnter', 'ArrowUp', 'ArrowRight', 'ArrowDown', 'ArrowLeft',
      'Digit1', 'Digit3', 'KeyU', 'KeyO', 'KeyQ', 'KeyE', 'KeyI', 'KeyV', 'KeyL', 'KeyX', 'KeyK', 'KeyZ', 'Space', 'KeyJ', 'KeyC', 'KeyA', 'KeyD', 'KeyW', 'KeyS']);
    const isEditable = (target: EventTarget | null) => target instanceof Element &&
      Boolean(target.closest('input, textarea, select, [contenteditable=""], [contenteditable="true"], [contenteditable="plaintext-only"]'));
    const running = () => bootHidden || state.value === 'loaded';
    const onKeyDown = (event: KeyboardEvent) => {
      if (!running() || isEditable(event.target) || !controls.has(event.code)) return;
      event.preventDefault();
      setLastInput(`Tecla ${event.code}`);
      Rpcs3Module?.setKeyboardState?.(event.code, true);
    };
    const onKeyUp = (event: KeyboardEvent) => {
      if (!controls.has(event.code)) return;
      if (running() && !isEditable(event.target)) event.preventDefault();
      // Always release a previously held game key, even if focus moved to a form.
      Rpcs3Module?.setKeyboardState?.(event.code, false);
    };
    const onBlur = () => Rpcs3Module?.clearKeyboardState?.();
    window.addEventListener('keydown', onKeyDown);
    window.addEventListener('keyup', onKeyUp);
    window.addEventListener('blur', onBlur);
    return () => {
      window.removeEventListener('keydown', onKeyDown);
      window.removeEventListener('keyup', onKeyUp);
      window.removeEventListener('blur', onBlur);
      onBlur();
    };
  }, [bootHidden, state.value]);

  useEffect(() => {
    let rafId = 0;
    const active = bootHidden || state.value === 'loaded';
    const onGamepadChange = () => {
      const pads = navigator.getGamepads?.();
      const pad = pads && (pads[0] || Array.from(pads).find(Boolean));
      setGamepad(pad ? pad.id : 'nenhum');
    };
    window.addEventListener('gamepadconnected', onGamepadChange);
    window.addEventListener('gamepaddisconnected', onGamepadChange);
    const pollGamepad = () => {
      if (Rpcs3Module && typeof Rpcs3Module.setGamepadState === 'function' && navigator.getGamepads) {
        const pads = active ? navigator.getGamepads() : null;
        const gp = pads && (pads[0] || Array.from(pads).find(Boolean));
        if (gp) {
          setGamepad(gp.id);
          const b = (i: number) => Boolean(gp.buttons[i]?.pressed);
          const pressed = gp.buttons.findIndex(button => button.pressed);
          if (pressed >= 0) setLastInput(`Gamepad ${['Cross', 'Circle', 'Square', 'Triangle', 'L1', 'R1', 'L2', 'R2', 'Select', 'Start', 'L3', 'R3', 'Up', 'Down', 'Left', 'Right'][pressed] || `botão ${pressed}`}`);
          else if (gp.axes.some(axisValue => Math.abs(axisValue) > 0.2)) setLastInput('Gamepad analógico');
          let d1 = 0, d2 = 0;
          if (b(8)) d1 |= 0x01; // SELECT
          if (b(10)) d1 |= 0x02; // L3
          if (b(11)) d1 |= 0x04; // R3
          if (b(9)) d1 |= 0x08; // START
          if (b(12)) d1 |= 0x10; // UP
          if (b(15)) d1 |= 0x20; // RIGHT
          if (b(13)) d1 |= 0x40; // DOWN
          if (b(14)) d1 |= 0x80; // LEFT
          if (b(6)) d2 |= 0x01; // L2
          if (b(7)) d2 |= 0x02; // R2
          if (b(4)) d2 |= 0x04; // L1
          if (b(5)) d2 |= 0x08; // R1
          if (b(3)) d2 |= 0x10; // TRIANGLE
          if (b(1)) d2 |= 0x20; // CIRCLE
          if (b(0)) d2 |= 0x40; // CROSS
          if (b(2)) d2 |= 0x80; // SQUARE
          const axis = (i: number) => {
            const v = gp.axes[i] ?? 0;
            const dead = Math.abs(v) < 0.12 ? 0 : v;
            return Math.max(0, Math.min(255, Math.round((dead + 1) * 127.5)));
          };
          Rpcs3Module.setGamepadState(d1, d2, axis(0), axis(1), axis(2), axis(3));
        } else { setGamepad('nenhum'); Rpcs3Module.setGamepadState(0, 0, 128, 128, 128, 128); }
      }
      rafId = requestAnimationFrame(pollGamepad);
    };
    rafId = requestAnimationFrame(pollGamepad);
    return () => {
      cancelAnimationFrame(rafId);
      window.removeEventListener('gamepadconnected', onGamepadChange);
      window.removeEventListener('gamepaddisconnected', onGamepadChange);
      Rpcs3Module?.setGamepadState?.(0, 0, 128, 128, 128, 128);
    };
  }, [bootHidden, state.value]);

  const onBootXmb = () => {
    // No file — try the XMB. The C++ side will refuse if no firmware is
    // installed, but it's a handy smoke test for the init path.
    if (Rpcs3Module && typeof Rpcs3Module.bootXmb === 'function') {
      Rpcs3Module.bootXmb();
      setBootHidden(true);
    } else {
      console.warn('Rpcs3Module.bootXmb not available — WASM module not ready.');
    }
  };

  const showPanel = !bootHidden && state.value !== 'loaded';
  const canBoot = state.value === 'initialized' || state.value === 'firmware installed';

  return (
    <div className="App">
      <BuildTag />
      {diagEnabled && (
        <button
          id="run-diag-btn"
          onClick={runLiveDiagnostics}
          disabled={diagRunning}
          style={{ position: 'fixed', top: 8, right: 8, zIndex: 9999, padding: '6px 10px', fontSize: 12 }}
        >
          {diagRunning ? 'Running Diag...' : 'Run Diag'}
        </button>
      )}
      {showFPS && (state.value === 'loaded' || perfEnabled) && <Stats lastInput={lastInput} gamepad={gamepad} />}
      {bootHidden && <LoadingGauge />}
      {showPanel && (
        <div className="boot-panel">
          <h2>RPCS3 — WebGPU PS3 emulator (POC)</h2>
          <div style={{ marginBottom: 12, opacity: 0.75, fontSize: 13 }}>Status: {state.value}</div>
          <div style={{ marginBottom: 12, opacity: 0.75, fontSize: 13 }}>Firmware local: PS3UPDAT.PUP (servidor em localhost:8008)</div>
          <div>
            <label htmlFor="game-image">Arquivo do jogo (ISO, BIN, PKG, ELF ou SELF)</label>
            <input
              id="game-image"
              type="file"
              accept=".iso,.bin,.pkg,.elf,.self"
              onChange={onPickFile}
              disabled={!canBoot}
            />
          </div>
          <div style={{ marginTop: 12 }}>
            <button onClick={onBootXmb} disabled={!canBoot}>
              Boot XMB
            </button>
          </div>
          <div style={{ marginTop: 10, fontSize: 11, opacity: 0.6 }}>
            URL params: ?ram=512|1024|2048|dyna · ?webgpu=false · ?hd=false
            · ?renderRes=N · ?showFPS=false · ?mute=true
            · ?loadFixedRom=true&amp;game=&lt;key&gt; (fetches from {FIXED_ROM_BASE})
            · Firmware PS3UPDAT.PUP carregado de localhost:8008
          </div>
        </div>
      )}
    </div>
  );
}

export default App;
