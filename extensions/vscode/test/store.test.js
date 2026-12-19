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
    await assert.rejects(ai.call('hs_edit_def',{name:region.name,code:'def add(a, b):\n    return 0\n',reason:'No lock, no write'}),/missing argument: key/);
    const [held]=await ai.call('hs_lock',{names:[region.name]});
    assert.match(held.key,/^lk_/);assert.ok(held.expires_in_seconds>0);
    await assert.rejects(ai.call('hs_edit_def',{name:region.name,key:held.key,original:'def add(a, b):\n    return 0\n',
      code:'def add(a, b):\n    return a + b + 1\n',reason:'Based on text that is not stored'}),/is not the text stored now/);
    await ai.call('hs_edit_def',{name:region.name,key:held.key,original:held.original,code:'def add(a, b):\n    return a + b + 1\n',reason:'Check automatic editor refresh'});
    const after=await f.client.call('hs_read_file',{file:'calc.py'});
    assert.notEqual(after.hash,before.hash);assert.match(after.code,/a \+ b \+ 1/);
    await assert.rejects(fs.access(path.join(f.dir,'calc.py')));
    const baseline=await f.client.call('hs_read_file',{file:'calc.py',ref:'head'});
    assert.equal(regionText(baseline,region.target),'def add(a, b):\n    return a + b\n');
    const queue=await f.client.call('hs_editor_checkout',{file:'calc.py',target:region.target,action:'queue'});
    assert.equal(queue.kind,'lock');
    assert.equal(queue.wait.position,1);assert.match(queue.wait.run,/^hs delay --retest-in \d+/);
    const lists=await f.client.call('hs_queue',{target:region.target});
    assert.match(lists[0].holder,/vscode-Claude-test-/);
    assert.equal(lists[0].waiting[0].requester,'fixture-owner');
    await ai.call('hs_unlock',{all:true});
    assert.equal((await f.client.call('hs_queue',{target:region.target}))[0].holder,'fixture-owner');
  } finally {ai.dispose();await new Promise(r=>setTimeout(r,200));await f.close();}
});
test('a file is arranged by moving rows, and the client says what it is',async()=>{
  const f=await fixture();
  try {
    await f.client.call('hs_add_def',{file:'calc.py',code:'def sub(a, b):\n    return a - b\n',reason:'A second function to arrange'});
    const names=async()=>(await f.client.call('hs_layout',{file:'calc.py'})).rows.filter(r=>r.type==='definition').map(r=>r.name);
    assert.deepEqual(await names(),['add','sub']);
    const before=(await f.client.call('hs_read_file',{file:'calc.py'})).code;
    const sub=(await f.client.call('hs_layout',{file:'calc.py'})).rows.find(r=>r.name==='sub');
    const add=(await f.client.call('hs_layout',{file:'calc.py'})).rows.find(r=>r.name==='add');
    await f.client.call('hs_move',{blocks:[sub.block],before:add.block,reason:'Arrange the file in VS Code'});
    assert.deepEqual(await names(),['sub','add']);
    const after=(await f.client.call('hs_read_file',{file:'calc.py'})).code;
    assert.notEqual(after,before);assert.ok(after.indexOf('def sub')<after.indexOf('def add'));
    assert.match(after,/return a \+ b\n/);assert.match(after,/return a - b\n/);
    const version=await f.client.call('hs_version');
    assert.equal(version.program,'hs');assert.match(version.version,/^\d+\.\d+\.\d+$/);assert.equal(version.project,'editor-test');
    assert.ok(version.store_format>=7);
    // No hub behind this store: the check says so instead of guessing.
    await assert.rejects(f.client.call('hs_update_check',{}),/hub|remote|origin/i);
  } finally {await f.close();}
});
