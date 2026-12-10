#!/usr/bin/env python3
"""Generate explicit field visitors for POD save-state records (development only).

Requires the libclang Python package. Generated C++ is checked in; normal native
and WASM builds do not need Python/Clang. Padding, host pointers, and host integer
widths never become a part of the portable snapshot layout.
"""
import argparse, hashlib, json, os, pathlib, re, sys
sys.path.insert(0, str(pathlib.Path.home() / '.cache/dosbox-nn-clang'))
from clang import cindex as c
ROOT=pathlib.Path(__file__).resolve().parents[1]
FRIENDS={}

def kind(node):
    try:return node.kind
    except ValueError:return None

def canonical(t):
    while t.kind in (c.TypeKind.POINTER,c.TypeKind.LVALUEREFERENCE,c.TypeKind.RVALUEREFERENCE):t=t.get_pointee()
    while t.kind==c.TypeKind.CONSTANTARRAY:t=t.element_type
    t=t.get_canonical()
    return t.get_declaration().type.get_canonical() if t.kind==c.TypeKind.RECORD else t

def typename(t):
    name=t.spelling
    name=name.replace(str(ROOT)+'/', '')
    name=re.sub(r'\b(?:const|volatile)\s+','',name)
    return name

def visitor(t):
    code=[];schema=[]
    def walk(t,expr,label,depth=0,field=None):
        if depth>20:raise RuntimeError('recursive state record: '+label)
        t=t.get_canonical()
        if t.kind==c.TypeKind.CONSTANTARRAY:
            base=t
            while base.kind==c.TypeKind.CONSTANTARRAY:base=base.element_type.get_canonical()
            if base.kind!=c.TypeKind.RECORD:
                code.append(f'ar.Field({expr});');schema.append(label+'[]');return
            i='nn_i'+str(depth)
            code.append(f'for(size_t {i}=0;{i}<sizeof({expr})/sizeof(({expr})[0]);++{i}){{')
            schema.append(label+'[]')
            walk(t.element_type,f'{expr}[{i}]',label+'[]',depth+1)
            code.append('}');return
        if t.kind==c.TypeKind.RECORD and t.get_declaration().spelling=='PicTickStorage':
            code.append('ar.Field('+expr+');');schema.append(label);return
        if t.kind==c.TypeKind.RECORD:
            decl=t.get_declaration();fields=list(t.get_fields())
            if any(f.access_specifier in (c.AccessSpecifier.PRIVATE,c.AccessSpecifier.PROTECTED) for f in fields):
                path=pathlib.Path(str(decl.location.file))
                if str(path).startswith(str(ROOT)):
                    tokens=list(decl.get_tokens())
                    brace=next((tok.extent.end.offset for tok in tokens if tok.spelling=='{'),None)
                    if brace is not None:FRIENDS.setdefault(path,set()).add(brace)
                else:raise RuntimeError('host library type needs an explicit portable codec: '+typename(t))
            if decl.kind==c.CursorKind.UNION_DECL:
                # Choose a logical view that covers the union, preferring data
                # to host pointers. It stays the same checked-in view on WASM.
                nonptr=[f for f in fields if f.spelling and f.type.get_canonical().kind not in (c.TypeKind.POINTER,c.TypeKind.MEMBERPOINTER)]
                choices=nonptr or [f for f in fields if f.spelling]
                if not choices:raise RuntimeError('anonymous union has no named view: '+label)
                chosen=max(choices,key=lambda f:f.type.get_size())
                schema.append(label+'<'+chosen.spelling+'>')
                walk(chosen.type,expr+'.'+chosen.spelling,label+'.'+chosen.spelling,depth+1,chosen)
                return
            if not fields:raise RuntimeError('record has no fields: '+typename(t)+' '+label)
            for f in fields:
                if not f.spelling:
                    if f.is_bitfield():continue
                    # Anonymous record members are injected into the parent.
                    walk(f.type,expr,label,depth+1);continue
                walk(f.type,expr+'.'+f.spelling,label+'.'+f.spelling,depth+1,f)
            return
        schema.append(label)
        if field and field.is_bitfield():
            code.append('{ auto nn_bits='+expr+'; ar.Field(nn_bits); if(ar.Reading()) '+expr+'=nn_bits; }')
        elif t.is_const_qualified():
            code.append('{ auto nn_value='+expr+'; ar.Field(nn_value); if(ar.Reading() && nn_value!='+expr+') throw std::runtime_error("different constant device field"); }')
        else:code.append('ar.Field('+expr+');')
    walk(t,'state','')
    return code,schema

def matching_paren(s,start):
    depth=1
    for i in range(start,len(s)):
        if s[i]=='(':depth+=1
        elif s[i]==')':
            depth-=1
            if not depth:return i
    raise RuntimeError('unbalanced source call')

def split_args(s):
    result=[];start=0;depth=0
    for i,ch in enumerate(s):
        if ch in '([{':depth+=1
        elif ch in ')]}':depth-=1
        elif ch==',' and depth==0:result.append(s[start:i].strip());start=i+1
    result.append(s[start:].strip());return result

def main():
    parser=argparse.ArgumentParser();parser.add_argument('paths',nargs='*');parser.add_argument('--apply',action='store_true');args=parser.parse_args()
    paths=args.paths or [str(p.relative_to(ROOT)) for p in (ROOT/'src').rglob('*.cpp') if 'WRITE_POD' in p.read_text(errors='replace') or 'registerPOD(' in p.read_text(errors='replace') or 'REGISTER_POD_RECORD' in p.read_text(errors='replace') or 'NNState::Write' in p.read_text(errors='replace')]
    layouts={};edits={};missed=[]
    flags=['-x','c++','-std=gnu++14','-ferror-limit=0','-DHAVE_CONFIG_H','-I'+str(ROOT),'-I'+str(ROOT/'include'),'-I'+str(ROOT/'src'),'-I/usr/include/SDL2','-I/usr/include/freetype2','-I/usr/include/libpng16']
    resource=os.environ.get('CLANG_RESOURCE_DIR',str(pathlib.Path.home() / '.cache/dosbox-nn-clang-headers/usr/lib/llvm-18/lib/clang/18/include'))
    if pathlib.Path(resource).exists():flags+=['-isystem',resource]
    index=c.Index.create()
    for path in paths:
        if path in ['src/misc/portable_state.cpp','src/fpu/fpu.cpp','src/gui/midi.cpp','src/gui/render.cpp','src/dosbox.cpp']:continue
        file=ROOT/path
        with open(file,'r',newline='') as f:source=f.read()
        tu=index.parse(str(file),args=flags)
        diagnostics=[str(d) for d in tu.diagnostics if d.severity>=3]
        if diagnostics:print('DIAG',path,diagnostics[:3],file=sys.stderr)
        found={}
        for node in tu.cursor.walk_preorder():
            if node._kind_id!=c.CursorKind.CALL_EXPR.value or node.spelling not in ['Write','Read','registerPOD']:continue
            if not node.location.file or pathlib.Path(str(node.location.file))!=file:continue
            arguments=list(node.get_arguments())
            if not arguments:continue
            argument=arguments[0] if node.spelling=='registerPOD' else arguments[1] if len(arguments)>1 else None
            if argument is None:continue
            t=argument.type.get_canonical()
            while t.kind in (c.TypeKind.LVALUEREFERENCE,c.TypeKind.RVALUEREFERENCE):t=t.get_pointee()
            if node.spelling in ['Write','Read']:
                if 'NNState' not in node.referenced.semantic_parent.spelling:continue
                if t.kind==c.TypeKind.POINTER:t=t.get_pointee()
            while t.kind==c.TypeKind.CONSTANTARRAY:t=t.element_type
            t=t.get_canonical()
            if t.kind!=c.TypeKind.RECORD or t.get_declaration().spelling=='PicTickStorage':
                found[node.location.line]=(node.spelling,None)
                continue
            t=t.get_declaration().type.get_canonical()
            name=typename(t);body,fields=visitor(t)
            identity=name+'|'+','.join(fields)
            suffix=hashlib.sha256(identity.encode()).hexdigest()[:12].upper();macro='NN_LAYOUT_'+suffix
            layouts[macro]=(name,','.join(fields),body)
            found[node.location.line]=(node.spelling,macro)
        replacements=[]
        lines=source.splitlines(keepends=True);offsets=[];off=0
        for line in lines:offsets.append(off);off+=len(line)
        for line,(method,macro) in found.items():
            begin=offsets[line-1];text=lines[line-1]
            # Clang reports the macro expansion line, so retain the original
            # typed pointer/value arguments instead of its implicit casts.
            match=re.search(r'\b(WRITE_POD_RECORD_SIZE|READ_POD_RECORD_SIZE|WRITE_POD_RECORD|READ_POD_RECORD|REGISTER_POD_RECORD|WRITE_POD_SIZE|READ_POD_SIZE|WRITE_POD|READ_POD|registerPOD)\s*\(',text)
            if match:
                start=begin+match.start();argstart=begin+match.end();end=matching_paren(source,argstart);parts=split_args(source[argstart:end]);op=match.group(1)
                if macro is None and '_RECORD' not in op:continue
                if op in ['registerPOD','REGISTER_POD_RECORD']:
                    parts=parts[:1]
                    replacement='REGISTER_POD_RECORD('+parts[0]+','+macro+')' if macro else 'registerPOD('+parts[0]+')'
                else:
                    parts=parts[:2]
                    if macro:
                        opname=op if '_RECORD' in op else op.replace('_SIZE','_RECORD_SIZE') if op.endswith('_SIZE') else op+'_RECORD'
                        replacement=opname+'('+','.join(parts)+','+macro+')'
                    else:replacement=op.replace('_RECORD','')+'('+','.join(parts)+')'
                if source[start:end+1]!=replacement:replacements.append((start,end+1,replacement))
            else:
                match=re.search(r'NNState::(Write|Read)\s*\(',text)
                if not match:
                    if macro:missed.append((path,line,text.strip()))
                    continue
                if macro is None:continue
                start=begin+match.start();argstart=begin+match.end();end=matching_paren(source,argstart);parts=split_args(source[argstart:end]);op='WRITE' if method=='Write' else 'READ'
                replacement=op+'_POD_RECORD_SIZE('+parts[1]+','+parts[2]+','+macro+')'
                replacements.append((start,end+1,replacement))
        # Calls instantiated from one source macro can be visited more than once.
        for start,end,value in sorted(set(replacements),reverse=True):source=source[:start]+value+source[end:]
        if replacements:
            print(path,len(replacements),flush=True);edits[path]=source
    header=['/* Generated by tools/generate_portable_layouts.py. Do not edit by hand. */','#ifndef DOSBOX_PORTABLE_LAYOUTS_H','#define DOSBOX_PORTABLE_LAYOUTS_H']
    for macro,(name,schema,body) in sorted(layouts.items()):
        header += ['#define '+macro+'_NAME '+json.dumps(name),'#define '+macro+'_SCHEMA '+json.dumps(schema),'#define '+macro+'_ID 0x'+macro.rsplit('_',1)[1]+'ull',
                   'namespace NNState { template<> struct Layout<'+macro+'_ID> {',
                   '    template<class T> static void Visit(Archive& ar,T& state) {']
        header += ['        '+line for line in body]
        header += ['    }','}; }']
    header+=['#endif','']
    if args.apply:
        new_header='\n'.join(header)
        if (ROOT/'include/portable_layouts.h').read_text()!=new_header:(ROOT/'include/portable_layouts.h').write_text(new_header)
        for path,source in edits.items():
            with open(ROOT/path,'w',newline='') as f:f.write(source)
        # Friendship is restricted to the generated layout accessors; the
        # runtime registry never receives direct access to private members.
        for path,positions in FRIENDS.items():
            source=edits.get(str(path.relative_to(ROOT)))
            if source is None:
                with open(path,'r',newline='') as f:source=f.read()
            # Source replacements can move later declarations. Locate each
            # record's original opening brace in the unchanged header, while
            # CPP private classes currently have no earlier rewritten calls.
            if str(path.relative_to(ROOT)) in edits:
                print('PRIVATE_CPP',path,file=sys.stderr)
                continue
            for position in sorted(positions,reverse=True):
                if 'friend struct NNState::Layout;' in source[position:position+140]:continue
                source=source[:position]+'\n    template<uint64_t> friend struct NNState::Layout;\n'+source[position:]
            if path.suffix in ['.h','.hpp'] and '#include "portable_state.h"' not in source:
                first=re.search(r'^#include',source,re.M)
                if first:source=source[:first.start()]+'#include "portable_state.h"\n'+source[first.start():]
                else:source='#include "portable_state.h"\n'+source
            with open(path,'r',newline='') as f:previous=f.read()
            if source!=previous:
                with open(path,'w',newline='') as f:f.write(source)
    else:(pathlib.Path('/tmp/dosbox-portable-layouts-preview.h')).write_text('\n'.join(header))
    print('layouts:',len(layouts),'missed:',missed)
if __name__=='__main__':main()
