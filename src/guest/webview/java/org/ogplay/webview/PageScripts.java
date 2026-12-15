package org.ogplay.webview;

/** Compatibility scripts installed before application scripts in every document/frame. */
final class PageScripts {
    private static final String FLING =
            "(()=>{const api=window.__ogplayInput={};let target=null,fling=0;"
            +
            "function scroll(node,dx,dy){for(let p=node;p;p=p.parentElement){const s=getComputedStyle(p);if(/auto|scroll/.test(s.overflow+s.overflowX+s.overflowY)){const x=p.scrollLeft,y=p.scrollTop;p.scrollLeft+=dx;p.scrollTop+=dy;dx-=p.scrollLeft-x;dy-=p.scrollTop-y;if(!dx&&!dy)return}}window.scrollBy(dx,dy)}"
            +
            "api.fling=(x,y)=>{cancelAnimationFrame(fling);let t=performance.now();function frame(now){const dt=Math.min(32,now-t);t=now;scroll(target,x*dt/1000,y*dt/1000);x*=Math.pow(.94,dt/16);y*=Math.pow(.94,dt/16);if(Math.abs(x)+Math.abs(y)>10)fling=requestAnimationFrame(frame)}fling=requestAnimationFrame(frame)};";

    private static final String SCRIPT_TOUCH =
            "let last=[],sx=0,sy=0,moved=false,blocked=false,vx=0,vy=0,lastTime=0;"
            +
            "for(const p of [window,document,HTMLElement.prototype])for(const type of ['touchstart','touchmove','touchend','touchcancel'])if(!(('on'+type)in p)){const handlers=new WeakMap();Object.defineProperty(p,'on'+type,{configurable:true,get(){return handlers.get(this)||null},set(fn){const old=handlers.get(this);if(old)this.removeEventListener(type,old);if(typeof fn==='function'){handlers.set(this,fn);this.addEventListener(type,fn)}else handlers.delete(this)}})}"
            + "if(!window.Touch)window.Touch=class Touch{constructor(v){Object.assign(this,v)}};"
            +
            "if(!window.TouchEvent)window.TouchEvent=class TouchEvent extends UIEvent{constructor(t,v){super(t,v);for(const k of ['touches','targetTouches','changedTouches']){const list=v[k]||[];list.item=i=>list[i]||null;list.identifiedTouch=id=>list.find(t=>t.identifier===id)||null;Object.defineProperty(this,k,{value:list})}}};"
            +
            "api.touch=(action,changed,points,zoom,slop=8)=>{cancelAnimationFrame(fling);const now=performance.now();if(action===0){target=document.elementFromPoint(points[0].x,points[0].y);sx=points[0].x;sy=points[0].y;moved=false;blocked=false;vx=vy=0}if(!target)return false;"
            +
            "const make=p=>new Touch({identifier:p.id,target,clientX:p.x,clientY:p.y,pageX:p.x+scrollX,pageY:p.y+scrollY,screenX:p.x,screenY:p.y,radiusX:1,radiusY:1,rotationAngle:0,force:1});"
            +
            "const all=points.map(make);if(all.length>1)moved=true;const ending=action===1||action===3||action===6,active=action===3?[]:ending?all.filter(p=>p.identifier!==changed):all;"
            +
            "const type=action===0||action===5?'touchstart':action===2?'touchmove':action===3?'touchcancel':'touchend';"
            + "const changedTouches=action===2||action===3?all:all.filter(p=>p.identifier===changed);"
            +
            "const event=new TouchEvent(type,{view:window,bubbles:true,cancelable:true,touches:active,targetTouches:active,changedTouches});"
            + "const accepted=target.dispatchEvent(event);if(!accepted)blocked=true;"
            +
            "if(action===2&&last.length&&all.length){const dx=last[0].clientX-all[0].clientX,dy=last[0].clientY-all[0].clientY;"
            +
            "if(!moved&&Math.hypot(all[0].clientX-sx,all[0].clientY-sy)>slop)moved=true;if(accepted&&!blocked){if(zoom&&all.length===2&&last.length===2){const d=Math.hypot(all[0].clientX-all[1].clientX,all[0].clientY-all[1].clientY),old=Math.hypot(last[0].clientX-last[1].clientX,last[0].clientY-last[1].clientY);if(old)window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'pinch',ratio:d/old}))}else if(moved){scroll(target,dx,dy);vx=dx*1000/Math.max(1,now-lastTime);vy=dy*1000/Math.max(1,now-lastTime)}}}"
            +
            "last=active;lastTime=now;if(action===1){if(moved&&!blocked)api.fling(vx,vy);return !moved&&!blocked}return false};";

    static String input(boolean nativeTouch) {
        return FLING + (nativeTouch ? "api.stopFling=()=>cancelAnimationFrame(fling);" : SCRIPT_TOUCH) + INPUT;
    }

    private static final String INPUT =
            "api.hit=(x,y)=>{const n=document.elementFromPoint(x,y);if(!n)return {type:0};const a=n.closest('a[href]'),img=n.closest('img'),edit=n.closest('input,textarea,[contenteditable=true]');let type=0,extra=null;"
            +
            "if(edit)type=9;else if(a){const href=a.href;if(href.startsWith('tel:')){type=2;extra=href.slice(4)}else if(href.startsWith('mailto:')){type=4;extra=href.slice(7)}else{type=img?8:7;extra=img?img.src:href}}else if(img){type=5;extra=img.src}"
            + "return {type,extra,url:a?a.href:null,title:a?a.textContent:null,src:img?img.src:null}};"
            +
            "let composition=null;function caret(e,offset){const nodes=document.createTreeWalker(e,NodeFilter.SHOW_TEXT);let n,last=null;offset=Math.max(0,offset);while(n=nodes.nextNode()){last=n;if(offset<=n.length)return [n,offset];offset-=n.length}return last?[last,last.length]:[e,0]};"
            +
            "function select(e,a,b){const s=getSelection(),x=caret(e,a),y=caret(e,b);s.setBaseAndExtent(x[0],x[1],y[0],y[1])};"
            +
            "api.edit=(kind,text,before,after)=>{const e=document.activeElement;if(!e)return;const input=e instanceof HTMLInputElement||e instanceof HTMLTextAreaElement;"
            +
            "if(kind==='selection'){if(input)e.setSelectionRange(before,after);else if(e.isContentEditable)select(e,before,after);return}"
            +
            "if(kind==='finish'){if(composition)e.dispatchEvent(new CompositionEvent('compositionend',{bubbles:true,data:''}));composition=null;return}"
            +
            "if(kind==='delete'&&input){const a=Math.max(0,e.selectionStart-before),b=e.selectionEnd+after;e.setRangeText('',a,b,'end');e.dispatchEvent(new Event('input',{bubbles:true}));return}"
            +
            "if((kind==='compose'||kind==='commit')&&input){if(kind==='compose'&&!composition)e.dispatchEvent(new CompositionEvent('compositionstart',{bubbles:true,data:''}));const start=composition&&composition.e===e?composition.start:e.selectionStart,end=composition&&composition.e===e?composition.end:e.selectionEnd;e.setRangeText(text,start,end,'end');const cursor=Math.max(0,Math.min(e.value.length,before>0?start+text.length+before-1:start+before));e.setSelectionRange(cursor,cursor);e.dispatchEvent(new Event('input',{bubbles:true}));if(kind==='compose'){composition={e,start,end:start+text.length};e.dispatchEvent(new CompositionEvent('compositionupdate',{bubbles:true,data:text}))}else{if(composition)e.dispatchEvent(new CompositionEvent('compositionend',{bubbles:true,data:text}));composition=null}return}"
            +
            "if(!e.isContentEditable)return;const selection=getSelection();if(!selection.rangeCount||!e.contains(selection.anchorNode))select(e,e.textContent.length,e.textContent.length);let range=selection.getRangeAt(0).cloneRange();"
            + "if(kind==='delete'){const prefix=range.cloneRange();prefix.selectNodeContents(e);prefix.setEnd(range.startContainer,range.startOffset);const a=prefix.toString().length;prefix.setEnd(range.endContainer,range.endOffset);const b=prefix.toString().length;select(e,a-before,b+after);range=selection.getRangeAt(0);range.deleteContents();composition=null;e.dispatchEvent(new InputEvent('input',{bubbles:true,inputType:'deleteContentBackward'}));return}"
            + "if(kind==='compose'||kind==='commit'){const active=composition&&composition.e===e&&composition.range;if(active)range=composition.range;if(kind==='compose'&&!active)e.dispatchEvent(new CompositionEvent('compositionstart',{bubbles:true,data:''}));range.deleteContents();const node=document.createTextNode(text);range.insertNode(node);range.setStart(node,0);range.setEnd(node,node.length);const saved=range.cloneRange();const prefix=range.cloneRange();prefix.selectNodeContents(e);prefix.setEnd(node,0);const start=prefix.toString().length;const cursor=before>0?start+text.length+before-1:start+before;select(e,cursor,cursor);e.dispatchEvent(new InputEvent('input',{bubbles:true,data:text,inputType:kind==='compose'?'insertCompositionText':'insertText',isComposing:kind==='compose'}));if(kind==='compose'){composition={e,range:saved};e.dispatchEvent(new CompositionEvent('compositionupdate',{bubbles:true,data:text}))}else{if(active)e.dispatchEvent(new CompositionEvent('compositionend',{bubbles:true,data:text}));composition=null}}};"
            +
            "api.key=(action,key,text)=>{const e=document.activeElement||document.body;if(!e)return false;const accepted=e.dispatchEvent(new KeyboardEvent(action===0?'keydown':'keyup',{key,bubbles:true,cancelable:true}));"
            +
            "if(!accepted||action!==0)return true;if(key==='Backspace')document.execCommand('delete');else if(key==='Delete')document.execCommand('forwardDelete');"
            +
            "else if(key==='Enter'){if(e.tagName==='INPUT'&&e.form)e.form.requestSubmit();else document.execCommand('insertText',false,'\\n')}"
            + "else if(key==='ArrowDown')window.scrollBy(0,40);else if(key==='ArrowUp')window.scrollBy(0,-40);"
            +
            "else if((key==='ArrowLeft'||key==='ArrowRight')&&e.setSelectionRange){const n=e.selectionStart+(key==='ArrowLeft'?-1:1);e.setSelectionRange(Math.max(0,n),Math.max(0,n))}"
            + "else if(text)document.execCommand('insertText',false,text);return true};"
            +
            "addEventListener('focusin',e=>{const n=e.target;if(n.matches('input,textarea,[contenteditable=true]'))window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'editable',value:n.type||'text'}))});"
            +
            "addEventListener('scroll',()=>window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'scroll',x:scrollX,y:scrollY})));"
            + "})();";

    static final String GEOLOCATION =
        "(()=>{const callbacks=new Map();let sequence=0;window.__ogplayGeoReply=(id,allow)=>{const callback=callbacks.get(id);callbacks.delete(id);if(callback)callback({code:allow?2:1,message:allow?'Position unavailable':'Permission denied',PERMISSION_DENIED:1,POSITION_UNAVAILABLE:2,TIMEOUT:3})};"
        +
        "const request=(success,error)=>{const id=++sequence;callbacks.set(id,error);window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'geolocation',id,origin:location.origin}));return id};"
        +
        "Object.defineProperty(navigator,'geolocation',{value:{getCurrentPosition:request,watchPosition:request,clearWatch:id=>callbacks.delete(id)}})})();";

    static final String LIFECYCLE =
        "(()=>{const timeout=setTimeout.bind(window),cancel=clearTimeout.bind(window),raf=requestAnimationFrame.bind(window),caf=cancelAnimationFrame.bind(window);const timers=new Map(),frames=new Map();let paused=false,sequence=0;"
        +
        "function arm(id,t){t.start=performance.now();t.native=timeout(()=>{if(!timers.has(id))return;if(t.interval){t.remaining=t.delay;arm(id,t)}else timers.delete(id);typeof t.fn==='function'?t.fn(...t.args):(0,eval)(String(t.fn))},t.remaining)}"
        +
        "function add(fn,delay,args,interval){const id=++sequence,t={fn,delay:Math.max(0,Number(delay)||0),args,interval};t.remaining=t.delay;timers.set(id,t);if(!paused)arm(id,t);return id}"
        +
        "window.setTimeout=(fn,delay,...args)=>add(fn,delay,args,false);window.setInterval=(fn,delay,...args)=>add(fn,delay,args,true);"
        +
        "window.clearTimeout=window.clearInterval=id=>{const t=timers.get(id);if(t){cancel(t.native);timers.delete(id)}};"
        +
        "window.requestAnimationFrame=fn=>{const id=++sequence,t={fn};frames.set(id,t);if(!paused)t.native=raf(time=>{frames.delete(id);fn(time)});return id};"
        + "window.cancelAnimationFrame=id=>{const t=frames.get(id);if(t){caf(t.native);frames.delete(id)}};"
        +
        "window.__ogplayPause=value=>{if(paused===value)return;paused=value;if(paused){for(const t of timers.values()){cancel(t.native);t.remaining=Math.max(0,t.remaining-(performance.now()-t.start))}for(const t of frames.values())caf(t.native);for(const a of document.getAnimations()){if(a.playState==='running'){a.__ogplayPaused=true;a.pause()}}}"
        +
        "else{for(const [id,t]of timers)arm(id,t);for(const [id,t]of frames)t.native=raf(time=>{frames.delete(id);t.fn(time)});for(const a of document.getAnimations())if(a.__ogplayPaused){a.__ogplayPaused=false;a.play()}}};})();";

    static final String FIND =
        "(()=>{const a=window.__ogplayFind={matches:[],index:-1};a.clear=()=>{for(const m of a.matches)if(m.parentNode)m.replaceWith(document.createTextNode(m.textContent));a.matches=[];a.index=-1};"
        +
        "a.all=q=>{a.clear();if(!q)return 0;const nodes=[],w=document.createTreeWalker(document.body,NodeFilter.SHOW_TEXT,{acceptNode:n=>n.parentElement.closest('script,style,textarea,input')?NodeFilter.FILTER_REJECT:NodeFilter.FILTER_ACCEPT});let n;while(n=w.nextNode())nodes.push(n);"
        +
        "for(const n of nodes){const text=n.nodeValue,low=text.toLowerCase(),needle=q.toLowerCase();let start=0,p;const f=document.createDocumentFragment();while((p=low.indexOf(needle,start))>=0){f.append(text.slice(start,p));const m=document.createElement('mark');m.textContent=text.slice(p,p+q.length);f.append(m);a.matches.push(m);start=p+q.length}if(start){f.append(text.slice(start));n.replaceWith(f)}}if(a.matches.length)a.next(true);return a.matches.length};"
        +
        "a.next=forward=>{if(!a.matches.length)return -1;a.index=(a.index+(forward?1:-1)+a.matches.length)%a.matches.length;a.matches[a.index].scrollIntoView({block:'center'});return a.index}})();";
}
