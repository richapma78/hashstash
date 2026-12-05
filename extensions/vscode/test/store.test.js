'use strict';
const test=require('node:test'),assert=require('node:assert/strict'),fs=require('node:fs/promises'),path=require('node:path');
const {fixture,BridgeClient}=require('./helpers');
const {regionText}=require('../src/client');
test('AI MCP edits the store, exposes diffs and queues a different editor',async()=>{
  const f=await fixture(),ai=new BridgeClient(f.dir);
  try {
    const initialized=await ai.ready;
    assert.match(initialized.instructions,/Edit only through Hashstash tools/);
    const before=await f.client.call('hs_read_file',{file:'calc.py'});
    const region=before.regions[0];
    await ai.call('hs_edit_def',{name:region.name,base:region.hash,code:'def add(a, b):\n    return a + b + 1\n',reason:'Check automatic editor refresh'});
    const after=await f.client.call('hs_read_file',{file:'calc.py'});
    assert.notEqual(after.hash,before.hash);assert.match(after.code,/a \+ b \+ 1/);
    await assert.rejects(fs.access(path.join(f.dir,'calc.py')));
    const baseline=await f.client.call('hs_read_file',{file:'calc.py',ref:'head'});
    assert.equal(regionText(baseline,region.target),'def add(a, b):\n    return a + b\n');
    const queue=await f.client.call('hs_editor_checkout',{file:'calc.py',target:region.target,action:'queue'});
    assert.equal(queue.kind,'lock');
    const lists=await f.client.call('hs_queue',{target:region.target});
    assert.match(lists[0].holder,/vscode-Claude-test-/);
    assert.equal(lists[0].waiting[0].requester,'fixture-owner');
    await ai.call('hs_unlock',{all:true});
    assert.equal((await f.client.call('hs_queue',{target:region.target}))[0].holder,'fixture-owner');
  } finally {ai.dispose();await new Promise(r=>setTimeout(r,200));await f.close();}
});
