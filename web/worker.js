importScripts('guest-files.js');
importScripts('capture-bridge.js');
let guestFiles, guestExited = false;
/* DOSBox-X-NN worker host: the emulator runs entirely in this
 * worker; the page thread owns input capture, audio playback and displays the
 * transferred OffscreenCanvas that SDL draws into. */

/* heartbeat: if these timestamps show a gap, the worker's event loop was
 * blocked; if they are even while frames are late, the emulator simply did
 * not present. */
self.__beats = [];
setInterval(() => {
  self.__beats.push(performance.now());
  if (self.__beats.length > 4000) self.__beats.splice(0, 2000);
}, 5);

let logBatch = [];
function ringLog(t) {
  logBatch.push(t);
  if (/Abort|missing function|E_Exit|CRITICAL/i.test(t)) postMessage({ type: 'critical', line: t });
}
setInterval(() => {
  if (logBatch.length) { postMessage({ type: 'log', lines: logBatch }); logBatch = []; }
}, 250);

var Module = {
  noInitialRun: true,
  print: ringLog,
  printErr: ringLog,
  onAbort: w => postMessage({ type: 'status', text: 'Aborted: ' + w }),
  onRuntimeInitialized() { postMessage({ type: 'ready' }); },
};
Module.nnHls = createHlsBridge(Module);

function fsMkdirs(path) {
  const parts = path.split('/').filter(Boolean);
  let cur = '';
  for (const p of parts) {
    cur += '/' + p;
    try { FS.mkdir(cur); } catch (e) { /* exists */ }
  }
}

/* ---- audio: pull S16 stereo from the mixer, post to the page ----
 * Closed loop: pull exactly what the mixer ring holds. A fixed-size pull on a
 * fixed timer can neither match the mixer's production rate nor its phase -
 * over-pulling engages the mixer's prebuffer pause (an audible gap) and pads
 * the shortfall with cloned samples, and the resulting surplus perpetually
 * overflowed the page-side latency cap, which dropped ~5 chunks of audio per
 * second (the "stutter" in music and sound effects). */
let audioPtr = 0;
let remoteViewer = false;
function startAudioPump(silent = false) {
  const tryStart = () => {
    const freq = Module._EMWORKER_AudioFreq();
    if (!freq) { setTimeout(tryStart, 500); return; }
    audioPtr = Module._EMWORKER_AudioBuffer();
    if (!silent) postMessage({ type: 'audioinfo', freq });
    /* let this much accumulate before the first drain; it becomes the
     * standing cushion in the page-side queue that rides out worker stalls
     * and production shortfalls - it must exceed the burst amplitude */
    const cushion = Math.round(freq * 0.10);
    let started = false;
    /* Ship everything the ring holds, every tick. The emulator produces in
     * bursts (with cycles=max a chunk of emulated time runs quickly, then a
     * catch-up idle) and falls briefly behind during translation storms;
     * shipping it all lets every shortfall heal itself from the following
     * catch-up burst - any cap or pacing here makes dips permanent, and the
     * queue ratchets down to dropouts. The page-side jitter buffer absorbs
     * the peaks; audio is discarded only if the ring nears overflow after a
     * genuine multi-hundred-ms stall. */
    const ringPanic = Math.round(freq * 0.35);
    let lastTick = 0;
    self.__audioGaps = [];
    setInterval(() => {
      const tickNow = performance.now();
      if (lastTick && tickNow - lastTick > 40) {
        self.__audioGaps.push({ t: tickNow, gap: tickNow - lastTick, avail: Module._EMWORKER_AudioAvail() });
        if (self.__audioGaps.length > 200) self.__audioGaps.splice(0, 100);
      }
      lastTick = tickNow;
      let avail = Module._EMWORKER_AudioAvail();
      if (!started) { if (avail < cushion) return; started = true; }
      const heap = Module.HEAP16 || (typeof HEAP16 !== 'undefined' ? HEAP16 : null);
      if (!heap) return;
      for (let guard = 0; guard < 8 && avail > ringPanic; guard++) {
        const n = Math.min(avail - ringPanic, 4096);
        Module._EMWORKER_PullAudio(audioPtr, n); /* stall recovery: discard stale audio */
        avail -= n;
      }
      /* bounded: the mixer pads pulls it cannot fill instead of consuming,
       * so never loop on AudioAvail alone */
      for (let burst = 0; burst < 4 && avail > 0; burst++) {
        const n = Math.min(avail, 4096);
        Module._EMWORKER_PullAudio(audioPtr, n);
        if (Module.nnHls.active) Module.nnHls.audio(new Int16Array(heap.buffer, audioPtr, n * 2), freq);
        if (!silent) {
          const copy = new Int16Array(new Int16Array(heap.buffer, audioPtr, n * 2));
          postMessage({ type: 'audio', buf: copy.buffer }, [copy.buffer]);
        }
        avail -= n;
      }
    }, 20);
  };
  tryStart();
}

function exportTree(path, out) {
  for (const name of FS.readdir(path)) {
    if (name === '.' || name === '..') continue;
    const full = path + '/' + name;
    const st = FS.stat(full);
    if (FS.isDir(st.mode)) exportTree(full, out);
    else if (FS.isFile(st.mode)) {
      const data = FS.readFile(full);
      out.push({ path: full, data: data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength) });
    }
  }
}

onmessage = (e) => {
  const m = e.data;
  switch (m.type) {
    case 'capture': {
      try {
        let value;
        if(m.action==='start'){
          const o=m.options||{},values=[o.output||'hls/index.m3u8',o.type||'standard',o.auth||'',(o.headers||[]).join('\n')];
          // A recording of the whole stream next to the playlist (NukemNet's server): a plain file name.
          Module.nnHls.recording=typeof o.recording==='string'&&/^[A-Za-z0-9][A-Za-z0-9._-]{0,99}\.m3u8$/.test(o.recording)?o.recording:null;
          Module.nnHls.codec=o.codec==='hevc'?'hevc':'av1';
          if(values.some(v=>typeof v!=='string'||v.includes('\0')))throw Error('Invalid HLS option.');
          const bytes=values.map(v=>new TextEncoder().encode(v+'\0'));
          if(bytes.reduce((n,b)=>n+b.length,0)>65536)throw Error('HLS options are too long.');
          const heap=Module.HEAPU8||HEAPU8,base=Module._BROWSER_NET_Buffer(),pointers=[];let pos=base;
          for(const b of bytes){pointers.push(pos);heap.set(b,pos);pos+=b.length;}
          Module.nnHls.directory=m.directory||null;
          if(!Module._EMWORKER_CaptureStart(...pointers,o.quality||0,o.maxBytes||0,o.maxSeconds||0,o.hideCommands?1:0))throw Error('HLS could not start. Check options and stop any existing capture.');
          value=true;
        }else if(m.action==='stop')value=!!Module._EMWORKER_CaptureStop();
        else if(m.action==='privacy'){Module._EMWORKER_CapturePrivacy(m.hide?1:0);value=true;}
        else if(m.action==='status')value=UTF8ToString(Module._EMWORKER_CaptureStatus());
        else throw Error('Unsupported capture action');
        postMessage({type:'capture-result',id:m.id,value});
      }catch{postMessage({type:'capture-result',id:m.id,error:'Capture request failed. Check options, encoder state and build support.'});}
      break;
    }
    case 'init':
      Module.canvas = m.canvas; /* OffscreenCanvas transferred from the page */
      /* frame-pacing probe: record when the emulator actually presents a frame */
      try {
        const proto = self.OffscreenCanvasRenderingContext2D.prototype;
        const orig = proto.putImageData;
        self.__frameTimes = [];
        proto.putImageData = function (...a) {
          const t = performance.now();
          self.__frameTimes.push(t);
          if (self.__frameTimes.length > 600) self.__frameTimes.shift();
          return orig.apply(this, a);
        };
      } catch (e) { /* probe is optional */ }
      /* html5 library helpers expect an HTMLCanvasElement */
      m.canvas.getBoundingClientRect = () => ({ x: 0, y: 0, left: 0, top: 0,
        width: m.canvas.width, height: m.canvas.height,
        right: m.canvas.width, bottom: m.canvas.height });
      m.canvas.style = {};
      m.canvas.addEventListener = () => {};
      m.canvas.removeEventListener = () => {};
      /* Minimal DOM shim: emscripten's html5 library resolves "#canvas" via
       * document.querySelector and registers listeners on document; give it
       * just enough to run in a worker. (window stays undefined so the glue
       * still detects the worker environment.) */
      self.document = {
        querySelector: sel => (sel === '#canvas' || sel === 'canvas') ? Module.canvas : null,
        getElementById: id => (id === 'canvas') ? Module.canvas : null,
        createElement: () => null,
        addEventListener: () => {},
        removeEventListener: () => {},
        title: '',
        visibilityState: 'visible',
        hasFocus: () => true,
        body: {},
      };
      self.screen = { width: 1024, height: 768 };
      importScripts('dosbox-x.js');
      break;

    case 'start': {
      try {
        if (typeof m.drcLimit === 'number') Module.__drcLimit = m.drcLimit;
        if(m.env){
          for(const [key,value] of Object.entries(m.env)){
            const k=new TextEncoder().encode(key),v=new TextEncoder().encode(String(value));
            if(k.length>64||v.length>4096)throw new Error('Environment value too long');
            const pointer=Module._BROWSER_NET_Buffer(),heap=Module.HEAPU8||HEAPU8;heap.set(k,pointer);heap.set(v,pointer+k.length);
            if(!Module._BROWSER_NET_SetEnvironment(k.length,v.length))throw new Error('Unsupported runtime environment key');
          }
        }
        let conf = m.conf || '';
        if(m.localPortBase)Module._BROWSER_NET_SetPortBase(m.localPortBase);
        if (m.network) {
          const {mode,host,port,role} = m.network;
          const hosting=role==='host';
          remoteViewer = mode === 'streamnet' && !hosting;
          if (mode === 'ipx') conf += '\n[ipx]\nipx=true\n';
          if (mode === 'streamnet') conf += '\n[streamnet]\nstreamnet=true\nmode=remote\n';
          if (mode === 'inputnet') conf += '\n[streamnet]\nstreamnet=true\nmode=lockstep\n';
          if (mode === 'rollback') conf += '\n[streamnet]\nstreamnet=true\nmode=rollback\n';
          if(mode==='serial'){const com=/^serial[1-4]$/.test(m.network.serialPort||'')?m.network.serialPort:'serial1';conf+=hosting?`\n[serial]\n${com}=nullmodem port:${port} sock:1 nonlocal:1\n`:`\n[serial]\n${com}=nullmodem server:${host} port:${port} sock:1\n`;}
        }
        if(m.commands){let prefix='';if(m.network?.mode==='ipx')prefix=m.network.role==='host'?`IPXNET STARTSERVER ${m.network.port}\n`:`IPXNET CONNECT ${m.network.host} ${m.network.port}\n`;conf+='\n[autoexec]\n'+prefix+m.commands+'\n';}
        FS.writeFile('/dosbox-x.conf', conf);
        if (m.files || m.network?.mode === 'rollback') {
          fsMkdirs('/c');
          guestFiles = installGuestFiles(FS, '/c', () => postMessage({type:'storage-dirty'}));
          for(const dir of m.directories||[]){if(typeof dir!=='string'||!dir.startsWith('/c/')||dir.split('/').some(p=>p==='..'||p==='.'||p.includes('\\')))throw new Error('Invalid guest directory');fsMkdirs(dir);}
          for (const f of (m.files || [])) {
            if(typeof f.path!=='string'||!f.path.startsWith('/c/')||f.path.split('/').some(p=>p==='..'||p==='.'||p.includes('\\')))throw new Error('Invalid imported file path');
            const dir = f.path.substring(0, f.path.lastIndexOf('/'));
            if (dir) fsMkdirs(dir);
            if(f.file) guestFiles.import(f.path,f.file); else FS.writeFile(f.path,new Uint8Array(f.data));
          }
        }
        if(m.commands){fsMkdirs('/c');FS.chdir('/c');}
        const args = ['-fastlaunch', '-conf', '/dosbox-x.conf'];
        if (!m.commands && (m.mount || m.network?.mode === 'rollback')) args.push('-c', 'MOUNT C /c', '-c', 'C:');
        if (m.network) {
          const {mode,host,port,role} = m.network;
          if(role==='host') {
            if(mode==='ipx'&&!m.commands)args.push('-c',`IPXNET STARTSERVER ${port}`);
            else if(['streamnet','rollback','inputnet'].includes(mode))args.push('-streamnet-server',String(port));
          } else {
          if (mode === 'ipx'&&!m.commands) args.push('-c',`IPXNET CONNECT ${host} ${port}`);
          if (mode === 'rollback') args.push('-streamnet-connect',`${host}:${port}`);
          if (mode === 'streamnet' || mode === 'inputnet') args.push('-streamnet-connect',`${host}:${port}`);
          }
        }
        postMessage({ type: 'started' });
        guestFiles?.watch();
        // Hidden copies still consume the mixer ring; only playback is muted.
        if (!remoteViewer) startAudioPump(!!m.noAudio);
        Promise.resolve((typeof callMain === 'function' ? callMain : Module.callMain)(args)).then(()=>{guestExited=true;Module.__pauseAck?.();postMessage({type:'exited'});}).catch(err=>postMessage({type:'critical',line:String(err)}));
      } catch (err) {
        postMessage({ type: 'status', text: 'Start failed: ' + err });
      }
      break;
    }

    case 'network-peer-state': Module._BROWSER_NET_PeerState(m.peer,m.alive?1:0); break;
    case 'network-disconnected': if (m.id) Module._BROWSER_NET_SetClosed(m.id); break;
    case 'network-receive': {
      const data = new Uint8Array(m.data);
      if (data.length > 65535) break;
      const ptr = Module._BROWSER_NET_Buffer();
      const heap = Module.HEAPU8 || HEAPU8;
      heap.set(data,ptr);
      const accepted=m.host===undefined?Module._BROWSER_NET_Inject(m.id,data.length):Module._BROWSER_NET_InjectFrom(m.id,data.length,m.host,m.port);
      if (!accepted) postMessage({type:'network-overflow',id:m.id});
      break;
    }
    case 'key':
      if (remoteViewer) Module._BROWSER_NET_PushKey(m.code,m.down ? 1 : 0);
      else Module._EMWORKER_PushKey(m.code,m.down ? 1 : 0);
      break;
    case 'relative-motion': Module._EMWORKER_PushRelativeMouseMotion(m.dx, m.dy); break;
    case 'mousemove': Module._EMWORKER_PushMouseMotion(m.x, m.y, m.xrel, m.yrel); break;
    case 'mousebtn': Module._EMWORKER_PushMouseButton(m.btn, m.down ? 1 : 0, m.x, m.y); break;

    case 'stats':
      postMessage({ type: 'stats', compiled: Module.__drcCount || 0,
                    heapBytes: (Module.HEAPU8 || HEAPU8).byteLength,
                    failed: Module.__drcFail || 0, bail: Module.__drcBail || {}, ms: Module.__drcTime || 0,
                    path: Module.__drcPath || {},
                    smc: Module.__smc || {},
                    smcBytes: Module.__smcBytes || {},
                    audioGaps: (self.__audioGaps || []).slice(),
                    frames: (self.__frameTimes || []).slice(),
                    events: (Module.__drcEvents || []).slice(),
                    beats: (self.__beats || []).slice(),
                    cyclesRun: Module._EMWORKER_CyclesRun ? Module._EMWORKER_CyclesRun() : 0,
                    cycleMax: Module._EMWORKER_CycleMax ? Module._EMWORKER_CycleMax() : 0 });
      break;

    case 'storage': {
      (async()=>{
        try {
          let value;
          const validPath = p => { if(typeof p!=='string'||!p.startsWith('/c/')||p.split('/').some(v=>v==='..'||v==='.'||v.includes('\\')))throw new Error('Invalid guest path'); };
          switch(m.method) {
            case 'pause': if(!guestExited) { Module.__pauseRequested=true; await new Promise(resolve=>{Module.__pauseAck=resolve;}); } break;
            case 'resume': Module.__pauseRequested=false;Module.__pauseAck=null;Module.__resumeGuest?.();Module.__resumeGuest=null;break;
            case 'list':value=guestFiles?.list()||[];break;
            case 'read':validPath(m.args[0]);value=guestFiles.read(...m.args);break;
            case 'rebase':validPath(m.args[0]);guestFiles.rebase(...m.args);break;
            default:throw new Error('Unsupported storage request');
          }
          postMessage({type:'storage-result',id:m.id,value},value instanceof ArrayBuffer?[value]:[]);
        }catch(error){postMessage({type:'storage-result',id:m.id,error:String(error.message||error)});}
      })();break;
    }
    case 'export': {
      const out = [];
      try { exportTree('/c', out); } catch (err) {}
      postMessage({ type: 'exported', files: out }, out.map(f => f.data));
      break;
    }
  }
};
