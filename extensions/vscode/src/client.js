'use strict';
const {spawn} = require('node:child_process');
const readline = require('node:readline');
const {randomUUID} = require('node:crypto');
function safeError(value) {
  return String(value).replace(/(Bearer\s+)[^\s",]+/gi,'$1<redacted>')
    .replace(/((?:token|password|secret|api[_-]?key|authorization)\s*[=:]\s*)[^\s&",]+/gi,'$1<redacted>')
    .replace(/(https?:\/\/)[^/@\s]+:[^/@\s]+@/gi,'$1<redacted>@').slice(0,1200);
}
async function tracedCall(log,name,invoke) {
  const trace=randomUUID(), start=Date.now();
  const emit=fields=>{try{log?.(JSON.stringify({time:new Date().toISOString(),event:'client.call',tool:name,trace_id:trace,...fields}));}catch{}};
  emit({phase:'start'});
  try {const result=await invoke(trace);emit({phase:'end',outcome:'ok',duration_ms:Date.now()-start});return result;}
  catch(error){emit({phase:'end',outcome:'error',duration_ms:Date.now()-start,error:safeError(error.message)});throw error;}
}
class LocalClient {
  constructor(executable, store, options={}) {
    this.id=0; this.pending=new Map(); this.closed=false; this.log=options.log;
    this.agent=options.agent || 'vscode-'+randomUUID();
    this.child=spawn(executable,['mcp'],{cwd:store,windowsHide:true,
      env:{...process.env,HS_AGENT:this.agent},stdio:['pipe','pipe','pipe']});
    this.child.stderr.on('data',b=>options.log?.(safeError(b.toString())));
    this.child.on('error',e=>this.fail(e));
    this.child.on('exit',code=>this.fail(new Error('Hashstash client exited ('+code+')')));
    this.child.stdin.on('error',e=>this.fail(e));
    readline.createInterface({input:this.child.stdout}).on('line',line=>{
      let message; try {message=JSON.parse(line);} catch {return;}
      const p=this.pending.get(message.id); if(!p)return;
      this.pending.delete(message.id); clearTimeout(p.timer);
      if(message.error)p.reject(new Error(message.error.message));
      else p.resolve(message.result);
    });
    this.ready=this.request('initialize',{protocolVersion:'2025-06-18',capabilities:{},
      clientInfo:{name:options.name||'hashstash-vscode',version:'0.1.0'}});
    this.ready.catch(()=>{});
  }
  fail(error) {
    this.closed=true;
    for(const p of this.pending.values()){clearTimeout(p.timer);p.reject(error);}
    this.pending.clear();
  }
  request(method,params={},timeout=60000) {
    if(this.closed)return Promise.reject(new Error('Hashstash client is disconnected'));
    return new Promise((resolve,reject)=>{
      const id=++this.id;
      const timer=timeout ? setTimeout(()=>{this.pending.delete(id);reject(new Error(method+' timed out'));},timeout) : undefined;
      timer?.unref?.(); this.pending.set(id,{resolve,reject,timer});
      this.child.stdin.write(JSON.stringify({jsonrpc:'2.0',id,method,params})+'\n',e=>{
        if(e){clearTimeout(timer);this.pending.delete(id);reject(e);}
      });
    });
  }
  async call(name,args={}) {
    return tracedCall(this.log,name,async trace=>{
      await this.ready;
      return decode(await this.request('tools/call',{name,arguments:args,_meta:{'hashstash/trace':trace}},
        name==='hs_verify'||name==='hs_push'?0:70000));
    });
  }
  dispose() {this.fail(new Error('Hashstash connection closed'));this.child.stdin.end();this.child.kill();}
}
function decode(result) {
  const text=(result.content||[]).filter(x=>x.type==='text').map(x=>x.text).join('\n');
  if(result.isError)throw new Error(text);
  try{return JSON.parse(text);}catch{throw new Error('Invalid Hashstash response: '+text.slice(0,160));}
}
class HttpClient {
  constructor(url,credentials={},options={}) {
    this.log=options.log;
    const parsed=new URL(url);
    if(!['http:','https:'].includes(parsed.protocol)||parsed.username||parsed.password)
      throw new Error('Use an HTTP(S) endpoint without embedded credentials');
    this.url=parsed.href;this.credentials=credentials;this.id=0;this.agent='vscode-browser-'+randomUUID();
  }
  async call(name,args={}) {
    return tracedCall(this.log,name,async trace=>{
    const headers={'Content-Type':'application/json','Accept':'application/json','X-HS-Agent':this.agent,'X-HS-Trace':trace};
    if(this.credentials.token)headers.Authorization='Bearer '+this.credentials.token;
    if(this.credentials.key)headers['X-HS-Key']=this.credentials.key;
    const response=await fetch(this.url,{method:'POST',headers,
      body:JSON.stringify({jsonrpc:'2.0',id:++this.id,method:'tools/call',params:{name,arguments:args}}),
      signal:AbortSignal.timeout(70000)});
    if(!response.ok)throw new Error('Hashstash server returned HTTP '+response.status);
    const message=await response.json();
    if(message.error)throw new Error(message.error.message);
    return decode(message.result);
    });
  }
  dispose(){}
}
function regionText(document,target) {
  if(!target)return document.code;
  const region=document.regions.find(r=>r.target===target);
  if(!region)return '';
  return Buffer.from(document.code,'utf8').subarray(region.start_byte,region.end_byte).toString('utf8');
}
function foldingRegions(document) {
  const seen=new Set();
  return document.regions.map(r=>({start:r.start_line,end:r.end_line-(r.end_character===0?1:0)}))
    .filter(r=>r.end>r.start && !seen.has(r.start) && seen.add(r.start));
}
module.exports={LocalClient,HttpClient,decode,regionText,foldingRegions,safeError,tracedCall};
