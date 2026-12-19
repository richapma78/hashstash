'use strict';
const vscode=require('vscode'),assert=require('node:assert/strict'),fs=require('node:fs/promises'),path=require('node:path');
const {fixture,BridgeClient}=require('./helpers');
async function until(predicate,message) {
  for(let i=0;i<100;i++){if(await predicate())return;await new Promise(r=>setTimeout(r,100));}
  throw new Error(message);
}
async function run() {
  const f=await fixture(),ai=new BridgeClient(f.dir);let result={passed:false};
  try {
    const extension=vscode.extensions.getExtension('hashstash.hashstash-store');
    assert.ok(extension,'development extension loaded');
    const api=await extension.activate();
    await api.connectLocal(f.dir,f.hs);
    const source=await vscode.workspace.openTextDocument(api.documentUri('calc.py'));
    await vscode.window.showTextDocument(source);
    const initial=await api.read('calc.py'),r=initial.regions[0];
    const [held]=await ai.call('hs_lock',{names:[r.name]});
    await ai.call('hs_edit_def',{name:r.name,key:held.key,original:held.original,code:'def add(a, b):\n    return a + b + 1\n',reason:'AI updates local store'});
    await until(()=>source.getText().includes('a + b + 1'),'AI change did not appear in the source view');
    const folds=await vscode.commands.executeCommand('vscode.executeFoldingRangeProvider',source.uri);
    assert.ok(folds.some(f=>f.start===0&&f.end>=1),'stored definition folds');
    await ai.call('hs_unlock',{all:true});
    const current=await api.read('calc.py'),selection={connection:api.connection().id,file:'calc.py',region:current.regions[0]};
    const compared=await api.compareRegion(selection);
    assert.match((await vscode.workspace.openTextDocument(compared.left)).getText(),/return a \+ b\n/);
    assert.match((await vscode.workspace.openTextDocument(compared.right)).getText(),/return a \+ b \+ 1/);
    const draftUri=await api.editRegion(selection),draft=await vscode.workspace.openTextDocument(draftUri);
    const edit=new vscode.WorkspaceEdit();
    edit.replace(draftUri,new vscode.Range(draft.positionAt(0),draft.positionAt(draft.getText().length)),
      'def add(a, b):\n    return a + b + 2\n');
    assert.ok(await vscode.workspace.applyEdit(edit));
    assert.ok(await draft.save());
    await until(()=>source.getText().includes('a + b + 2'),'human save did not refresh source view');
    assert.match((await f.client.call('hs_read_file',{file:'calc.py'})).code,/a \+ b \+ 2/);
    await assert.rejects(fs.access(path.join(f.dir,'calc.py')));
    await ai.call('hs_editor_checkout',{file:'calc.py',target:r.target,action:'queue'});
    await api.refresh();
    const queue=api.queues().find(q=>q.target===r.target);
    assert.equal(queue.waiting.length,1);assert.match(queue.waiting[0].requester,/Claude-test/);
    assert.ok(api.mcpConfiguration().args.some(x=>x.endsWith('mcp-bridge.js')));
    // Arranging a file: a second function, then moved above the first. Only its place is written.
    await f.client.call('hs_add_def',{file:'calc.py',code:'def sub(a, b):\n    return a - b\n',reason:'A second function to arrange'});
    await api.refresh();
    const rows=(await api.layout('calc.py')).rows.filter(x=>x.type==='definition');
    assert.deepEqual(rows.map(x=>x.name),['add','sub']);
    await api.move([rows[1].block],{before:rows[0].block});
    assert.deepEqual((await api.layout('calc.py')).rows.filter(x=>x.type==='definition').map(x=>x.name),['sub','add']);
    await until(()=>source.getText().indexOf('def sub')>=0&&source.getText().indexOf('def sub')<source.getText().indexOf('def add'),
      'the moved function did not move in the source view');
    // This client: what it is, and that every new command is there.
    const version=await api.version();
    assert.equal(version.program,'hs');assert.match(version.version,/^\d+\.\d+\.\d+$/);
    assert.equal(await api.hubAddress(),'');
    const commands=await vscode.commands.getCommands(true);
    for(const name of ['showLayout','moveUp','moveDown','browse','openHelp','checkUpdate'])
      assert.ok(commands.includes('hashstash.'+name),'command hashstash.'+name+' is registered');
    assert.equal(extension.packageJSON.version,'0.2.0');
    // The store as a folder: served read-only on this machine (nothing is opened in the test).
    const shown=await api.browse(false);
    try {
      assert.match(shown.url,/^http:\/\/127\.0\.0\.1:\d+\//);
      const listing=await fetch(shown.url+'calc.py');
      assert.equal(listing.status,200);assert.match(await listing.text(),/def sub/);
      assert.equal((await fetch(shown.url+'calc.py',{method:'PUT',body:'x'})).status,403);
    } finally {
      require('node:child_process').execFileSync(f.hs,['browse',f.dir,'--stop'],{windowsHide:true});
    }
    if(process.env.HS_TEST_HUB) {
      await api.connectServer(process.env.HS_TEST_HUB);
      const remote=await vscode.workspace.openTextDocument(api.documentUri('src/ops/repo.cpp'));
      assert.match(remote.getText(),/namespace hs/);
    }
    result={passed:true,checks:['AI MCP refresh','fold ranges','per-function diff','guarded virtual save','waiting list','MCP discovery','file layout and move','version','read-only folder view',...(process.env.HS_TEST_HUB?['server source view']:[])]};
  } catch(e) {result={passed:false,error:String(e&&e.stack||e)};throw e;
  } finally {
    ai.dispose();
    await vscode.commands.executeCommand('workbench.action.closeAllEditors');
    if(process.env.HS_UI_RESULT)await fs.writeFile(process.env.HS_UI_RESULT,JSON.stringify(result,null,2));
    await new Promise(r=>setTimeout(r,200));
    // The extension closes its connection when the isolated test host exits.
  }
}
module.exports={run};
