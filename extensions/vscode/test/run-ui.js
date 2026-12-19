'use strict';
// Runs test/vscode.test.js inside a real VS Code extension host, in a window
// and profile of its own: it never touches the windows or settings you use.
//   VSCODE_EXECUTABLE=<Code executable> HS_TEST_BIN=<hs> node test/run-ui.js
const fs=require('node:fs/promises'),path=require('node:path'),os=require('node:os');
const {spawn}=require('node:child_process');
async function main() {
  const code=process.env.VSCODE_EXECUTABLE;
  if(!code)throw new Error('Set VSCODE_EXECUTABLE to the VS Code executable (Code.exe, or .../Contents/MacOS/Electron)');
  const directory=await fs.mkdtemp(path.join(os.tmpdir(),'hashstash-vscode-ui-'));
  await fs.mkdir(path.join(directory,'workspace'));
  await fs.mkdir(path.join(directory,'user','User'),{recursive:true});
  await fs.writeFile(path.join(directory,'user','User','settings.json'),JSON.stringify({
    'security.workspace.trust.enabled':false,'workbench.startupEditor':'none','window.restoreWindows':'none',
    'files.hotExit':'off','extensions.autoUpdate':false,'update.mode':'none','telemetry.telemetryLevel':'off'}));
  const result=path.join(directory,'result.json');
  const env={...process.env,HS_UI_RESULT:result};
  delete env.ELECTRON_RUN_AS_NODE;
  const child=spawn(code,[path.join(directory,'workspace'),'--new-window','--disable-updates','--skip-welcome',
    '--skip-release-notes','--disable-workspace-trust','--disable-gpu',
    '--user-data-dir',path.join(directory,'user'),'--extensions-dir',path.join(directory,'extensions'),
    '--extensionDevelopmentPath='+path.resolve(__dirname,'..'),
    '--extensionTestsPath='+path.join(__dirname,'vscode.test.js')],{env,windowsHide:true,stdio:['ignore','pipe','pipe']});
  let output='';
  child.stdout.on('data',b=>output+=b);child.stderr.on('data',b=>output+=b);
  const timer=setTimeout(()=>child.kill(),180000);
  const exit=await new Promise((resolve,reject)=>{child.on('error',reject);child.on('exit',resolve);});
  clearTimeout(timer);
  let outcome={passed:false,error:'the test host wrote no result'};
  try{outcome=JSON.parse(await fs.readFile(result,'utf8'));}catch{}
  console.log(JSON.stringify(outcome,null,2));
  if(exit!==0||!outcome.passed){console.log(output.split('\n').filter(l=>/rror|assert|fail/i.test(l)).slice(-30).join('\n'));process.exitCode=1;}
  await fs.rm(directory,{recursive:true,force:true,maxRetries:8,retryDelay:200}).catch(()=>{});
}
main().catch(e=>{console.error(e);process.exitCode=1;});
