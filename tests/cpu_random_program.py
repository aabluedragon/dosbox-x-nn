#!/usr/bin/env python3
# cpu_random_program.py <seed> <16|32> <kernels> <out.asm> [def] [fp] [bt] [pg]: a DOS program of random instructions in hot loops; prints a checksum per loop (web/README.md, "Checking the core")
import random,sys
seed,bits,nk,out=int(sys.argv[1]),int(sys.argv[2]),int(sys.argv[3]),sys.argv[4]
FP='fp' in sys.argv[5:]
DEF='def' in sys.argv[5:]   # no undefined flags are looked at: interpreter, blocks and regions must agree
BT='bt' in sys.argv[5:]     # hardly anything but bit tests: to be compared with the interpreter
PG='pg' in sys.argv[5:]     # ring 3 with paging; pages go away now and then, and the fault handler takes the FPU for itself
assert not PG or bits==32
R=random.Random(seed*2+(bits==32)+(1000003 if FP else 0)); L=[]; lab=0
def e(s): L.append('    '+s)
def label():
    global lab; lab+=1; return f'L{lab}'
G32=['eax','ebx','ecx','edx','esi','edi','ebp']; G16=['ax','bx','cx','dx','si','di','bp']; G8=['al','ah','bl','bh','cl','ch','dl','dh']
CC=['o','no','c','nc','z','nz','be','a','s','ns','p','np','l','ge','le','g']
def reg(sz): return R.choice({8:G8,16:G16,32:G32}[sz])
def imm(sz):
    k=R.random()
    v=R.choice([0,1,2,3,7,8,15,16,31,127,128,255,0x7fff,0x8000,0xffff,0x7fffffff,0x80000000,0xffffffff]) if k<.5 else R.getrandbits(sz)
    return v&((1<<sz)-1)
def sz(): return R.choice([8,16,32,32,32] if bits==32 else [8,16,16,16,32])
def mem():
    """a masked address; returns the operand"""
    k=R.random()
    if k<.15:
        return f'[buf+{R.randrange(0,8180)}]'
    if bits==32:
        a=R.choice(['ebx','esi','edi','ebp','eax','edx'])
        if k<.6:
            e(f'and {a},0x1fff'); return f'[buf+{a}]'
        b=R.choice([x for x in ['ebx','esi','edi','ecx','eax','edx'] if x!=a]); s=R.choice([1,2,4,8])
        e(f'and {a},0xfff'); e(f'and {b},{0xfff//s}'); return f'[buf+{a}+{b}*{s}]'
    a=R.choice(['bx','si','di','bp'])
    if k<.6:
        e(f'and {a},0x1fff'); return f'[buf+{a}]'
    a=R.choice(['bx','bp']); b=R.choice(['si','di'])
    e(f'and {a},0xfff'); e(f'and {b},0xfff'); return f'[buf+{a}+{b}]'
SZ={8:'byte',16:'word',32:'dword'}
def xl():
    if R.random()<.5: e('and ebx,0xfff'); e('add ebx,buf'); return 'a32 xlatb'
    e('and bx,0xfff'); e('add bx,buf'); return R.choice(['a16 xlatb','a16 es xlatb'] if bits==16 else ['a16 xlatb'])
def vga():
    a='ebx' if bits==32 else 'bx'; e(f'and {a},0x3ffc'); return f'[es:{a}]'
def undef():
    if DEF: e(f'cmp {reg(32)},{reg(32)}')
def flags():
    if bits==32: e('pushfd'); e('pop eax'); e('and eax,0xcd5'); e('add [fsum],eax'); e('rol dword [fsum],3')
    else: e('pushf'); e('pop ax'); e('and ax,0xcd5'); e('add [fsum],ax'); e('rol dword [fsum],3')
def fpop():
    k=R.random(); st=lambda: f'st{R.choice([0,1,1,1,2,2,3,5,7])}'
    if k<.16: m=mem(); e(f"{R.choice(['fld','fild'])} dword {m}")
    elif k<.22: m=mem(); e(f'fld qword {m}')
    elif k<.27: m=mem(); e(f"fild {R.choice(['word','qword'])} {m}")
    elif k<.32: e(R.choice(['fld1','fldz','fldpi','fldl2e','fldln2']))
    elif k<.36: e(f'fld {st()}')
    elif k<.44: m=mem(); e(f"{R.choice(['fst','fstp','fstp'])} {R.choice(['dword','qword'])} {m}")
    elif k<.50: m=mem(); e(f"{R.choice(['fist','fistp','fistp'])} {R.choice(['word','dword'])} {m}")
    elif k<.60: e(f"{R.choice(['fadd','fmul','fsub','fsubr','fdiv','fdivr'])} st0,{st()}")
    elif k<.68: e(f"{R.choice(['faddp','fmulp','fsubp','fsubrp','fdivp','fdivrp'])} {st()},st0")
    elif k<.76: m=mem(); e(f"{R.choice(['fadd','fmul','fsub','fsubr','fdiv','fdivr'])} {R.choice(['dword','dword','qword'])} {m}")
    elif k<.80: m=mem(); e(f"{R.choice(['fiadd','fimul','fisub','ficom'])} {R.choice(['word','dword'])} {m}")
    elif k<.86: e(f'fxch {st()}')
    elif k<.89: e(R.choice(['fchs','fabs','fsqrt','frndint','fincstp','fdecstp']))
    elif k<.95:
        o=R.choice(['fcom','fcomp','fucom','fcompp','ftst','fcom dword']); m=mem() if 'dword' in o else ''
        e(o+(' '+(m or st()) if o not in ('fcompp','ftst') else '')); e('fnstsw ax')
        if R.random()<.7: e('sahf'); a=label(); e(f"j{R.choice(['a','b','z','be','p'])} {a}"); op(9); L.append(a+':')
    elif k<.96: m=mem(); e(f'fnstcw {m}')
    elif k<.97: e(f'fldcw [fcw{R.randrange(0,4)}]')
    elif k<.975: m=mem(); e(f'fnstenv {m}')
    elif k<.985: e('fnclex')
    else: e(R.choice(['fwait','ffree '+st(),'fnop']))
def op(depth):
    if FP and R.random()<.4: return fpop()
    s=sz(); k=R.random()
    if BT: k=.89 if k<.45 else .9 if k<.65 else k/2.5
    if k<.25: e(f"{R.choice(['add','sub','xor','and','or','cmp','adc','sbb','test','mov'])} {reg(s)},{reg(s)}")
    elif k<.33: e(f"{R.choice(['add','sub','xor','and','or','cmp','adc','sbb','test','mov'])} {reg(s)},{imm(s)}")
    elif k<.42:
        m=mem(); e(f"{R.choice(['add','sub','xor','and','or','cmp','adc','sbb','mov','mov','mov'])} {reg(s)},{m}")
    elif k<.50:
        m=mem(); r=reg(s); e(f"{R.choice(['add','sub','xor','and','or','cmp','adc','sbb','mov','mov','mov','test','xchg'])} {m},{r}")
    elif k<.53:
        m=mem(); e(f"{R.choice(['add','sub','xor','cmp','adc','mov','test'])} {SZ[s]} {m},{imm(s)}")
    elif k<.57: e(f"{R.choice(['inc','dec','neg','not'])} {reg(s)}")
    elif k<.59: m=mem(); e(f"{R.choice(['inc','dec','neg','not'])} {SZ[s]} {m}")
    elif k<.65:
        o=R.choice(['shl','shr','sar','rol','ror','rcl','rcr','shl','shr','sar'])
        c=R.choice(['1',str(R.randrange(1,s)),str(R.randrange(0,32)),'cl','cl'])
        r=reg(s); e(f'{o} {r},{c}')
    elif k<.66: m=mem(); e(f"{R.choice(['shl','shr','sar','rol'])} {SZ[s]} {m},{R.choice(['1','cl',str(R.randrange(1,s))])}")
    elif k<.69:
        w=R.choice([16,32]); e(f"{R.choice(['shld','shrd'])} {reg(w)},{reg(w)},{R.choice(['cl',str(R.randrange(0,w))])}")
        undef()
    elif k<.73:
        w=R.choice([16,32]); e(f"{R.choice(['movzx','movsx'])} {reg(w)},{reg(8)}") if R.random()<.6 else e(f"{R.choice(['movzx','movsx'])} {reg(32)},{reg(16)}")
    elif k<.75: m=mem(); e(f"{R.choice(['movzx','movsx'])} {reg(R.choice([16,32]))},byte {m}")
    elif k<.78: e(f"{R.choice(['mul','imul'])} {reg(s)}"); undef()
    elif k<.80:
        w=R.choice([16,32]); e(f"imul {reg(w)},{reg(w)}") if R.random()<.5 else e(f"imul {reg(w)},{reg(w)},{R.randrange(-128,127)}")
        undef()
    elif k<.81:
        w=R.choice([16,32]); a,d,b=(('ax','dx','bx') if w==16 else ('eax','edx','ebx'))
        e(f'or {b},1')
        if R.random()<.5: e(f'xor {d},{d}'); e(f'div {b}')
        else: e(f'and {a},0x7fff'); e('cwd' if w==16 else 'cdq'); e(f'or {b},3'); e(f'idiv {b}')
        undef()
    elif k<.84: e(f"set{R.choice(CC)} {reg(8)}")
    elif k<.86:
        if bits==32: e(f'lea {reg(32)},[{reg(32)}+{R.choice([x for x in G32])}*{R.choice([1,2,4,8])}+{R.randrange(-200,2000)}]')
        else: e(f"lea {reg(16)},[{R.choice(['bx','bp'])}+{R.choice(['si','di'])}+{R.randrange(-200,2000)}]")
    elif k<.88: a=reg(32 if bits==32 else 16); b=reg(32 if bits==32 else 16); e(f'push {a}'); op(depth) if R.random()<.5 and depth<3 else None; e(f'pop {b}')
    elif k<.895:
        w=R.choice([16,32]); o=R.choice(['bt','bt','bts','btr','btc']); j=R.random()
        if j<.35: e(f"{o} {reg(w)},{R.randrange(0,w)}")
        elif j<.7: e(f"{o} {reg(w)},{reg(w)}")
        else:       # the bit number reaches 4 KB before and after the address
            b=reg(32)
            if w==32: e(f'and {b},0xffff'); e(f'sub {b},0x8000')
            e(f"{o} [dword buf+{R.randrange(4096,4176)}],{b if w==32 else reg(16)}")
    elif k<.91: e(R.choice(['clc','stc','cmc','cbw','cwde','cdq','cwd','lahf','sahf','xchg ax,bx','xchg eax,edx','xchg al,ch']) if R.random()<(.3 if BT else .8) else xl())
    elif k<.925: m=vga(); r=reg(s); e(f"{R.choice(['mov','mov','add','xor'])} {m},{r}" if R.random()<.6 else f"{R.choice(['mov','add','xor'])} {r},{m}")
    elif k<.935:
        i,d=('esi','edi') if bits==32 else ('si','di')
        e('push es'); e('push ds'); e('pop es')
        e(f'and {i},0xfff'); e(f'and {d},0xfff'); e(f'add {i},buf'); e(f'add {d},buf')
        o=R.choice(['movsb','movsw','movsd','stosb','stosd','lodsb','lodsd','rep movsb','rep movsd','rep stosb','rep stosw'])
        if PG and 'rep mov' in o: o=o[4:]     # begun anew after a page fault it would copy what it wrote
        if 'rep' in o: e(f"mov {'ecx' if bits==32 else 'cx'},{R.randrange(0,20)}")
        e('cld'); e(o); e('pop es')
    elif k<.945: e('push ds'); e('pop fs'); m=mem(); e(f"mov {reg(s)},{m.replace('[','[fs:')}")
    elif k<.955: flags()
    elif k<.965 and bits==32: e(f'push {reg(32)}'); e('pushfd'); e('popfd'); e(f'pop {reg(32)}')
    else: e('nop')
def cond(d):
    a=label(); e(f'j{R.choice(CC)} {a}'); body(R.randrange(1,5),d+1)
    if R.random()<.35:
        b=label(); e(f'jmp {b}'); L.append(a+':'); body(R.randrange(1,4),d+1); L.append(b+':')
    else: L.append(a+':')
def body(n,d):
    for _ in range(n):
        k=R.random()
        if k<.10 and d<4: cond(d)
        elif k<.125 and d<2:
            c=f'cnt{d+1}'; a=label(); e(f'mov word [{c}],{R.randrange(2,14)}'); L.append(a+':'); body(R.randrange(2,7),d+1); e(f'dec word [{c}]'); e(f'jnz {a}')
        elif k<.16 and d<3 and subs: e(f'call {R.choice(subs)}')
        elif k<.17 and d<3 and subs:
            r='eax' if bits==32 else 'bx'; s=R.choice(subs); e(f'mov {r},{s}'); e(f'call {r}')
        elif k<.178 and d<3:
            t=label(); ls=[label() for _ in range(4)]; end=label()
            if bits==32: e('and eax,3'); e(f'jmp [{t}+eax*4]')
            else: e('and bx,3'); e('add bx,bx'); e(f'jmp [{t}+bx]')
            L.append(f"{t}: {'dd' if bits==32 else 'dw'} {','.join(ls)}")
            for x in ls: L.append(x+':'); body(R.randrange(1,3),d+1); e(f'jmp {end}')
            L.append(end+':')
        elif k<.184 and d<3:     # patch an operand, now and then
            a=label(); b=label(); r=R.choice(['ebx','edx','esi']); e('test word [cnt0],0x3ff'); e(f'jnz {b}'); e(f'mov [{a}-4],{R.choice(["eax","ecx"])}'); L.append(b+':'); e(f'db 0x{"" if bits==32 else "66,0x"}{dict(ebx="81,0xc3",edx="81,0xc2",esi="81,0xc6")[r]}'); e('dd 0x12345678'); L.append(a+':')
        elif k<.192 and d<3:     # switch an instruction between two forms
            a=label(); b=label(); e(f'test word [cnt0],{R.choice([15,63,255])}'); e(f'jnz {b}'); e(f'xor byte [{a}+1],8'); L.append(b+':')
            e('and ebx,0x1fff'); L.append(a+':'); e('db 0x8a,'+('0x83' if bits==32 else '0x87')); e(f"{'dd' if bits==32 else 'dw'} buf+{R.randrange(0,100)}")
        else: op(d)
subs=[]; new=[]
main=L
for i in range(12):
    L=[]; L.append(f'sub{i}:'); body(R.randrange(2,9),2); e('ret'); new.append((f'sub{i}',L)); subs.append(f'sub{i}') if i<11 else None
sublines=[x for _,l in new for x in l]
L=[]
for i in range(nk):
    L.append(f'kernel{i}:'); a=label(); e(f'mov word [cnt0],{R.choice([1500,3000,6000,9000])}')
    for r in G32: e(f'mov {r},{R.getrandbits(32)}')
    if FP: e('fninit'); e(f'fldcw [fcw{R.randrange(0,4)}]')
    L.append(a+':')
    if PG: x=label(); e(f'test word [cnt0],{R.choice([7,31,127])}'); e(f'jnz {x}'); e('int 0x80'); L.append(x+':')
    body(R.randrange(6,28),0); flags() if R.random()<.7 else None
    e('dec word [cnt0]'); e(f'jnz near {a}')
    if FP: e('fnsave [buf+64]'); e('call clrfp')
    e(f"mov {'edi' if bits==32 else 'di'},{i}"); e('jmp finish')
kern=L
SYS='''bits 32
align 4
base: dd 0
idtr: dw 0x82*8-1,0,0
ridt: dw 0x3ff,0,0
align 4
tss: dd 0,stk0,16
    times 23 dd 0
faults: dd 0

pfh: push eax
    push edx
    push ds
    mov ax,16
    mov ds,ax
    inc dword [faults]
    mov eax,cr2
    shr eax,12
    shl eax,2
    add eax,0x71000
    sub eax,[base]
    test byte [eax],1
    jnz near fatal
    or dword [eax],1
FPUSWAP
    pop ds
    pop edx
    pop eax
    add esp,4
    iretd
nmh: clts
    push ds
    push eax
    push ecx
    mov ax,16
    mov ds,ax
    CHK
    FRST
    pop ecx
    pop eax
    pop ds
    iretd
unmap: push eax
    push ecx
    push edx
    mov eax,[base]
    add eax,UNMAPFROM+0xfff
    shr eax,12
    mov ecx,[base]
    add ecx,0xffff
    shr ecx,12
    sub ecx,eax
    inc ecx
    lea edx,[eax*4+0x71000]
    sub edx,[base]
u1: and dword [edx],0xfffffffe
    add edx,4
    dec ecx
    jnz u1
    mov eax,cr3
    mov cr3,eax
    pop edx
    pop ecx
    pop eax
    iretd
fatal: mov edi,0xb8000
    mov ax,3
    jmp $
align 4
fpsv: times 27 dd 0
fpal: times 27 dd 0
alien: dd 0
idt: times 0x82*2 dd 0
    times 200 dd 0
stk0: dd 0
sysend:
'''
SYS=SYS.replace('FPUSWAP','''    mov eax,cr0
    test al,8
    jnz p1
    fnsave [fpsv]
    fld1
    fldpi
    mov eax,cr0
    or al,8
    mov cr0,eax
p1:''' if FP else '').replace('CHK',"fnsave [fpal]                    ; are the handler's own numbers still there?\n    movzx eax,word [fpal+4]\n    shr eax,11\n    and eax,7\n    mov ecx,7\n    sub ecx,eax\n    and ecx,7\n    lea ecx,[ecx+ecx*4]\n    cmp dword [fpal+32+ecx*2],0x80000000\n    jne nm1\n    cmp word [fpal+36+ecx*2],0x3fff\n    jne nm1\n    mov ecx,6\n    sub ecx,eax\n    and ecx,7\n    lea ecx,[ecx+ecx*4]\n    cmp dword [fpal+32+ecx*2],0xc90fdaa2\n    jne nm1\n    cmp word [fpal+36+ecx*2],0x4000\n    jne nm1\n    jmp short nm2\nnm1: inc dword [alien]\nnm2:" if FP else 'nop').replace('FRST','frstor [fpsv]' if FP else 'nop').replace('UNMAPFROM','buf' if FP else 'sysend')
o=open(out,'w'); w=lambda s:o.write(s+'\n')
PM='''
    mov ax,cs
    movzx eax,ax
    shl eax,4
    mov [g_code+2],ax
    mov [g_data+2],ax
    mov [g_c16+2],ax
    shr eax,16
    mov [g_code+4],al
    mov [g_data+4],al
    mov [g_c16+4],al
    mov ax,cs
    movzx eax,ax
    shl eax,4
    add eax,gdt
    mov [gdtr+2],eax
    cli
    lgdt [gdtr]
    mov eax,cr0
    or al,1
    mov cr0,eax
    jmp dword 8:pm
bits 32
pm: mov ax,16
    mov ds,ax
    mov ss,ax
    mov fs,ax
    mov gs,ax
    mov ax,24
    mov es,ax
    mov esp,0xfff0
'''+('''
    xor eax,eax
    mov ax,[rseg]
    shl eax,4
    mov [base],eax
    mov [g_c3+2],ax
    mov [g_d3+2],ax
    mov edx,eax
    shr edx,16
    mov [g_c3+4],dl
    mov [g_d3+4],dl
    add eax,tss
    mov [g_tss+2],ax
    shr eax,16
    mov [g_tss+4],al
    ; tables at 0x70000 and 0x71000: the first 4 MB as they are
    mov edi,0x70000
    sub edi,[base]
    mov ecx,1024
    xor eax,eax
z1: mov [edi],eax
    add edi,4
    dec ecx
    jnz z1
    mov ecx,1024
    mov eax,7
z2: mov [edi],eax
    add edi,4
    add eax,4096
    dec ecx
    jnz z2
    mov edi,0x70000
    sub edi,[base]
    mov dword [edi],0x71007
    mov esi,idt
    mov ecx,0x82
z3: mov dword [esi],fatal+0x80000
    mov dword [esi+4],0xee00
    add esi,8
    dec ecx
    jnz z3
    mov word [idt+7*8],nmh
    mov word [idt+14*8],pfh
    mov word [idt+0x80*8],unmap
    mov word [idt+0x81*8],leave3
    mov eax,[base]
    add eax,idt
    mov [idtr+2],eax
    lidt [idtr]
    mov ax,64
    ltr ax
    mov eax,0x70000
    mov cr3,eax
    mov eax,cr0
    or eax,0x80000000
    and eax,0xfffffff3
    mov cr0,eax
    jmp short z4
z4: push dword 2
    popfd
    push dword 51
    push dword 0xfff0
    push dword 0x3002
    push dword 43
    push dword user3
    mov ax,51
    mov ds,ax
    mov fs,ax
    mov gs,ax
    mov ax,59
    mov es,ax
    iretd
user3:
''' if PG else '')
w('org 0x100\nbits 16\n    cld\n    mov ax,0x13\n    int 0x10\n    mov [rseg],cs')
w(PM if bits==32 else '    mov ax,0xa000\n    mov es,ax\n    '+('cli' if seed%2 or seed>100 else 'sti'))
w('    mov word [kn],0\nnextk:')
# fill the buffer
if bits==32: w('    mov edi,buf\n    mov ecx,2050\n    mov eax,0x1234567\nfl: mov [edi],eax\n    imul eax,eax,1103515245\n    add eax,12345\n    add edi,4\n    dec ecx\n    jnz fl\n    mov dword [fsum],0\n    movzx eax,word [kn]\n    jmp [ktab+eax*4]')
else: w('    mov di,buf\n    mov cx,2050\n    mov eax,0x1234567\nfl: mov [di],eax\n    imul eax,eax,1103515245\n    add eax,12345\n    add di,4\n    dec cx\n    jnz fl\n    mov dword [fsum],0\n    mov bx,[kn]\n    add bx,bx\n    jmp [ktab+bx]')
if FP:                              # what is left in an empty register is nothing a program can count on
    HD=28 if bits==32 else 14
    w(f"""clrfp: pushad
    movzx eax,word [buf+64+{HD//7*2 if bits==32 else 4}]
    movzx ecx,word [buf+64+{HD//7 if bits==32 else 2}]
    shr ecx,11
    and ecx,7
    neg ecx
    xor edx,edx
cl1: mov ebx,eax
    and ebx,3
    cmp ebx,3
    jne cl2
    mov ebx,ecx
    and ebx,7
    lea ebx,[ebx+ebx*4]
    add ebx,ebx
    mov dword [ebx+buf+64+{HD}],0
    mov dword [ebx+buf+68+{HD}],0
    mov word [ebx+buf+72+{HD}],0
cl2: shr eax,2
    inc ecx
    inc edx
    cmp edx,8
    jne cl1
    popad
    ret""")
w('finish:\n    push eax')
ix='edi' if bits==32 else 'di'
w('    add ebx,eax\n    rol ebx,5\n    add ebx,ecx\n    rol ebx,5\n    add ebx,edx\n    rol ebx,5\n    add ebx,esi\n    rol ebx,5\n    add ebx,ebp\n    pop eax')
if bits==32: w('    mov esi,buf\n    mov ecx,2048\nck: rol ebx,1\n    add ebx,[esi]\n    add esi,4\n    dec ecx\n    jnz ck\n    movzx edi,word [kn]\n    mov eax,[fsum]\n    %s\n    mov [res+edi*8],ebx\n    mov [res+edi*8+4],eax' % ('add eax,[alien]' if PG else 'nop'))
else: w('    mov si,buf\n    mov cx,2048\nck: rol ebx,1\n    add ebx,[si]\n    add si,4\n    dec cx\n    jnz ck\n    mov di,[kn]\n    shl di,3\n    mov eax,[fsum]\n    mov [res+di],ebx\n    mov [res+di+4],eax')
w(f'    inc word [kn]\n    cmp word [kn],{nk}\n    jne near nextk')
if PG: w('    int 0x81\nleave3: mov ax,16\n    mov ds,ax\n    mov ss,ax\n    mov ax,24\n    mov es,ax\n    mov eax,cr0\n    and eax,0x7ffffff7\n    mov cr0,eax\n    lidt [ridt]')
if bits==32: w('''    jmp 32:pm16
bits 16
pm16: mov ax,16
    mov eax,cr0
    and al,0xfe
    mov cr0,eax
    jmp 0:rmj
rseg equ $-2
rmj: mov ax,cs
    mov ds,ax
    mov es,ax
    mov ss,ax
    mov sp,0xfff0
    sti''')
w(f'''    mov ax,3
    int 0x10
    mov ax,cs
    mov ds,ax
    xor bp,bp
pr: mov dl,'K'
    mov ah,2
    int 0x21
    mov ax,bp
    call h16
    mov dl,' '
    mov ah,2
    int 0x21
    mov si,bp
    shl si,3
    mov ax,[res+si+2]
    call h16
    mov ax,[res+si]
    call h16
    mov dl,' '
    mov ah,2
    int 0x21
    mov ax,[res+si+6]
    call h16
    mov ax,[res+si+4]
    call h16
    mov dl,13
    mov ah,2
    int 0x21
    mov dl,10
    int 0x21
    inc bp
    cmp bp,{nk}
    jne pr
    mov dx,dn
    mov ah,9
    int 0x21
    mov ax,0x4c00
    int 0x21
h16: mov cx,4
h1: rol ax,4
    push ax
    and al,15
    add al,'0'
    cmp al,'9'
    jbe h2
    add al,7
h2: mov dl,al
    mov ah,2
    int 0x21
    pop ax
    loop h1
    ret
dn: db 'CT DONE',13,10,'$'
''')
if bits==16: w('rseg: dw 0')
w('gdt: dq 0\ng_code: dw 0xffff,0,0x9a00,0x00cf\ng_data: dw 0xffff,0,0x9200,0x00cf\n dw 0xffff,0,0x920a,0\ng_c16: dw 0xffff,0,0x9a00,0\n'+('g_c3: dw 0xffff,0,0xfa00,0x00cf\ng_d3: dw 0xffff,0,0xf200,0x00cf\n dw 0xffff,0,0xf20a,0\ng_tss: dw 0x67,0,0x8900,0\n' if PG else '')+'gdtr: dw '+('71' if PG else '39')+',0,0')
if PG: w(SYS)
w(f'bits {bits}')
w('align 4\nktab: '+('dd ' if bits==32 else 'dw ')+','.join(f'kernel{i}' for i in range(nk)))
for x in kern: w(x)
for x in sublines: w(x)
# With interrupts on, an unmasked error calls an interrupt this program has no handler for: every error stays masked there.
FCW=('0x33f','0xf7f') if bits==16 and not (seed%2 or seed>100) else ('0x37b','0xf72')
w(f'''align 4
kn: dw 0
cnt0: dw 0
cnt1: dw 0
cnt2: dw 0
cnt3: dw 0
fsum: dd 0
fcw0: dw 0x37f
fcw1: dw 0x27f
fcw2: dw {FCW[0]}
fcw3: dw {FCW[1]}
res: times {nk*2} dd 0
align 16
buf: times 1 db 0
''')
