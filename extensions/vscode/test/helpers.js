'use strict';
const fs=require('node:fs/promises'),os=require('node:os'),path=require('node:path');
const {execFileSync,spawn}=require('node:child_process'),readline=require('node:readline');
const {LocalClient,decode}=require('../src/client');
const hs=process.env.HS_TEST_BIN||path.resolve(__dirname,'../../../build',process.platform==='win32'?'hs.exe':'hs');
async function fixture() {
  const dir=await fs.mkdtemp(path.join(os.tmpdir(),'hashstash-editor-test-'));
  execFileSync(hs,['init','editor-test'],{cwd:dir,windowsHide:true});
  const client=new LocalClient(hs,dir,{agent:'fixture-owner'});
  await client.call('hs_add_def',{file:'calc.py',code:'def add(a, b):\n    return a + b\n',reason:'Create an isolated editor test'});
  await client.call('hs_commit',{message:'Editor test baseline'});
  return {dir,client,hs,async close(){
    client.dispose();
    await new Promise(r=>setTimeout(r,150));
    const actual=await fs.realpath(dir);
    if(path.dirname(actual).toLowerCase()!==(await fs.realpath(os.tmpdir())).toLowerCase()||
      !path.basename(actual).startsWith('hashstash-editor-test-'))throw new Error('Unexpected test cleanup path');
    await fs.rm(actual,{recursive:true,force:true,maxRetries:8,retryDelay:100});
  }};
}
class BridgeClient {
  constructor(store) {
    this.pending=new Map();this.id=0;
    const env={...process.env,ELECTRON_RUN_AS_NODE:"1"};
    this.child=spawn(process.execPath,[path.resolve(__dirname,'../src/mcp-bridge.js'),hs,store],
      {env,windowsHide:true,stdio:['pipe','pipe','pipe']});
    this.child.stderr.on('data',()=>{});
    this.child.stdin.on('error',()=>{});
    this.child.on('error',error=>{for(const p of this.pending.values())p.reject(error);});
    this.child.on('exit',()=>{for(const p of this.pending.values())p.reject(new Error('Bridge exited'));this.pending.clear();});
    readline.createInterface({input:this.child.stdout}).on('line',line=>{
      const message=JSON.parse(line),p=this.pending.get(message.id);if(!p)return;
      clearTimeout(p.timer);this.pending.delete(message.id);
      message.error?p.reject(new Error(message.error.message)):p.resolve(message.result);
    });
    this.ready=this.request('initialize',{protocolVersion:'2025-06-18',capabilities:{},clientInfo:{name:'Claude-test',version:'1'}});
  }
  request(method,params={}) {
    return new Promise((resolve,reject)=>{
      const id=++this.id,timer=setTimeout(()=>{this.pending.delete(id);reject(new Error('MCP bridge timed out'));},15000);
      timer.unref();this.pending.set(id,{resolve,reject,timer});
      this.child.stdin.write(JSON.stringify({jsonrpc:'2.0',id,method,params})+'\n');
    });
  }
  async call(name,args={}) {await this.ready;return decode(await this.request('tools/call',{name,arguments:args}));}
  dispose(){this.child.stdin.end();}
}
module.exports={fixture,BridgeClient,hs};
