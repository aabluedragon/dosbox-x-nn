/* File-backed guest storage. Disk images stay outside the WebAssembly heap.
 * Only changed pages and a bounded read cache live in memory. */
(function (scope) {
  const PAGE = 65536, CACHE_PAGES = 128;
  const sharedCache=new Map();
  class GuestFile {
    constructor(file = null) { this.base = file; this.size = file?.size || 0; this.baseSize = this.size; this.dirty = new Map(); this.cache = new Map(); this.changed = !file; }
    page(index) {
      if (this.dirty.has(index)) return this.dirty.get(index);
      if (this.cache.has(index)) { const p = this.cache.get(index); this.cache.delete(index); this.cache.set(index,p); sharedCache.delete(p);sharedCache.set(p,[this,index]); return p; }
      const p = new Uint8Array(PAGE), start = index * PAGE;
      if (this.base && start < this.baseSize) p.set(new Uint8Array(new FileReaderSync().readAsArrayBuffer(this.base.slice(start, Math.min(start + PAGE, this.baseSize)))));
      this.cache.set(index,p);sharedCache.set(p,[this,index]);if(sharedCache.size>CACHE_PAGES){const [old,[owner,key]]=sharedCache.entries().next().value;owner.cache.delete(key);sharedCache.delete(old);}
      return p;
    }
    read(buffer, offset, length, position) {
      const count = Math.max(0, Math.min(length, this.size - position));
      for (let done = 0; done < count;) { const at = position + done, n = Math.min(count - done, PAGE - at % PAGE); buffer.set(this.page(Math.floor(at / PAGE)).subarray(at % PAGE, at % PAGE + n), offset + done); done += n; }
      return count;
    }
    write(buffer, offset, length, position) {
      for (let done = 0; done < length;) { const at = position + done, index = Math.floor(at / PAGE), n = Math.min(length - done, PAGE - at % PAGE); let p = this.dirty.get(index); if (!p) { p = this.page(index).slice(); this.dirty.set(index,p); sharedCache.delete(this.cache.get(index));this.cache.delete(index); } p.set(buffer.subarray(offset + done, offset + done + n), at % PAGE); done += n; }
      this.size = Math.max(this.size,position + length); this.changed = true; return length;
    }
    truncate(size) {
      if (size < this.size) {
        this.baseSize = Math.min(this.baseSize,size);
        for (const index of this.dirty.keys()) if (index * PAGE >= size) this.dirty.delete(index);
        for(const p of this.cache.values())sharedCache.delete(p);this.cache.clear();
        if (size % PAGE) { const index = Math.floor(size / PAGE), p = this.page(index).slice(); p.fill(0,size % PAGE); this.dirty.set(index,p); }
      }
      this.size = size; this.changed = true;
    }
    rebase(file) { this.base = file; this.size = file.size; this.baseSize = file.size; this.dirty.clear(); for(const p of this.cache.values())sharedCache.delete(p);this.cache.clear(); this.changed = false; this.relocated = false; }
  }
  function installGuestFiles(FS, root, onChange = () => {}) {
    let watching = false, queued = false;
    function changed() {
      if (!watching || queued) return;
      queued = true;
      queueMicrotask(() => { queued = false; if (watching) onChange(); });
    }
    function file(node, base) {
      const storage = node.guestFile = new GuestFile(base), ops = node.node_ops;
      node.node_ops = { ...ops, getattr(n) { return {...ops.getattr(n),size:storage.size,blocks:Math.ceil(storage.size / 4096)}; }, setattr(n,a) { if (a.size !== undefined && a.size !== storage.size) { storage.truncate(a.size); changed(); } const rest={...a}; delete rest.size; ops.setattr(n,rest); } };
      node.stream_ops = { open() {}, close() {}, flush() {}, read(s,b,o,l,p) { return storage.read(b,o,l,p); }, write(s,b,o,l,p) { node.timestamp=Date.now(); const count=storage.write(b,o,l,p); if(count)changed(); return count; }, llseek(s,o,w) { const pos=o+(w===1?s.position:w===2?storage.size:0); if(pos<0)throw new FS.ErrnoError(28); return pos; } };
      return storage;
    }
    function directory(node) {
      const ops = node.node_ops;
      function moved(n) { if(n.guestFile){n.guestFile.changed=true;n.guestFile.relocated=true;} if(FS.isDir(n.mode))for(const child of Object.values(n.contents))moved(child); }
      node.node_ops = {...ops,
        mknod(parent,name,mode,dev) { const n=ops.mknod(parent,name,mode,dev); if(FS.isDir(mode))directory(n); else if(FS.isFile(mode))file(n,null); changed(); return n; },
        unlink(parent,name) { ops.unlink(parent,name); changed(); },
        rmdir(parent,name) { ops.rmdir(parent,name); changed(); },
        rename(n,parent,name) { ops.rename(n,parent,name); moved(n); changed(); }
      };
    }
    directory(FS.lookupPath(root).node);
    function list(dir=root, out=[]) { for(const name of FS.readdir(dir)) { if(name==='.'||name==='..')continue; const path=dir+'/'+name,n=FS.lookupPath(path).node; if(FS.isDir(n.mode))list(path,out); else if(n.guestFile)out.push({path,size:n.guestFile.size,changed:n.guestFile.changed,relocated:!!n.guestFile.relocated,backed:!!n.guestFile.base,baseSize:n.guestFile.baseSize,ranges:[...n.guestFile.dirty.keys()].sort((a,b)=>a-b).map(i=>({offset:i*PAGE,length:Math.min(PAGE,n.guestFile.size-i*PAGE)}))}); } return out; }
    return {
      watch() { watching = true; if(list().some(f=>f.changed))changed(); },
      import(path,base) { FS.writeFile(path,new Uint8Array()); FS.lookupPath(path).node.guestFile.rebase(base); },
      list,
      read(path,offset,length) { if(!Number.isSafeInteger(offset)||offset<0||!Number.isInteger(length)||length<0||length>4*1024*1024)throw new Error('Invalid file range'); const data=new Uint8Array(length),n=FS.lookupPath(path).node.guestFile.read(data,0,length,offset); return data.slice(0,n).buffer; },
      rebase(path,base) { FS.lookupPath(path).node.guestFile.rebase(base); },
    };
  }
  scope.GuestFile = GuestFile; scope.installGuestFiles = installGuestFiles;
})(globalThis);
