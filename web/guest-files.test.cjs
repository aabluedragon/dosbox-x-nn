const {test}=require('node:test');const assert=require('node:assert/strict');require('./guest-files.js');
test('sparse images do not allocate their full size, and preserve page boundaries',()=>{const f=new GuestFile();f.truncate(2*1024**3);assert.equal(f.dirty.size,0);const data=Uint8Array.of(9,8,7,6);f.write(data,0,4,65534);const out=new Uint8Array(8);assert.equal(f.read(out,0,8,65532),8);assert.deepEqual([...out],[0,0,9,8,7,6,0,0]);assert.equal(f.dirty.size,2);});
test('shrink and regrow never expose discarded bytes',()=>{const f=new GuestFile();const data=new Uint8Array(70000).fill(42);f.write(data,0,data.length,0);f.truncate(65535);f.truncate(70000);const out=new Uint8Array(5);f.read(out,0,5,65533);assert.deepEqual([...out],[42,42,0,0,0]);});
test('EOF and truncate to zero behave as normal files',()=>{const f=new GuestFile();f.write(Uint8Array.of(1,2),0,2,0);assert.equal(f.read(new Uint8Array(8),0,8,5),0);f.truncate(0);assert.equal(f.size,0);assert.equal(f.dirty.size,0);});
// A synchronous FileReader model allows the same paging logic to run in Node.
global.FileReaderSync=class {readAsArrayBuffer(bytes){return bytes.slice().buffer;}};
function backing(bytes){return {size:bytes.length,slice:(start,end)=>bytes.slice(start,end)};}
test('truncate then extend masks immutable backing bytes',()=>{const f=new GuestFile(backing(new Uint8Array(70000).fill(9)));f.truncate(0);f.write(Uint8Array.of(42),0,1,65540);const out=new Uint8Array(65541);f.read(out,0,out.length,0);assert.ok(out.subarray(0,65540).every(v=>v===0));assert.equal(out[65540],42);assert.equal(f.baseSize,0);});
test('committed snapshots replace the old File and release dirty pages',()=>{const f=new GuestFile(backing(Uint8Array.of(1,2)));f.write(Uint8Array.of(3),0,1,0);f.rebase(backing(Uint8Array.of(3,2)));assert.equal(f.changed,false);assert.equal(f.dirty.size,0);const out=new Uint8Array(2);f.read(out,0,2,0);assert.deepEqual([...out],[3,2]);});
test('the read cache is bounded across all disk images',()=>{const bytes=new Uint8Array(129*65536).fill(7),a=new GuestFile(backing(bytes)),b=new GuestFile(backing(bytes));const out=new Uint8Array(1);for(let i=0;i<129;i++){a.read(out,0,1,i*65536);b.read(out,0,1,i*65536);}assert.ok(a.cache.size+b.cache.size<=128);assert.equal(out[0],7);});
function mockFs(){
 const DIR=1,FILE=2,root={mode:DIR,contents:{}};
 const ops={
  getattr:n=>({size:0}),setattr(){},
  mknod(parent,name,mode){const n={parent,name,mode,node_ops:ops,...(mode===DIR?{contents:{}}:{})};parent.contents[name]=n;return n;},
  unlink(parent,name){delete parent.contents[name];},rmdir(parent,name){delete parent.contents[name];},
  rename(n,parent,name){delete n.parent.contents[n.name];parent.contents[name]=n;n.parent=parent;n.name=name;}
 };root.node_ops=ops;
 const FS={isDir:m=>m===DIR,isFile:m=>m===FILE,lookupPath:path=>({node:path.split('/').filter(p=>p&&p!=='c').reduce((n,p)=>n.contents[p],root)}),
 readdir:path=>['.','..',...Object.keys(FS.lookupPath(path).node.contents)],
 writeFile(path,data){const parts=path.split('/'),name=parts.pop(),parent=FS.lookupPath(parts.join('/')).node;const n=parent.contents[name]||parent.node_ops.mknod(parent,name,FILE);n.stream_ops.write({},data,0,data.length,0);}
 };return {FS,root,DIR,FILE};
}
const tick=()=>new Promise(resolve=>queueMicrotask(resolve));
test('filesystem changes notify immediately, batch write bursts and ignore import/read/rebase',async()=>{
 const {FS,root}=mockFs();let count=0;const store=installGuestFiles(FS,'/c',()=>count++);
 store.import('/c/SAVE.DAT',backing(Uint8Array.of(1,2)));await tick();assert.equal(count,0);
 store.watch();await tick();assert.equal(count,0);
 const n=FS.lookupPath('/c/SAVE.DAT').node;
 n.stream_ops.write({},Uint8Array.of(3),0,1,0);n.stream_ops.write({},Uint8Array.of(4),0,1,1);
 await tick();assert.equal(count,1);assert.deepEqual([...new Uint8Array(store.read('/c/SAVE.DAT',0,2))],[3,4]);
 store.rebase('/c/SAVE.DAT',backing(Uint8Array.of(3,4)));await tick();assert.equal(count,1);
 n.node_ops.setattr(n,{size:0});await tick();assert.equal(count,2);assert.equal(store.list()[0].size,0);
 root.node_ops.unlink(root,'SAVE.DAT');await tick();assert.equal(count,3);assert.equal(store.list().length,0);
});
test('rename over an existing file requests a full backing copy and nested changes notify',async()=>{
 const {FS,root,DIR,FILE}=mockFs();let count=0;const store=installGuestFiles(FS,'/c',()=>count++);
 store.import('/c/A',backing(Uint8Array.of(7,8)));store.import('/c/B',backing(Uint8Array.of(9)));store.watch();
 root.node_ops.rename(root.contents.A,root,'B');await tick();assert.equal(count,1);
 const moved=store.list()[0];assert.equal(moved.changed,true);assert.equal(moved.relocated,true);assert.deepEqual([...new Uint8Array(store.read('/c/B',0,2))],[7,8]);
 const dir=root.node_ops.mknod(root,'SAVES',DIR);dir.node_ops.mknod(dir,'NEW.DAT',FILE);await tick();assert.equal(count,2);
 dir.node_ops.unlink(dir,'NEW.DAT');root.node_ops.rmdir(root,'SAVES');await tick();assert.equal(count,3);
});
