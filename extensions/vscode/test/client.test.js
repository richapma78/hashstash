'use strict';
const test=require('node:test'),assert=require('node:assert/strict');
const {decode,regionText,foldingRegions}=require('../src/client');
test('tool errors remain errors and source text is decoded',()=>{
  assert.throws(()=>decode({isError:true,content:[{type:'text',text:'checkout held'}]}),/checkout held/);
  assert.deepEqual(decode({content:[{type:'text',text:'{"ok":true}'}]}),{ok:true});
});
test('region extraction uses byte boundaries for UTF-8 source',()=>{
  const code='// café 😀\nfunction f() {\n  return 1;\n}\n';
  const start=Buffer.byteLength('// café 😀\n');
  const doc={code,regions:[{target:'f',start_byte:start,end_byte:Buffer.byteLength(code)}]};
  assert.equal(regionText(doc,'f'),'function f() {\n  return 1;\n}\n');
});
test('folding leaves the following function visible',()=>{
  const ranges=foldingRegions({regions:[
    {start_line:0,end_line:3,end_character:0},
    {start_line:3,end_line:6,end_character:0},
    {start_line:6,end_line:6,end_character:12}]});
  assert.deepEqual(ranges,[{start:0,end:2},{start:3,end:5}]);
});

test('diagnostics correlate calls without logging arguments or credentials',async()=>{
  const {tracedCall,safeError}=require('../src/client');
  const lines=[];
  await assert.rejects(tracedCall(s=>lines.push(JSON.parse(s)),'hs_editor_save',async trace=>{
    assert.ok(trace);throw new Error('Bearer secret-token password=secret-password');
  }));
  assert.equal(lines.length,2);
  assert.equal(lines[0].trace_id,lines[1].trace_id);
  assert.equal(lines[1].outcome,'error');
  assert.equal(typeof lines[1].duration_ms,'number');
  assert.ok(!JSON.stringify(lines).includes('secret-token'));
  assert.ok(!JSON.stringify(lines).includes('secret-password'));
  assert.equal(safeError('https://user:pass@example.com'), 'https://<redacted>@example.com');
  assert.equal(await tracedCall(()=>{throw Error('logging unavailable');},'hs_state',async()=>7),7);
});
