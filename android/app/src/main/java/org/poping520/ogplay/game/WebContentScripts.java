package org.poping520.ogplay.game;

/** Page-world compatibility API, matching the existing desktop backends. */
final class WebContentScripts {
    static final String SHIMS =
        "(()=>{const W=window;if(W.__ogplayUnload)return;"
        + "const ET=EventTarget.prototype,add=ET.addEventListener,remove=ET.removeEventListener,list=[];"
        + "let own,attr=null,skip=false;for(let o=W;o&&!own;o=Object.getPrototypeOf(o))own=Object.getOwnPropertyDescriptor(o,'onbeforeunload');"
        + "const cap=o=>typeof o==='object'&&o!==null?!!o.capture:!!o,fail=x=>setTimeout(()=>{throw x});"
        + "ET.addEventListener=function(t,l,o){if(this!==W||t!=='beforeunload')return add.call(this,t,l,o);"
        + "if(l&&!list.some(e=>e.l===l&&e.c===cap(o)))list.push({l,c:cap(o),once:!!(o&&typeof o==='object'&&o.once)})};"
        + "ET.removeEventListener=function(t,l,o){if(this!==W||t!=='beforeunload')return remove.call(this,t,l,o);"
        + "const i=list.findIndex(e=>e.l===l&&e.c===cap(o));if(i>=0)list.splice(i,1)};"
        + "try{Object.defineProperty(W,'onbeforeunload',{configurable:true,enumerable:true,get:()=>attr,set:v=>{attr=typeof v==='function'?v:null}})}catch(x){}"
        + "const run=()=>{let value=null;const e=new Event('beforeunload',{cancelable:true});"
        + "Object.defineProperty(e,'returnValue',{get:()=>value===null?'':value,set:v=>{value=v==null?null:String(v)}});"
        + "for(const h of list.slice()){if(h.once)list.splice(list.indexOf(h),1);try{typeof h.l==='function'?h.l.call(W,e):h.l.handleEvent(e)}catch(x){fail(x)}}"
        + "let f=attr;if(!f&&own&&own.get)try{f=own.get.call(W)}catch(x){}"
        + "if(f)try{const r=f.call(W,e);if(r!=null)value=String(r)}catch(x){fail(x)}return value};"
        + "W.__ogplayUnload=probe=>{if(probe===false){skip=false;return null}skip=true;return run()};"
        + "add.call(W,'beforeunload',e=>{e.stopImmediatePropagation();skip=false},true);"
        + "const canSubmit=f=>{if(f.method.toLowerCase()!=='post'||(f.target&&f.target!=='_self'&&f.target!==W.name))return true;"
        + "const value=W.__ogplayUnload();if(value===null)return true;const ok=W.prompt('__ogplay_form_beforeunload__',value)!==null;"
        + "if(!ok)W.__ogplayUnload(false);return ok};"
        + "const submit=HTMLFormElement.prototype.submit;HTMLFormElement.prototype.submit=function(){if(canSubmit(this))return submit.call(this)};"
        + "add.call(W,'submit',e=>{if(e.target instanceof HTMLFormElement&&!canSubmit(e.target))e.preventDefault()},true);"
        + "const V=HTMLVideoElement.prototype,E=Element.prototype,post=m=>{try{W.webkit.messageHandlers.interaction.postMessage(JSON.stringify(m))}catch(x){}};"
        + "let full=null,saved=null;"
        + "const leave=notify=>{const v=full;if(!v)return;full=null;if(saved===null)v.removeAttribute('style');else v.setAttribute('style',saved);"
        + "if(notify!==false)post({type:'fullscreen',value:false})};"
        + "const enter=v=>{if(W!==W.top){post({type:'fullscreen-unsupported',value:'subframe'});return}if(full===v)return;if(full)leave(false);"
        + "full=v;saved=v.getAttribute('style');for(const [k,x] of [['position','fixed'],['left','0'],['top','0'],['width','100vw'],['height','100vh'],"
        + "['max-width','none'],['max-height','none'],['margin','0'],['z-index','2147483647'],['background','#000'],['object-fit','contain'],['transform','none']])"
        + "v.style.setProperty(k,x,'important');post({type:'fullscreen',value:true})};"
        + "for(const n of ['webkitEnterFullscreen','webkitEnterFullScreen'])V[n]=function(){enter(this)};"
        + "for(const n of ['webkitExitFullscreen','webkitExitFullScreen'])V[n]=function(){if(full===this)leave()};"
        + "Object.defineProperty(V,'webkitDisplayingFullscreen',{configurable:true,get(){return full===this}});"
        + "Object.defineProperty(V,'webkitSupportsFullscreen',{configurable:true,get(){return W===W.top}});"
        + "for(const n of ['webkitRequestFullscreen','webkitRequestFullScreen'])E[n]=function(){if(this instanceof HTMLVideoElement)enter(this);"
        + "else post({type:'fullscreen-unsupported',value:'element'})};"
        + "W.__ogplayFullscreenExit=()=>leave()})();";
    static String install(String script, float density) {
        return "(()=>{if(window.__ogplayHostInstalled)return;window.__ogplayHostInstalled=true;"
            + "window.webkit=window.webkit||{};window.webkit.messageHandlers={};"
            + "for(const channel of ['interaction','dirty'])window.webkit.messageHandlers[channel]={postMessage:value=>OGPlayHost.post(channel,String(value))};"
            + "const nativePrompt=window.prompt.bind(window);window.prompt=(message,value)=>message==='__ogplay_java_bridge__'?OGPlayHost.call('bridge',value):message==='__ogplay_storage_seed__'?OGPlayHost.call('storage-seed',location.origin):nativePrompt(message,value);"
            + "Object.defineProperty(window,'devicePixelRatio',{configurable:true,get:()=>" + density + "});"
            + SHIMS + script + "})();";
    }
    private WebContentScripts() {}
}
