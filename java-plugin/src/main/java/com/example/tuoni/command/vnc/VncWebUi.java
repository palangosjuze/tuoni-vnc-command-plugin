package com.example.tuoni.command.vnc;

import java.nio.charset.StandardCharsets;

/** Self-contained browser RFB client served by the command-owned HTTP endpoint. */
final class VncWebUi {
  private static final String TOKEN = "@@TOKEN@@";
  private static final String USER = "@@USER@@";
  private static final String PAGE = """
      <!doctype html>
      <html lang="en">
      <head>
        <meta charset="utf-8">
        <meta name="viewport" content="width=device-width,initial-scale=1">
        <title>Tuoni VNC</title>
        <style>
          :root{color-scheme:dark;--ink:#edf4ff;--muted:#8fa0b7;--line:#273449;--panel:#101722;--panel2:#151f2e;--accent:#55d6be;--blue:#6ca8ff;--danger:#ff7f8c;background:#070b12;color:var(--ink);font:14px/1.4 Inter,ui-sans-serif,system-ui,-apple-system,"Segoe UI",sans-serif}
          *{box-sizing:border-box}body{margin:0;display:flex;flex-direction:column;height:100vh;height:100svh;min-width:320px;background:#070b12;overflow:hidden}
          button,input{font:inherit}button{color:var(--ink);border:1px solid var(--line);background:#182334;border-radius:8px;padding:.48rem .78rem;cursor:pointer;transition:border-color .15s,background .15s,transform .15s}
          button:hover{background:#213149;border-color:#415575}button:active{transform:translateY(1px)}button:focus-visible,input:focus-visible,canvas:focus-visible{outline:2px solid var(--blue);outline-offset:2px}
          header{display:flex;align-items:center;gap:1rem;padding:.72rem 1rem;background:linear-gradient(180deg,#131c29,#0f1722);border-bottom:1px solid var(--line);box-shadow:0 8px 30px #0007;z-index:2}
          .brand{display:flex;align-items:center;min-width:0}
          .brand-copy{display:grid;line-height:1.15;min-width:0}.brand-copy strong{font-size:.95rem;letter-spacing:.03em;max-width:38vw;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
          .status{margin-left:auto;display:flex;align-items:center;gap:.5rem;min-width:0;padding:.4rem .65rem;border:1px solid #2d3b50;border-radius:999px;background:#0b111b;color:#c8d5e8;font-size:.82rem}.status-dot{width:8px;height:8px;flex:none;border-radius:50%;background:#f4b75c;box-shadow:0 0 0 4px #f4b75c18,0 0 12px #f4b75c80}.status[data-tone="ok"] .status-dot{background:var(--accent);box-shadow:0 0 0 4px #55d6be18,0 0 12px #55d6be80}.status[data-tone="bad"]{color:#ffc2c8;border-color:#69343d}.status[data-tone="bad"] .status-dot{background:var(--danger);box-shadow:0 0 0 4px #ff7f8c18,0 0 12px #ff7f8c80}
          .toolbar{display:flex;align-items:center;gap:.75rem;padding:.62rem 1rem;background:var(--panel);border-bottom:1px solid var(--line);z-index:1}.controls,.view-modes,.desktop-meta,.clipboard{display:flex;align-items:center;gap:.45rem}.primary{border-color:#397b72;background:linear-gradient(180deg,#1f544d,#183e3a)}.primary:hover{background:linear-gradient(180deg,#286a61,#1e4c46)}
          .view-modes{padding:.2rem;border:1px solid var(--line);border-radius:10px;background:#0b111a}.view-modes button{border:0;background:transparent;padding:.3rem .6rem;color:var(--muted)}.view-modes button[aria-pressed="true"]{background:#26364d;color:var(--ink);box-shadow:0 1px 5px #0008}
          .desktop-meta{gap:.35rem;color:var(--muted);white-space:nowrap}.chip{padding:.32rem .54rem;border:1px solid var(--line);border-radius:7px;background:#0b111a;font:12px/1.2 ui-monospace,SFMono-Regular,Consolas,monospace;color:#b9c7da}
          .clipboard{margin-left:auto;min-width:16rem;max-width:38rem;flex:1;justify-content:flex-end}.clipboard input{width:min(27rem,100%);min-width:8rem;color:var(--ink);background:#0b111a;border:1px solid var(--line);border-radius:8px;padding:.5rem .65rem}.clipboard input::placeholder{color:#69798f}
          main{position:relative;flex:1;min-height:0;overflow:auto;display:flex;align-items:flex-start;justify-content:flex-start;padding:24px;background-color:#05080d;background-image:radial-gradient(circle at 50% 20%,#152238 0,#090e17 38%,#05080d 74%),linear-gradient(#ffffff08 1px,transparent 1px),linear-gradient(90deg,#ffffff08 1px,transparent 1px);background-size:auto,24px 24px,24px 24px;background-position:center,0 0,0 0}
          body.fit main{align-items:center;justify-content:center;overflow:hidden}canvas{position:relative;z-index:1;display:block;flex:none;width:1px;height:1px;background:#090d13;outline:none;image-rendering:auto;touch-action:none;border-radius:6px;box-shadow:0 0 0 1px #7fa7df2b,0 18px 60px #000b}
          .empty{position:absolute;inset:0;display:grid;place-content:center;justify-items:center;gap:.55rem;text-align:center;pointer-events:none;color:var(--muted);z-index:2;background:#070c14e8;backdrop-filter:blur(5px)}.empty.hidden{display:none}.empty-orbit{width:46px;height:46px;border:1px solid #36516b;border-radius:50%;position:relative;box-shadow:inset 0 0 24px #6ca8ff12}.empty-orbit::after{content:"";position:absolute;width:8px;height:8px;border-radius:50%;background:var(--blue);top:4px;left:19px;box-shadow:0 0 14px #6ca8ff;animation:orbit 1.8s linear infinite;transform-origin:4px 19px}.empty strong{color:#dce7f6;font-size:1rem}.empty span{max-width:28rem;font-size:.82rem}@keyframes orbit{to{transform:rotate(360deg)}}
          .hint{position:absolute;right:14px;bottom:12px;z-index:3;padding:.28rem .5rem;border:1px solid #273449aa;border-radius:6px;background:#060a11cc;color:#7f90a7;font-size:.72rem;pointer-events:none;backdrop-filter:blur(6px)}
          @media(max-width:900px){header{padding:.6rem .75rem}.toolbar{align-items:stretch;flex-wrap:wrap;padding:.55rem .75rem}.controls{flex:1}.clipboard{order:3;min-width:100%;max-width:none}.clipboard input{width:100%;max-width:none}.desktop-meta{margin-left:auto}main{padding:12px}.hint{display:none}}
          @media(max-width:540px){.brand-copy strong{font-size:.82rem}.status{max-width:48vw}.status span:last-child{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.desktop-meta{width:100%;margin:0}.controls{flex-wrap:wrap}}
          @media(prefers-reduced-motion:reduce){*{scroll-behavior:auto!important;transition:none!important}.empty-orbit::after{animation:none}}
        </style>
      </head>
      <body class="fit">
        <header>
          <div class="brand"><span class="brand-copy"><strong>@@USER@@</strong></span></div>
          <div id="status" class="status" data-tone="busy" role="status" aria-live="polite"><span class="status-dot" aria-hidden="true"></span><span id="statusText">Connecting…</span></div>
        </header>
        <section class="toolbar" aria-label="Remote desktop controls">
          <div class="controls">
            <button id="connect" class="primary" type="button">Reconnect</button>
            <button id="disconnect" type="button">Disconnect</button>
            <div class="view-modes" role="group" aria-label="Desktop scale">
              <button id="fit" type="button" aria-pressed="true">Fit</button>
              <button id="actual" type="button" aria-pressed="false">100%</button>
            </div>
            <button id="fullscreen" type="button">Fullscreen</button>
          </div>
          <div class="desktop-meta"><span id="resolution" class="chip">Waiting for desktop</span><span id="scale" class="chip">Fit · —</span></div>
          <form id="clipboard" class="clipboard"><input id="clip" type="text" autocomplete="off" placeholder="Paste text into the focused window on the target"><button id="sendClip" type="submit">Paste</button></form>
        </section>
        <main id="viewport">
          <div id="empty" class="empty"><span class="empty-orbit" aria-hidden="true"></span><strong id="emptyTitle">Establishing desktop stream</strong><span id="emptyDetail">The viewer will render the target's full desktop here.</span></div>
          <canvas id="screen" tabindex="0" aria-label="Remote desktop framebuffer"></canvas>
          <div class="hint">Click the desktop to send keyboard and pointer input</div>
        </main>
        <script>
        (() => {
          'use strict';
          const MAX_PIXELS=33554432, MAX_DIMENSION=32767, MAX_PENDING=MAX_PIXELS*4+1048576;
          const canvas=document.querySelector('#screen'), context=canvas.getContext('2d',{alpha:false});
          const main=document.querySelector('#viewport'), status=document.querySelector('#status'),statusText=document.querySelector('#statusText');
          const clip=document.querySelector('#clip'), fit=document.querySelector('#fit'),actual=document.querySelector('#actual');
          const resolution=document.querySelector('#resolution'),scaleLabel=document.querySelector('#scale');
          const empty=document.querySelector('#empty'),emptyTitle=document.querySelector('#emptyTitle'),emptyDetail=document.querySelector('#emptyDetail');
          const fullscreen=document.querySelector('#fullscreen');
          let socket=null,chunks=[],available=0,state='closed',expected=0,rectangles=0,rect=null;
          let framebufferWidth=0,framebufferHeight=0,pointerMask=0,closedByUser=false,fitToViewport=true;
          const pressed=new Map();

          function setStatus(text,bad=false,tone='ok'){statusText.textContent=text;status.dataset.tone=bad?'bad':tone}
          function setEmpty(title,detail,visible=true){emptyTitle.textContent=title;emptyDetail.textContent=detail;empty.classList.toggle('hidden',!visible)}
          function be16(v){return [(v>>>8)&255,v&255]}
          function be32(v){return [(v>>>24)&255,(v>>>16)&255,(v>>>8)&255,v&255]}
          function get16(a,o=0){return (a[o]<<8)|a[o+1]}
          function get32(a,o=0){return ((a[o]*0x1000000)+(a[o+1]<<16)+(a[o+2]<<8)+a[o+3])>>>0}
          function send(bytes){if(socket&&socket.readyState===WebSocket.OPEN)socket.send(Uint8Array.from(bytes))}
          function queue(bytes){
            if(!bytes.length)return;
            if(available>MAX_PENDING-bytes.length)return fail('Incoming desktop stream exceeded its bound');
            chunks.push(bytes);available+=bytes.length;pump();
          }
          function take(count){
            if(available<count)return null;
            const out=new Uint8Array(count);let offset=0;
            while(offset<count){
              const first=chunks[0],amount=Math.min(first.length,count-offset);
              out.set(first.subarray(0,amount),offset);offset+=amount;
              if(amount===first.length)chunks.shift();else chunks[0]=first.subarray(amount);
            }
            available-=count;return out;
          }
          function reset(){
            chunks=[];available=0;state='version';expected=0;rectangles=0;rect=null;
            framebufferWidth=0;framebufferHeight=0;pointerMask=0;pressed.clear();
            canvas.width=1;canvas.height=1;canvas.style.width='1px';canvas.style.height='1px';
            resolution.textContent='Waiting for desktop';scaleLabel.textContent='Fit · —';
            setEmpty('Establishing desktop stream','The full target desktop will appear here.');
          }
          function fail(message){
            setStatus(message,true);setEmpty('Desktop stream unavailable',message);releaseInputs();
            if(socket&&(socket.readyState===WebSocket.OPEN||socket.readyState===WebSocket.CONNECTING))socket.close(1002,message.slice(0,80));
            state='closed';
          }
          function connect(){
            if(socket&&(socket.readyState===WebSocket.OPEN||socket.readyState===WebSocket.CONNECTING))return;
            closedByUser=false;reset();setStatus('Connecting…',false,'busy');
            const scheme=location.protocol==='https:'?'wss:':'ws:';
            socket=new WebSocket(`${scheme}//${location.host}/vnc/@@TOKEN@@/ws`);
            socket.binaryType='arraybuffer';
            socket.onopen=()=>setStatus('Negotiating desktop relay…',false,'busy');
            socket.onmessage=event=>queue(new Uint8Array(event.data));
            socket.onerror=()=>setStatus('WebSocket transport failed',true);
            socket.onclose=()=>{releaseInputs();state='closed';if(!closedByUser){setStatus('Viewer disconnected; Job remains active',true);setEmpty('Viewer detached','Reconnect when you are ready to resume the desktop session.')}};
          }
          function disconnect(){closedByUser=true;releaseInputs();if(socket)socket.close(1000);setStatus('Disconnected; Job remains active',false,'busy');setEmpty('Viewer detached','The remote Job is still active and can be reconnected.')}
          function request(incremental){
            if(!framebufferWidth||!framebufferHeight)return;
            send([3,incremental?1:0,0,0,0,0,...be16(framebufferWidth),...be16(framebufferHeight)]);
          }
          function normal(){state='message'}
          function pump(){
            while(state!=='closed'){
              if(state==='version'){
                const value=take(12);if(!value)return;
                if(new TextDecoder('ascii').decode(value)!=='RFB 003.008\\n')return fail('Unsupported RFB version');
                send(value);state='security-count';
              }else if(state==='security-count'){
                const count=take(1);if(!count)return;if(!count[0])return fail('Target offered no RFB security type');
                expected=count[0];state='security-types';
              }else if(state==='security-types'){
                const types=take(expected);if(!types)return;if(!types.includes(1))return fail('RFB None security is unavailable');
                send([1]);state='security-result';
              }else if(state==='security-result'){
                const result=take(4);if(!result)return;if(get32(result)!==0)return fail('Target rejected the viewer');
                send([1]);state='server-init-header';
              }else if(state==='server-init-header'){
                const header=take(24);if(!header)return;
                framebufferWidth=get16(header);framebufferHeight=get16(header,2);expected=get32(header,20);
                if(!validGeometry(framebufferWidth,framebufferHeight)||expected>4096)return fail('Invalid desktop initialization');
                state='server-init-name';
              }else if(state==='server-init-name'){
                const name=take(expected);if(!name)return;
                resize(framebufferWidth,framebufferHeight);
                send([0,0,0,0,32,24,0,1,0,255,0,255,0,255,16,8,0,0,0,0]);
                send([2,0,0,2,0,0,0,0,255,255,255,33]);
                normal();setStatus(`Connected · ${new TextDecoder().decode(name)}`);canvas.focus();request(false);
              }else if(state==='message'){
                const type=take(1);if(!type)return;
                if(type[0]===0)state='update-header';
                else if(type[0]===2){request(true)}
                else if(type[0]===3)state='cut-header';
                else return fail('Unsupported RFB server message');
              }else if(state==='update-header'){
                const header=take(3);if(!header)return;if(header[0]!==0)return fail('Invalid framebuffer update');
                rectangles=get16(header,1);if(!rectangles){normal();request(true)}else state='rectangle-header';
              }else if(state==='rectangle-header'){
                const header=take(12);if(!header)return;
                rect={x:get16(header),y:get16(header,2),w:get16(header,4),h:get16(header,6),encoding:get32(header,8)};
                if(rect.encoding===0){
                  if(!validRectangle(rect))return fail('Invalid raw rectangle');
                  expected=rect.w*rect.h*4;state='rectangle-data';
                }else if(rect.encoding===0xffffff21){
                  if(!validGeometry(rect.w,rect.h)||rect.x||rect.y)return fail('Invalid desktop resize');
                  framebufferWidth=rect.w;framebufferHeight=rect.h;resize(rect.w,rect.h);rectangleDone();
                }else return fail('Unsupported framebuffer encoding');
              }else if(state==='rectangle-data'){
                const raw=take(expected);if(!raw)return;draw(rect,raw);rectangleDone();
              }else if(state==='cut-header'){
                const header=take(7);if(!header)return;if(header[0]||header[1]||header[2])return fail('Invalid clipboard header');
                expected=get32(header,3);if(expected>262144)return fail('Clipboard data is too large');state='cut-data';
              }else if(state==='cut-data'){
                const text=take(expected);if(!text)return;clip.value=new TextDecoder().decode(text);normal();
              }
            }
          }
          function validGeometry(w,h){return w>0&&h>0&&w<=MAX_DIMENSION&&h<=MAX_DIMENSION&&w*h<=MAX_PIXELS}
          function validRectangle(r){return r.w>0&&r.h>0&&r.x+r.w<=framebufferWidth&&r.y+r.h<=framebufferHeight&&r.w*r.h<=MAX_PIXELS}
          function rectangleDone(){if(--rectangles===0){normal();request(true)}else state='rectangle-header'}
          function resize(w,h){canvas.width=w;canvas.height=h;context.fillStyle='#090d13';context.fillRect(0,0,w,h);resolution.textContent=`${w} × ${h}`;setEmpty('','',false);applyScale()}
          function draw(r,raw){
            const image=context.createImageData(r.w,r.h),target=image.data;
            for(let source=0,dest=0;source<raw.length;source+=4,dest+=4){
              target[dest]=raw[source+2];target[dest+1]=raw[source+1];target[dest+2]=raw[source];target[dest+3]=255;
            }
            context.putImageData(image,r.x,r.y);
          }
          function applyScale(){
            if(!framebufferWidth||!framebufferHeight)return;
            const style=getComputedStyle(main),availableWidth=Math.max(1,main.clientWidth-parseFloat(style.paddingLeft)-parseFloat(style.paddingRight));
            const availableHeight=Math.max(1,main.clientHeight-parseFloat(style.paddingTop)-parseFloat(style.paddingBottom));
            const scale=fitToViewport?Math.min(1,availableWidth/framebufferWidth,availableHeight/framebufferHeight):1;
            const safeScale=Number.isFinite(scale)&&scale>0?scale:1;
            canvas.style.width=`${Math.max(1,framebufferWidth*safeScale)}px`;
            canvas.style.height=`${Math.max(1,framebufferHeight*safeScale)}px`;
            scaleLabel.textContent=`${fitToViewport?'Fit':'Actual'} · ${Math.round(safeScale*100)}%`;
          }
          function point(event){
            const box=canvas.getBoundingClientRect();
            if(!framebufferWidth||!framebufferHeight||box.width<=0||box.height<=0)return null;
            const x=Math.max(0,Math.min(framebufferWidth-1,Math.floor((event.clientX-box.left)*framebufferWidth/box.width)));
            const y=Math.max(0,Math.min(framebufferHeight-1,Math.floor((event.clientY-box.top)*framebufferHeight/box.height)));
            return [x,y];
          }
          function buttons(value){return ((value&1)?1:0)|((value&4)?2:0)|((value&2)?4:0)|((value&8)?32:0)|((value&16)?64:0)}
          function pointer(event,mask=buttons(event.buttons)){if(state!=='message'&&state!=='rectangle-header'&&state!=='rectangle-data'&&state!=='update-header')return;const p=point(event);if(!p)return;pointerMask=mask;send([5,mask,...be16(p[0]),...be16(p[1])])}
          function keySym(event){
            const named={Backspace:0xff08,Tab:0xff09,Enter:0xff0d,Escape:0xff1b,Home:0xff50,ArrowLeft:0xff51,ArrowUp:0xff52,ArrowRight:0xff53,ArrowDown:0xff54,PageUp:0xff55,PageDown:0xff56,End:0xff57,Insert:0xff63,Delete:0xffff,CapsLock:0xffe5,NumLock:0xff7f,ScrollLock:0xff14};
            if(named[event.key])return named[event.key];
            if(event.key==='Shift')return event.location===2?0xffe2:0xffe1;
            if(event.key==='Control')return event.location===2?0xffe4:0xffe3;
            if(event.key==='Alt')return event.location===2?0xffea:0xffe9;
            if(event.key==='Meta')return event.location===2?0xffe8:0xffe7;
            if(/^F([1-9]|1[0-2])$/.test(event.key))return 0xffbd+Number(event.key.slice(1));
            const chars=[...event.key];if(chars.length!==1)return 0;
            const cp=chars[0].codePointAt(0);return cp<=255?cp:(0x01000000|cp);
          }
          function key(event,down){
            let symbol=down?keySym(event):pressed.get(event.code);if(!symbol)return;
            if(down)pressed.set(event.code,symbol);else pressed.delete(event.code);
            send([4,down?1:0,0,0,...be32(symbol)]);event.preventDefault();
          }
          function releaseInputs(){for(const symbol of pressed.values())send([4,0,0,0,...be32(symbol)]);pressed.clear();if(pointerMask){pointerMask=0;send([5,0,0,0,0,0])}}
          function sendClipboard(text){
            const value=new TextEncoder().encode(text);if(value.length>262144)return setStatus('Clipboard exceeds 262144 bytes',true);
            const frame=new Uint8Array(8+value.length);frame.set([6,0,0,0,...be32(value.length)]);frame.set(value,8);
            send(frame);canvas.focus();
          }
          // Sets the target clipboard, pastes it with Ctrl+V into the focused
          // window, then clears the target clipboard once it had time to read it.
          function pasteClipboard(text){
            if(!text)return;
            sendClipboard(text);clip.value='';
            send([4,1,0,0,...be32(0xffe3)]);send([4,1,0,0,...be32(0x76)]);send([4,0,0,0,...be32(0x76)]);send([4,0,0,0,...be32(0xffe3)]);
            setStatus('Pasted into the target; clipboard cleared',false,'ok');
            setTimeout(()=>sendClipboard(''),800);
          }
          function setViewMode(fitMode){fitToViewport=fitMode;document.body.classList.toggle('fit',fitMode);fit.setAttribute('aria-pressed',String(fitMode));actual.setAttribute('aria-pressed',String(!fitMode));applyScale()}
          async function toggleFullscreen(){try{if(document.fullscreenElement)await document.exitFullscreen();else await document.documentElement.requestFullscreen()}catch(error){setStatus('Fullscreen is unavailable in this browser',true)}}
          canvas.addEventListener('contextmenu',event=>event.preventDefault());
          canvas.addEventListener('pointerdown',event=>{canvas.focus();canvas.setPointerCapture(event.pointerId);pointer(event);event.preventDefault()});
          canvas.addEventListener('pointermove',event=>{pointer(event);event.preventDefault()});
          canvas.addEventListener('pointerup',event=>{pointer(event);event.preventDefault()});
          canvas.addEventListener('pointercancel',event=>{pointerMask=0;pointer(event,0)});
          canvas.addEventListener('wheel',event=>{const p=point(event),bit=event.deltaY<0?8:16;if(p){send([5,pointerMask|bit,...be16(p[0]),...be16(p[1])]);send([5,pointerMask,...be16(p[0]),...be16(p[1])])}event.preventDefault()},{passive:false});
          canvas.addEventListener('keydown',event=>key(event,true));canvas.addEventListener('keyup',event=>key(event,false));
          canvas.addEventListener('blur',releaseInputs);canvas.addEventListener('paste',event=>{const text=event.clipboardData.getData('text/plain');if(text){pasteClipboard(text);event.preventDefault()}});
          document.querySelector('#connect').addEventListener('click',connect);document.querySelector('#disconnect').addEventListener('click',disconnect);
          fit.addEventListener('click',()=>setViewMode(true));actual.addEventListener('click',()=>setViewMode(false));fullscreen.addEventListener('click',toggleFullscreen);
          document.querySelector('#clipboard').addEventListener('submit',event=>{event.preventDefault();pasteClipboard(clip.value)});
          document.addEventListener('fullscreenchange',()=>{fullscreen.textContent=document.fullscreenElement?'Exit fullscreen':'Fullscreen';applyScale()});
          window.addEventListener('resize',applyScale);if('ResizeObserver'in window)new ResizeObserver(applyScale).observe(main);
          window.addEventListener('beforeunload',releaseInputs);connect();
        })();
        </script>
      </body>
      </html>
      """;

  private VncWebUi() {}

  /** Page for an unknown beacon user; the header shows the generic label. */
  static byte[] page(String token) {
    return page(token, null);
  }

  /**
   * Serves the viewer page. The header names the beacon user so an operator
   * with several sessions tells them apart.
   */
  static byte[] page(String token, String beaconUser) {
    if (token == null || !token.matches("[A-Za-z0-9_-]{16,128}")) {
      throw new IllegalArgumentException("Invalid VNC web capability token");
    }
    String user = beaconUser == null ? "" : beaconUser.trim();
    String label = user.isEmpty() ? "Beacon" : escapeHtml(user);
    return PAGE.replace(TOKEN, token)
        .replace(USER, label)
        .getBytes(StandardCharsets.UTF_8);
  }

  /** Escapes text for an HTML element body and a double-quoted attribute value. */
  private static String escapeHtml(String value) {
    return value.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
        .replace("\"", "&quot;").replace("'", "&#39;");
  }
}
