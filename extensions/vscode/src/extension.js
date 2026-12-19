'use strict';
const vscode=require('vscode');
const path=require('node:path');
const fs=require('node:fs/promises');
const {createHash,randomUUID}=require('node:crypto');
const {execFile}=require('node:child_process');
const {LocalClient,HttpClient,regionText,foldingRegions,safeError,findExecutable,layoutItems,updateSummary,hubBase,VERSION}=require('./client');
const MANUAL='https://github.com/richapma78/hashstash/blob/main/docs/MANUAL.md';

async function activate(context) {
  const connections=new Map(), drafts=new Map();
  const contentChanged=new vscode.EventEmitter(), treeChanged=new vscode.EventEmitter();
  const queueChanged=new vscode.EventEmitter(), lensesChanged=new vscode.EventEmitter();
  const mcpChanged=new vscode.EventEmitter(), draftChanged=new vscode.EventEmitter();
  const output=vscode.window.createOutputChannel('Hashstash',{log:true});
  let active, local, disposed=false;
  const log=e=>output.info(safeError(e instanceof Error?e.message:String(e)));
  const idFor=(type,address)=>createHash('sha256').update(type+':'+address).digest('hex').slice(0,16);
  const getConnection=uri=>{
    const c=connections.get(uri.authority);
    if(!c)throw new Error('Reconnect this Hashstash store to open its documents');
    return c;
  };
  const fileOf=uri=>uri.path.replace(/^\//,'');
  const uriFor=(c,file,params={})=>vscode.Uri.from({scheme:'hashstash',authority:c.id,path:'/'+file,
    query:new URLSearchParams(params).toString()});
  const requireLocal=()=>{
    if(!local)throw new Error('Connect a local Hashstash store for editing, building and testing');
    return local;
  };
  async function read(c,file,ref='work') {
    if(ref==='work'&&c.documents.has(file))return c.documents.get(file);
    const doc=await c.client.call('hs_read_file',{file,ref});
    if(ref==='work')c.documents.set(file,doc);
    if(doc.binary)throw new Error('This stored file is binary');
    return doc;
  }
  async function refresh(c=active,force=false) {
    if(!c||c.refreshing)return;
    c.refreshing=true;
    try {
      const state=await c.client.call('hs_state');
      if(force||state.namespace!==c.namespace) {
        const listing=await c.client.call('hs_files');
        const previous=new Map(c.files.map(f=>[f.path,f.hash]));
        c.files=listing.files;c.namespace=listing.namespace;
        for(const file of c.files)if(force||previous.get(file.path)!==file.hash)c.documents.delete(file.path);
        for(const doc of vscode.workspace.textDocuments) {
          if(doc.uri.scheme==='hashstash'&&doc.uri.authority===c.id&&!new URLSearchParams(doc.uri.query).has('ref')) {
            const next=c.files.find(f=>f.path===fileOf(doc.uri));
            if(force||next?.hash!==previous.get(fileOf(doc.uri)))contentChanged.fire(doc.uri);
          }
        }
        treeChanged.fire();
      }
      const queues=await c.client.call('hs_queue');
      if(JSON.stringify(queues)!==JSON.stringify(c.queues)) {
        c.queues=queues;queueChanged.fire();lensesChanged.fire();
      }
      c.lastError='';
    } catch(e) {if(c.lastError!==e.message){log(e);c.lastError=e.message;}}
    finally {c.refreshing=false;}
  }
  async function connectLocal(store,executable) {
    if(!vscode.workspace.isTrusted)throw new Error('Trust this workspace before starting Hashstash');
    await fs.access(path.join(store,'.hs','store.db'));
    executable ||= findExecutable(vscode.workspace.getConfiguration('hashstash').get('executable','hs'));
    const id=idFor('local',path.resolve(store));
    let c=connections.get(id);
    if(!c) {
      const client=new LocalClient(executable,store,{agent:'vscode-editor-'+context.globalState.get('agent',randomUUID()),log});
      await client.ready;await client.call('hs_state');
      c={id,type:'local',store,executable,client,files:[],documents:new Map(),queues:[]};
      connections.set(id,c);
    }
    active=local=c;
    await context.workspaceState.update('local',{store,executable});
    await refresh(c,true);mcpChanged.fire();treeChanged.fire();queueChanged.fire();
    return c.id;
  }
  async function connectServer(url,credentials) {
    credentials ||= JSON.parse(await context.secrets.get('server:'+url)||'{}');
    const id=idFor('server',url);
    let c=connections.get(id);
    if(!c) {
      const client=new HttpClient(url,credentials,{log});
      await client.call('hs_state');
      c={id,type:'server',url,client,files:[],documents:new Map(),queues:[]};connections.set(id,c);
    }
    active=c;await refresh(c,true);treeChanged.fire();queueChanged.fire();return c.id;
  }
  const contentProvider={
    onDidChange:contentChanged.event,
    async provideTextDocumentContent(uri) {
      const c=getConnection(uri), params=new URLSearchParams(uri.query);
      try {return regionText(await read(c,fileOf(uri),params.get('ref')||'work'),params.get('target'));}
      catch(e) {if(params.has('target')&&/no stored file|history is shorter/.test(e.message))return '';throw e;}
    }
  };
  function node(c,file,directory) {
    return {connection:c.id,path:file,directory};
  }
  const filesProvider={
    onDidChangeTreeData:treeChanged.event,
    getTreeItem(item) {
      const c=connections.get(item.connection);
      const tree=new vscode.TreeItem(path.posix.basename(item.path),
        item.directory?vscode.TreeItemCollapsibleState.Collapsed:vscode.TreeItemCollapsibleState.None);
      tree.resourceUri=uriFor(c,item.path);
      tree.contextValue=item.directory?'hashstashFolder':'hashstashFile';
      tree.tooltip=(c.type==='local'?'Local store: ':'Server store: ')+item.path;
      if(!item.directory)tree.command={command:'vscode.open',title:'Open Stored Source',arguments:[tree.resourceUri]};
      return tree;
    },
    getChildren(item) {
      const c=item?connections.get(item.connection):active;
      if(!c)return [];
      const prefix=item?item.path+'/':'', items=new Map();
      for(const f of c.files) {
        if(!f.path.startsWith(prefix))continue;
        const rest=f.path.slice(prefix.length), slash=rest.indexOf('/');
        const file=prefix+(slash<0?rest:rest.slice(0,slash));
        items.set(file,node(c,file,slash>=0));
      }
      return [...items.values()].sort((a,b)=>Number(b.directory)-Number(a.directory)||a.path.localeCompare(b.path));
    }
  };
  const queueProvider={
    onDidChangeTreeData:queueChanged.event,
    getTreeItem(item) {
      if(item.waiting) {
        const label=item.name+' — '+(item.holder||'available');
        const tree=new vscode.TreeItem(label,item.waiting.length?vscode.TreeItemCollapsibleState.Expanded:vscode.TreeItemCollapsibleState.None);
        tree.description=item.waiting.length+' waiting';tree.tooltip=item.work||item.holder;return tree;
      }
      const tree=new vscode.TreeItem('#'+item.position+' '+item.requester);
      tree.description=[item.requester_work,item.kind==='lock'?'edit next':'change request'].filter(Boolean).join(' · ');
      tree.tooltip=item.text||'Waiting for checkout';return tree;
    },
    getChildren(item) {return item?item.waiting||[]:active?.queues||[];}
  };
  function selectedRegion(argument) {
    if(argument?.connection&&argument?.region)return Promise.resolve(argument);
    const editor=vscode.window.activeTextEditor;
    if(!editor||editor.document.uri.scheme!=='hashstash')throw new Error('Open a Hashstash source view and place the cursor in a region');
    const c=getConnection(editor.document.uri),file=fileOf(editor.document.uri),line=editor.selection.active.line;
    return read(c,file).then(doc=>{
      const candidates=doc.regions.filter(r=>r.start_line<=line&&r.end_line>=line)
        .sort((a,b)=>(a.end_byte-a.start_byte)-(b.end_byte-b.start_byte));
      if(!candidates.length)throw new Error('Select a stored function, class or fragment');
      return {connection:c.id,file,region:candidates[0]};
    });
  }
  function editable(selection) {
    const c=connections.get(selection.connection);
    if(c.type!=='local')throw new Error('Connect the local store to edit and verify this code before pushing');
    return c;
  }
  async function rememberDrafts() {
    await context.workspaceState.update('drafts',[...drafts].map(([uri,d])=>[uri,{
      connection:d.connection,file:d.file,target:d.target,base:d.base,namespace:d.namespace,name:d.name}]));
  }
  async function draftData(uri) {
    const d=drafts.get(uri.toString());
    if(!d)throw vscode.FileSystemError.FileNotFound(uri);
    if(d.code===undefined) {
      // A draft from an earlier session: the region as stored now. If it is no longer the version
      // the draft was opened on, a save from here could write over someone's change, so it is refused.
      const c=connections.get(d.connection);
      if(!c)throw vscode.FileSystemError.Unavailable('Reconnect the Hashstash store this draft belongs to');
      const doc=await read(c,d.file),region=doc.regions.find(r=>r.target===d.target);
      if(!region)throw vscode.FileSystemError.FileNotFound(uri);
      d.code=regionText(doc,d.target);d.stale=region.hash!==d.base;
    }
    // What the edit is based on: the stored text when the region was opened (or last saved).
    if(d.original===undefined)d.original=d.code;
    return d;
  }
  const draftProvider={
    onDidChangeFile:draftChanged.event,
    watch(){return new vscode.Disposable(()=>{});},
    async stat(uri){const d=await draftData(uri);return {type:vscode.FileType.File,ctime:0,mtime:d.mtime||0,size:Buffer.byteLength(d.code)};},
    async readFile(uri){return Buffer.from((await draftData(uri)).code,'utf8');},
    async writeFile(uri,bytes) {
      const d=await draftData(uri),c=connections.get(d.connection);
      const code=Buffer.from(bytes).toString('utf8');
      if(d.stale)throw new Error(d.name+' was changed in the store since this draft was opened. Close it and choose Edit Stored Region again, then put your change into the current text.');
      // A save is a write under the lock: its key (taking the lock again gives the key of the
      // hold as it is now) and the text this edit is based on. The store refuses it if another
      // agent holds the lock, or if the stored text is no longer that text: then it changed
      // without this editor, and the two versions have to be merged rather than one written
      // over the other.
      const held=await c.client.call('hs_editor_checkout',{file:d.file,target:d.target,action:'acquire'});
      try {
        await c.client.call('hs_editor_save',{file:d.file,target:d.target,key:held.key,original:d.original,
          code,reason:'Edit '+d.name+' in VS Code'});
      } catch(e) {
        if(/is not the text stored now/.test(e.message))
          throw new Error(d.name+' was changed in the store since you opened it, so this save would overwrite that '+
            'change. Compare it with the stored version, merge the two here, then reopen the region to save. '+e.message);
        throw e;
      }
      if(held.waiting>0)vscode.window.showWarningMessage(held.waiting+' other agent(s) are waiting for '+d.name+
        ': the checkout runs out at '+held.until+' and is not extended. Commit before then.');
      c.documents.delete(d.file);
      const doc=await read(c,d.file),region=doc.regions.find(r=>r.target===d.target);
      if(!region)throw new Error('Saved region changed identity; reopen it from the source view');
      d.base=region.hash;d.namespace=doc.namespace;d.name=region.name;d.code=regionText(doc,d.target);d.original=d.code;d.mtime=Date.now();
      await rememberDrafts();await refresh(c,true);
      draftChanged.fire([{type:vscode.FileChangeType.Changed,uri}]);
    },
    readDirectory(){return [];},
    createDirectory(){throw vscode.FileSystemError.NoPermissions('Create definitions through Hashstash');},
    delete(){throw vscode.FileSystemError.NoPermissions('Delete definitions through Hashstash');},
    rename(){throw vscode.FileSystemError.NoPermissions('Rename definitions through Hashstash');}
  };
  async function editRegion(argument) {
    const s=await selectedRegion(argument),c=editable(s);
    const held=await c.client.call('hs_editor_checkout',{file:s.file,target:s.region.target,action:'acquire'});
    c.documents.delete(s.file);
    const doc=await read(c,s.file),region=doc.regions.find(r=>r.target===s.region.target);
    if(!region)throw new Error('Region moved; refresh and select it again');
    if(held.waiting>0)vscode.window.showWarningMessage(held.waiting+' other agent(s) are waiting for '+region.label+
      ': your checkout runs out at '+held.until+' and is not extended.');
    const uri=vscode.Uri.from({scheme:'hashstash-edit',authority:c.id,
      path:'/'+region.target+path.posix.extname(s.file)});
    if(!drafts.has(uri.toString())) {
      const text=regionText(doc,region.target);
      drafts.set(uri.toString(),{connection:c.id,file:s.file,target:region.target,base:region.hash,
        namespace:doc.namespace,name:region.name,code:text,original:text,mtime:Date.now()});
      await rememberDrafts();
    }
    const document=await vscode.workspace.openTextDocument(uri);
    await vscode.window.showTextDocument(document,{preview:false});
    await refresh(c);return uri;
  }
  async function compareRegion(argument) {
    const s=await selectedRegion(argument),c=connections.get(s.connection);
    const current=await read(c,s.file);
    let baseline,ref='head';
    try {
      baseline=await read(c,s.file,ref);
      if(baseline.regions.find(r=>r.target===s.region.target)?.hash===s.region.hash) {
        ref='head~1';baseline=await read(c,s.file,ref);
      }
    } catch(e) {if(!/no stored file|history is shorter/.test(e.message))throw e;}
    const left=uriFor(c,s.file,{target:s.region.target,ref:baseline?.namespace||ref});
    // The right side is the working state as it is now: read as such, it follows further changes.
    const right=uriFor(c,s.file,{target:s.region.target});
    await vscode.commands.executeCommand('vscode.diff',left,right,s.region.label+' — stored changes',{preview:false});
    return {left,right};
  }
  async function checkoutAction(action,argument) {
    const s=await selectedRegion(argument),c=editable(s);
    const result=await c.client.call('hs_editor_checkout',{file:s.file,target:s.region.target,action});
    await refresh(c);
    if(action==='queue')vscode.window.showInformationMessage('Queued for '+s.region.label+
      (result.wait?': position '+result.wait.position+'. Look again in '+result.wait.retest_in_seconds+' seconds; at most '+result.wait.estimated_wait_seconds+' seconds in all (a checkout is never extended).':'.')+
      ' The Checkouts view shows your position.');
    return result;
  }
  function mcpConfiguration() {
    const c=requireLocal();
    return {command:process.execPath,args:[context.asAbsolutePath('src/mcp-bridge.js'),c.executable,c.store],
      env:{ELECTRON_RUN_AS_NODE:'1'}};
  }
  async function runLocal(tool,args={}) {
    const c=requireLocal();
    const result=await vscode.window.withProgress({location:vscode.ProgressLocation.Notification,title:'Hashstash: '+tool.slice(3)},
      ()=>c.client.call(tool,args));
    await refresh(c,true);return result;
  }
  // ---- arranging a file: its rows in order, and moving them ----
  function currentFile(argument) {
    if(argument?.connection&&argument?.path&&!argument.directory)return {c:connections.get(argument.connection),file:argument.path};
    if(argument?.connection&&argument?.file)return {c:connections.get(argument.connection),file:argument.file};
    const editor=vscode.window.activeTextEditor;
    if(!editor||editor.document.uri.scheme!=='hashstash')throw new Error('Open a file from Hashstash Source first');
    return {c:getConnection(editor.document.uri),file:fileOf(editor.document.uri)};
  }
  async function layout(file,c=active) {
    if(!c)throw new Error('Connect a Hashstash store first');
    return c.client.call('hs_layout',{file});
  }
  // Moving writes only where blocks stand, never their text, so it needs no checkout of the
  // blocks. Each move is made under the layout lock of its file: the store takes it for the
  // one call and lets it go. While another agent is arranging the file (or has it whole)
  // nothing moves, and the store puts this editor in the queue.
  async function move(blocks,where,c=requireLocal()) {
    if(c.type!=='local')throw new Error('Connect the local store to arrange a file');
    const result=await c.client.call('hs_move',{blocks,...where,reason:'Arrange the file in VS Code'});
    await refresh(c,true);
    if(result.queued)vscode.window.showWarningMessage('Not moved: the layout of '+(result.file||'this file')+' is locked by '+
      result.locked_by+'. You are in the queue (position '+result.position+'); try again in about '+result.retest_in_seconds+' seconds.');
    return result;
  }
  async function reveal(c,file,row) {
    const document=await vscode.workspace.openTextDocument(uriFor(c,file));
    const editor=await vscode.window.showTextDocument(document,{preview:false});
    const region=(await read(c,file)).regions.find(r=>r.name===row.block||r.label===row.name);
    if(region) {
      const at=new vscode.Position(region.start_line,0);
      editor.selection=new vscode.Selection(at,at);
      editor.revealRange(new vscode.Range(at,at),vscode.TextEditorRevealType.AtTop);
    }
  }
  async function showLayout(argument) {
    const {c,file}=currentFile(argument);
    for(;;) {
      const items=layoutItems(await layout(file,c));
      if(!items.length){vscode.window.showInformationMessage(file+' has no rows');return;}
      const row=await vscode.window.showQuickPick(items,{title:'Layout of '+file,matchOnDescription:true,
        placeHolder:'The rows of this file in order: pick one to go to it or to move it'});
      if(!row)return;
      const actions=[{label:'Go to it',run:'go'}];
      if(c.type==='local')actions.push({label:'Move up one row',run:{up:1}},{label:'Move down one row',run:{down:1}},
        {label:'Move before…',run:'before'},{label:'Move after…',run:'after'});
      const action=await vscode.window.showQuickPick(actions,{title:row.label.trim()});
      if(!action)continue;
      if(action.run==='go'){await reveal(c,file,row);return;}
      let where=action.run;
      if(typeof where==='string') {
        const other=await vscode.window.showQuickPick(items.filter(i=>i.block!==row.block),
          {title:'Move '+row.label.trim()+' '+where+' which row?'});
        if(!other)continue;
        where={[where]:other.block};
      }
      await move([row.block],where,c);
    }
  }
  async function moveRegion(where,argument) {
    const s=await selectedRegion(argument),c=editable(s);
    return move([s.region.name],where,c);
  }
  // ---- this client: its version, its hub, the help, the file manager ----
  async function version(c=local||active) {
    if(!c)throw new Error('Connect a Hashstash store first');
    try{return await c.client.call('hs_version');}
    catch(e) {
      if(/unknown tool|no such tool|not found/i.test(e.message))
        throw new Error('This hs client is older than 0.2.0 and cannot say its version. Install the current one from your hub (its Help > Downloads page).');
      throw e;
    }
  }
  async function hubAddress(c=local||active) {
    if(!c)return '';
    if(c.type==='server')return hubBase(c.url);
    try{return hubBase((await version(c)).hub||'');}catch{return '';}
  }
  async function checkUpdate() {
    const c=local||active,mine=await version(c);
    if(c.type==='server') {
      // A hub answered, not a client: say what it runs. Comparing needs the local client.
      const message='The hub runs hshub '+mine.version+' (build '+mine.build+'). Connect a local store to compare your own client with it.';
      vscode.window.showInformationMessage(message);
      return {version:mine,summary:{message,command:''}};
    }
    let update;
    try{update=await c.client.call('hs_update_check',{});}
    catch(e){update={update_available:false,note:e.message};}
    const summary=updateSummary(mine,update);
    if(summary.command) {
      const picked=await vscode.window.showInformationMessage(summary.message,'Copy Install Command');
      if(picked)await vscode.env.clipboard.writeText(summary.command);
    } else vscode.window.showInformationMessage(summary.message);
    return {version:mine,update,summary};
  }
  async function openHelp() {
    const hub=await hubAddress();
    const address=hub?hub+'/ui/help':MANUAL;
    await vscode.env.openExternal(vscode.Uri.parse(address));
    return address;
  }
  // Shows the store in Explorer / Finder as a read-only folder (hs browse).
  function browse(open=true) {
    const c=requireLocal();
    return new Promise((resolve,reject)=>execFile(c.executable,['browse',c.store,'--json',...(open?[]:['--no-open'])],
      {windowsHide:true,timeout:30000},(error,stdout,stderr)=>{
        if(error)return reject(new Error(safeError((stderr||stdout||error.message).toString().trim())));
        try{resolve(JSON.parse(stdout));}catch{reject(new Error('hs browse gave no answer; this hs client may be older than 0.2.0'));}
      }));
  }
  const register=(name,fn)=>context.subscriptions.push(vscode.commands.registerCommand('hashstash.'+name,
    async(...args)=>{try{return await fn(...args);}catch(e){log(e);vscode.window.showErrorMessage(e.message);throw e;}}));
  register('connectLocal',async()=>{
    const picked=await vscode.window.showOpenDialog({canSelectFiles:false,canSelectFolders:true,canSelectMany:false,openLabel:'Connect Hashstash Store'});
    if(picked)await connectLocal(picked[0].fsPath);
  });
  register('connectServer',async()=>{
    const url=await vscode.window.showInputBox({title:'Hashstash server MCP endpoint',placeHolder:'http://localhost:7420/mcp/project'});
    if(url)await connectServer(url);
  });
  register('setServerToken',async()=>{
    const url=active?.type==='server'?active.url:await vscode.window.showInputBox({title:'Hashstash server MCP endpoint',placeHolder:'http://localhost:7420/mcp/project'});
    if(!url)return;
    const token=await vscode.window.showInputBox({title:'Hub token (leave empty if unused)',password:true});
    if(token===undefined)return;
    const key=await vscode.window.showInputBox({title:'Access key (leave empty if unused)',password:true});
    if(key===undefined)return;
    await context.secrets.store('server:'+url,JSON.stringify({token,key}));
    if(active?.type==='server'&&active.url===url){active.client.credentials={token,key};await refresh(active,true);}
    else await connectServer(url,{token,key});
  });
  register('showLogs',async()=>{output.show();const c=local||active;if(c){const d=await c.client.call('hs_diagnostics',{limit:100});output.info(JSON.stringify(d,null,2));}});
  register('refresh',()=>refresh(active,true));
  register('editRegion',editRegion);
  register('compareRegion',compareRegion);
  register('queueRegion',s=>checkoutAction('queue',s));
  register('releaseRegion',s=>checkoutAction('release',s));
  register('verify',async()=>{
    const result=await runLocal('hs_verify');
    vscode.window.showInformationMessage('Verification '+result.status+' ('+(result.tests_run?.length||0)+' tests)');
    return result;
  });
  register('commit',async()=>{
    const message=await vscode.window.showInputBox({title:'Describe the local commit'});
    if(message) return runLocal('hs_commit',{message,keep_locks:true});
  });
  register('push',()=>runLocal('hs_push'));
  register('releaseAll',()=>runLocal('hs_unlock',{all:true}));
  register('showLayout',showLayout);
  register('moveUp',s=>moveRegion({up:1},s));
  register('moveDown',s=>moveRegion({down:1},s));
  register('checkUpdate',checkUpdate);
  register('openHelp',openHelp);
  register('browse',async()=>{
    const shown=await browse();
    if(shown.note)vscode.window.showWarningMessage(shown.note);
    else if(!shown.opened)vscode.window.showInformationMessage('The store is served read-only at '+shown.url);
    return shown;
  });
  register('copyMcp',async()=>{
    const config={mcpServers:{hashstash:mcpConfiguration()}};
    await vscode.env.clipboard.writeText(JSON.stringify(config,null,2));
    vscode.window.showInformationMessage('Hashstash MCP configuration copied. Add it to your assistant MCP settings.');
    return config;
  });
  context.subscriptions.push(
    output,contentChanged,treeChanged,queueChanged,lensesChanged,mcpChanged,draftChanged,
    vscode.workspace.registerTextDocumentContentProvider('hashstash',contentProvider),
    vscode.workspace.registerFileSystemProvider('hashstash-edit',draftProvider,{isCaseSensitive:true}),
    vscode.window.registerTreeDataProvider('hashstash.files',filesProvider),
    vscode.window.registerTreeDataProvider('hashstash.queue',queueProvider),
    vscode.languages.registerFoldingRangeProvider({scheme:'hashstash'},{
      async provideFoldingRanges(doc) {
        if(new URLSearchParams(doc.uri.query).has('target'))return [];
        return foldingRegions(await read(getConnection(doc.uri),fileOf(doc.uri)))
          .map(r=>new vscode.FoldingRange(r.start,r.end,vscode.FoldingRangeKind.Region));
      }
    }),
    vscode.languages.registerDocumentSymbolProvider({scheme:'hashstash'},{
      async provideDocumentSymbols(doc) {
        if(new URLSearchParams(doc.uri.query).has('target'))return [];
        return (await read(getConnection(doc.uri),fileOf(doc.uri))).regions.map(r=>{
          const range=new vscode.Range(r.start_line,r.start_character,r.end_line,r.end_character);
          return new vscode.DocumentSymbol(r.label,r.kind,
            r.kind==='class'||r.kind==='struct'?vscode.SymbolKind.Class:vscode.SymbolKind.Function,range,
            new vscode.Range(r.start_line,r.start_character,r.start_line,r.start_character));
        });
      }
    }),
    vscode.languages.registerCodeLensProvider({scheme:'hashstash'},{
      onDidChangeCodeLenses:lensesChanged.event,
      async provideCodeLenses(doc) {
        if(new URLSearchParams(doc.uri.query).has('target'))return [];
        const c=getConnection(doc.uri),file=fileOf(doc.uri),data=await read(c,file),lenses=[];
        for(const region of data.regions) {
          const range=new vscode.Range(region.start_line,0,region.start_line,0);
          const selection={connection:c.id,file,region},queue=c.queues.find(q=>q.target===region.target);
          const status=queue?.holder?'Held by '+queue.holder:'Available';
          lenses.push(new vscode.CodeLens(range,{title:status+(queue?.waiting.length?' · '+queue.waiting.length+' waiting':''),command:'hashstash.refresh'}));
          lenses.push(new vscode.CodeLens(range,{title:'Compare changes',command:'hashstash.compareRegion',arguments:[selection]}));
          if(c.type==='local')for(const [title,command] of [['Edit region','editRegion'],['Queue','queueRegion'],['Release','releaseRegion']])
            lenses.push(new vscode.CodeLens(range,{title,command:'hashstash.'+command,arguments:[selection]}));
        }
        return lenses;
      }
    })
  );
  if(vscode.lm?.registerMcpServerDefinitionProvider)context.subscriptions.push(
    vscode.lm.registerMcpServerDefinitionProvider('hashstash.local',{
      onDidChangeMcpServerDefinitions:mcpChanged.event,
      provideMcpServerDefinitions() {
        if(!local||!vscode.workspace.isTrusted)return [];
        const c=mcpConfiguration();
        return [new vscode.McpStdioServerDefinition('Hashstash '+path.basename(local.store),c.command,c.args,c.env,VERSION)];
      }
    }));
  const interval=setInterval(()=>{for(const c of connections.values())void refresh(c);},
    Math.max(1000,vscode.workspace.getConfiguration('hashstash').get('refreshInterval',2000)));
  context.subscriptions.push(new vscode.Disposable(()=>{
    disposed=true;clearInterval(interval);for(const c of connections.values())c.client.dispose();
  }));
  const remembered=context.workspaceState.get('local');
  if(vscode.workspace.isTrusted) {
    if(remembered)try{await connectLocal(remembered.store,remembered.executable);}catch(e){log(e);}
    else for(const folder of vscode.workspace.workspaceFolders||[])if(folder.uri.scheme==='file') {
      try {await fs.access(path.join(folder.uri.fsPath,'.hs','store.db'));await connectLocal(folder.uri.fsPath);break;}catch(e){log(e);}
    }
  }
  for(const [uri,metadata] of context.workspaceState.get('drafts',[]))drafts.set(uri,metadata);
  return {connectLocal,connectServer,refresh,editRegion,compareRegion,mcpConfiguration,layout,move,version,checkUpdate,hubAddress,browse,
    documentUri:(file)=>uriFor(active,file),connection:()=>active,
    read:(file,ref)=>read(active,file,ref),queues:()=>active?.queues,
    ready:()=>!disposed};
}
module.exports={activate};
