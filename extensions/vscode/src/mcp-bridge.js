#!/usr/bin/env node
'use strict';
const {spawn}=require('node:child_process');
const {randomUUID}=require('node:crypto');
const readline=require('node:readline');
const [executable,store]=process.argv.slice(2);
if(!executable||!store){process.stderr.write('Usage: mcp-bridge <hs executable> <local store>\n');process.exit(2);}
let child,agent,initialId;
function start(message) {
  const name=String(message.params?.clientInfo?.name||'assistant').replace(/[^a-zA-Z0-9_-]/g,'-').slice(0,36);
  agent='vscode-'+name+'-'+randomUUID().slice(0,8);
  const env={...process.env,HS_AGENT:agent};delete env.ELECTRON_RUN_AS_NODE;
  child=spawn(executable,['mcp'],{cwd:store,env,windowsHide:true,stdio:['pipe','pipe','inherit']});
  child.on('error',e=>{process.stderr.write(e.message+'\n');process.exitCode=1;});
  child.stdin.on('error',()=>{});
  readline.createInterface({input:child.stdout}).on('line',line=>{
    try {
      const reply=JSON.parse(line);
      if(reply.id===initialId&&reply.result)reply.result.instructions=(reply.result.instructions||'')+
        '\nThis is the local Hashstash store shown in the editor. Edit only through Hashstash tools. '+
        'Check hs_queue and wait for hs_inbox lock_granted when another agent holds a region. '+
        'Use hs_commit with keep_locks=true for local checkpoints; run hs_verify locally before hs_push. '+
        'After finished verified work is pushed, hs_unlock all=true releases your checkouts. '+
        'The editor refreshes its source views from the store automatically.';
      process.stdout.write(JSON.stringify(reply)+'\n');
    } catch {process.stdout.write(line+'\n');}
  });
  child.on('exit',code=>{close();process.exitCode=code||0;process.stdin.destroy();});
}
const input=readline.createInterface({input:process.stdin});
input.on('line',line=>{
  if(!child){let message;try{message=JSON.parse(line);}catch{return;}
    if(message.method==='initialize')initialId=message.id;
    start(message);
  }
  child.stdin.write(line+'\n');
});
input.on('close',()=>child?.stdin.end());
// A checkout lasts a fixed time from when it is taken: there is nothing to keep alive here.
function close(){child?.kill();}
process.on('SIGTERM',close);process.on('SIGINT',close);
