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

test('the client program is found where the installers put it',()=>{
  const {findExecutable}=require('../src/client');
  const only=file=>candidate=>candidate===file;
  assert.equal(findExecutable('/custom/hs',{},'darwin',()=>false),'/custom/hs');
  assert.equal(findExecutable('hs',{PATH:'/usr/bin:/usr/local/bin'},'darwin',only('/usr/local/bin/hs')),'/usr/local/bin/hs');
  assert.equal(findExecutable('hs',{PATH:'/usr/bin'},'darwin',only('/opt/hashstash/bin/hs')),'/opt/hashstash/bin/hs');
  assert.equal(findExecutable('hs',{PATH:'/usr/bin',HOME:'/Users/me'},'linux',only('/Users/me/opt/hashstash/bin/hs')),'/Users/me/opt/hashstash/bin/hs');
  assert.equal(findExecutable('hs',{Path:'C:\\Windows',LOCALAPPDATA:'C:\\Users\\me\\AppData\\Local'},'win32',
    only('C:\\Users\\me\\AppData\\Local\\Programs\\hashstash\\bin\\hs.exe')),'C:\\Users\\me\\AppData\\Local\\Programs\\hashstash\\bin\\hs.exe');
  assert.equal(findExecutable('hs',{PATH:'/usr/bin'},'linux',()=>false),'hs');
  assert.equal(findExecutable('',{},'linux',()=>{throw new Error('unreadable');}),'hs');
});
test('a file layout becomes lines to pick from',()=>{
  const {layoutItems}=require('../src/client');
  const items=layoutItems({rows:[
    {block:'text:T1',type:'text',depth:0,lines:3,preview:'import os'},
    {block:'a.py:Greeter',type:'definition',kind:'class',name:'Greeter',depth:0,holds:2},
    {block:'a.py:Greeter.greet',type:'definition',kind:'method',name:'greet',depth:1,lines:1}]});
  assert.deepEqual(items.map(i=>i.label),['import os','class Greeter','  method greet']);
  assert.deepEqual(items.map(i=>i.description),['text · 3 lines','2 inside','1 line']);
  assert.equal(items[2].block,'a.py:Greeter.greet');
  assert.deepEqual(layoutItems({}),[]);
});
test('an update check is reported with the command and never run',()=>{
  const {updateSummary,hubBase}=require('../src/client');
  const mine={version:'0.2.0',build:'20261219.1200'};
  const newer=updateSummary(mine,{update_available:true,latest:{version:'0.3.0',build:'20270101.0000'},how:'curl -fsSL http://hub:7420/install.sh | sh'});
  assert.match(newer.message,/0\.2\.0.*newer client: 0\.3\.0.*Nothing is updated by itself/);
  assert.equal(newer.command,'curl -fsSL http://hub:7420/install.sh | sh');
  const same=updateSummary(mine,{update_available:false,note:'this is the build the hub hands out'});
  assert.match(same.message,/No update: this is the build/);assert.equal(same.command,'');
  assert.equal(updateSummary(mine).command,'');
  assert.equal(hubBase('http://hub.local:7420/project'),'http://hub.local:7420');
  assert.equal(hubBase('http://hub.local:7420/mcp/project'),'http://hub.local:7420');
  assert.equal(hubBase('file:///etc/passwd'),'');assert.equal(hubBase(''),'');
});
