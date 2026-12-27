"""Runs each function that uses plugins' indexes twice in an emulator, without the game: once with an own index for every plugin,
once with plugins that share, where Index Mapper NG's changes are made. Both must do the same: take the same ways, write, hand on and
return values that mean the same plugin and record.
  python twice.py <folder> <SITE lines of dlls_test> [dll part] [--bare] [--seeds N] [--missed]      --bare: without Index Mapper NG's changes
What a function finds in memory is made up when it is read, alike for both runs; calls are not followed and return made-up things."""
import sys,gc,json,glob,os,struct,random,collections,concurrent.futures as cf
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from unicorn import *
from unicorn.x86_const import *
import capstone
from capstone import x86 as X
G=[UC_X86_REG_RAX,UC_X86_REG_RCX,UC_X86_REG_RDX,UC_X86_REG_RBX,UC_X86_REG_RSP,UC_X86_REG_RBP,UC_X86_REG_RSI,UC_X86_REG_RDI]+[UC_X86_REG_R8+i for i in range(8)]
BASE,STACK,OBJ,STEP,NOBJ,TEB=0x180000000,0x7f0000000000,0x500000000000,0x8000,400,0x600000000000
# plugin: index in the two worlds, light slot
FILES={'A':(5,5,None),'B':(6,5,None),'C':(0xFE,0xFE,0x12),'D':(7,7,None),'H':(5,5,None)}
RECS=[('A',0x1234,0x05001234,0x05001234),('A',0x2345,0x05002345,0x05FFFFFF),('B',0x3456,0x06003456,0x05003456),('B',0x2345,0x06002345,0x05FFFFFE),
      ('C',0x801,0xFE012801,0xFE012801),('D',0x2345,0x07002345,0x07002345),(None,0x801,0xFF000801,0xFF000801)]
OWNER={r[3]:r for r in RECS}; BYU={r[2]:r for r in RECS}
def fobj(f): return OBJ+(ord(f)-65)*STEP          # A..H: 0..7
DATA=OBJ+8*STEP; SHOWN=OBJ+9*STEP; FULL=OBJ+10*STEP; SHOWNFULL=OBJ+11*STEP; LIGHT=OBJ+12*STEP
def number(f,raw):                                # Engine::Number in the sharing world
    if f not in 'AB': return raw
    for g,r,u,s in RECS:
        if g==f and r==raw: return s&0xFFFFFF
    return 0 if any(s>>24==5 and s&0xFFFFFF==raw for g,r,u,s in RECS) else raw
TAG={'A':0x200000,'B':0x200001}
def tag(f): return TAG.get(f,FILES[f][1])
class Image:
    def __init__(s,path):
        b=open(path,'rb').read();pe=struct.unpack_from('<I',b,0x3c)[0];n=struct.unpack_from('<H',b,pe+6)[0];oh=struct.unpack_from('<H',b,pe+20)[0]
        size=struct.unpack_from('<I',b,pe+24+56)[0];img=bytearray((size+0xFFF)&~0xFFF);s.code=[];s.data=[]
        for i in range(n):
            vs,va,rs,ra=struct.unpack_from('<IIII',b,pe+24+oh+40*i+8);ch=struct.unpack_from('<I',b,pe+24+oh+40*i+36)[0]
            d=b[ra:ra+min(rs,max(vs,rs))][:size-va];img[va:va+len(d)]=d
            (s.code if ch&0x20000000 else s.data if ch&0x80000000 else []).append((va,va+max(vs,rs)))
        s.img=bytes(img);er,es=struct.unpack_from('<II',b,pe+24+112+24)
        s.parts=[];
        for o in range(er,er+es//12*12,12):
            a,e,u=struct.unpack_from('<III',s.img,o)
            if not a: continue
            r=a
            while s.img[u]>>3&4:
                q=u+4+((s.img[u+2]+1)//2*2)*2;r,_,u=struct.unpack_from('<III',s.img,q)
            s.parts.append((a,e,r))
        s.parts.sort();s.starts=[p[0] for p in s.parts];s.md=capstone.Cs(capstone.CS_ARCH_X86,capstone.CS_MODE_64);s.md.detail=True;s.cache={};s.look={}
        s.by=collections.defaultdict(list)
        for a,e,r in s.parts: s.by[r].append((a,e))
    def root(s,a):
        import bisect
        i=bisect.bisect_right(s.starts,a)-1
        if i>=0 and a<s.parts[i][1]: return s.parts[i][2]
        lo=s.parts[i][1] if i>=0 else 0
        z=s.img.rfind(b'\xcc',lo,a);return z+1 if z>=0 else lo
    def fn(s,root):
        if root not in s.cache:
            P=s.by.get(root) or [(root,root+0x300)];D={}
            for a,e in P:
                for x in s.md.disasm(s.img[a:e],a):
                    D[x.address]=x
                    if root not in s.by and x.mnemonic in('ret','int3'): break
            s.cache[root]=D
        return s.cache[root]
def looks(s,a):                                   # whether a function called here goes by plugins' indexes itself: then it is followed
    if a not in s.look:
        t=a;k=0
        while 0<=t<len(s.img)-5 and s.img[t]==0xE9 and k<4: t=t+5+struct.unpack_from('<i',s.img,t+1)[0];k+=1
        ok=any(b<=t<e for b,e in s.code) and (t in s.by or not any(b<=t<e for b,e,_ in s.parts))
        s.look[a]=t if ok and any(o.type==X.X86_OP_MEM and o.mem.disp in WORDS for x in s.fn(t).values() for o in x.operands) else None
    return s.look[a]
CC={'je':lambda f:f>>6&1,'jb':lambda f:f&1,'jbe':lambda f:f&1|f>>6&1,'js':lambda f:f>>7&1,'jo':lambda f:f>>11&1,'jp':lambda f:f>>2&1,'jl':lambda f:(f>>7^f>>11)&1,'jle':lambda f:(f>>7^f>>11)&1|f>>6&1}
NEG={'jne':'je','jae':'jb','ja':'jbe','jns':'js','jno':'jo','jnp':'jp','jge':'jl','jg':'jle'}
def cond(m,f): return CC[m](f) if m in CC else 1-CC[NEG[m]](f)
class Run:
    def __init__(s,im,root,sites,world,seed,near,finder=False):
        s.im,s.w,s.near,s.seed,s.root=im,world,near,seed,root;s.D=dict(im.fn(root));s.depth=0;s.odd=set();s.written=set();s.extra=NOBJ;s.ev=[];s.known=set();s.kind={};s.rng=random.Random(seed*7919+root);s.n=0;s.nobj=16;s.visits=collections.Counter()
        s.hit=set();s.kept={};s.back={};s.handed=0;s.prev=None;s.hook=collections.defaultdict(list);s.hide={};s.calls=0;s.why='end'
        s.other=world>1;s.third=world==3;s.w=int(world==1)
        for q in sites:
            if q['changes'] or q['use'] in('by index','find'):
                lead=q['lead']+(q['skip'] if q['fixed'] else 0)
                if q['before']: s.hook[q['before']].insert(0,(q,'before'))
                s.hook[q['at']+lead].append((q,'at'))
                if q['use']=='shown' and not q['chooses'] and not q['after'] and q['disp']>=0: s.hide[q['at']+q['lead']+q['skip']]=q
        uc=s.uc=Uc(UC_ARCH_X86,UC_MODE_64)
        uc.mem_map(BASE,len(im.img));uc.mem_write(BASE,im.img);uc.mem_map(STACK,0x40000);uc.mem_map(OBJ,NOBJ*STEP);uc.mem_map(TEB,0x20000)
        uc.mem_write(TEB+0x58,struct.pack('<Q',TEB+0x1000));uc.mem_write(TEB+0x1000,struct.pack('<Q',TEB+0x2000)*64);uc.reg_write(UC_X86_REG_GS_BASE,TEB)
        s.sp=STACK+0x30000;uc.reg_write(UC_X86_REG_RSP,s.sp)
        for i in (3,5,6,7,12,13,14,15): uc.reg_write(G[i],0x4141414100000000+i)
        s.kind[0]='file'
        s.arec=s.rng.choice(RECS)
        hand=next((q for q in sites if q['handed']),None)
        for k,i in enumerate((1,2,8,9)):
            c=s.rng.random();v=s.new(1,k) if c<(.95 if k==0 else .6) else s.val(('form',s.rng.randrange(7))) if c<.76 else s.idx(s.arec) if c<.88 and not finder else s.rng.randrange(4)
            if hand and k: v=s.idx(s.arec)
            uc.reg_write(G[i],v)
        if s.w: s.handed=s.arec[3]
        uc.hook_add(UC_HOOK_CODE,s.code);uc.hook_add(UC_HOOK_MEM_READ,s.read);uc.hook_add(UC_HOOK_MEM_WRITE,s.write);uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED|UC_HOOK_MEM_WRITE_UNMAPPED|UC_HOOK_MEM_FETCH_UNMAPPED,s.bad)
    def idx(s,r): return s.form(r)>>24
    def form(s,r): v=r[3 if s.w else 2];v=v&0xFF000000|r[3]&0xFFFFFF if s.third else v;return MOVE.get(v>>24,v>>24)<<24|v&0xFFFFFF if s.other else v
    def new(s,*key):                              # an object, by where it is asked for: the same in every world
        return OBJ+(16+random.Random(hash((s.seed,)+key)).randrange(NOBJ-48))*STEP
    def mine(s):
        s.extra-=1;return OBJ+s.extra*STEP
    def val(s,a): return s.form(RECS[a[1]])
    def bad(s,uc,acc,a,size,v,_): s.why='memory';return False
    def put(s,a,b): s.uc.mem_write(a,b);s.known.update(range(a,a+len(b)))
    def filekind(s,o):
        n=(o-OBJ)//STEP
        if n<8: return 'ABCDEFGH'[n]
        if n not in s.kind: s.kind[n]=random.Random(s.seed*31+n).choice('AABBBCD')
        return s.kind[n]
    def read(s,uc,acc,a,size,v,_):
        if OBJ<=a<OBJ+NOBJ*STEP or STACK<=a<STACK+0x40000: 
            if a not in s.known: s.make(a,size)
        elif BASE<=a<BASE+len(s.im.img) and size==8 and a not in s.known and any(x<=a-BASE<y for x,y in s.im.data) and struct.unpack('<Q',uc.mem_read(a,8))[0]==0: s.put(a,struct.pack('<Q',s.new(2,a)))
    def make(s,a,size):
        o=OBJ+(a-OBJ)//STEP*STEP if a>=OBJ and a<OBJ+NOBJ*STEP else None;off=a-o if o is not None else None
        r=random.Random(s.seed*1000003+(a^0x5bd1)*31+size)
        def free(at,b):
            for i,c in enumerate(b):
                if at+i not in s.known: s.uc.mem_write(at+i,bytes([c]));s.known.add(at+i)
        if o==LIGHT: return free(o+off//8*8,struct.pack('<Q',fobj('C')))
        if o in(FULL,SHOWNFULL):
            i=off//8;i=i-4 if s.other and i in(9,10) else i;off=off//8*8;f={5:'A' if o==SHOWNFULL or not s.w else 'H',6:'B' if o==SHOWNFULL or not s.w else 'D',7:'D'}.get(i);return free(o+off,struct.pack('<Q',fobj(f) if f else fobj('D')))
        if off is not None and (off in(0x478,0x47A,0x438,0x439,0x460) or (off==0x468 and size==8) or 0x58<=off<0x70 and size==1):
            f=s.filekind(o);i=FILES[f][1 if s.w else 0];i=MOVE.get(i,i) if s.other else i
            free(o+0x478,bytes([i]));free(o+0x47A,struct.pack('<H',FILES[f][2] or 0));free(o+0x438,struct.pack('<I',0x200 if FILES[f][2] is not None else 0));free(o+0x460,struct.pack('<I',2))
            free(o+0x58,(f+'.esp\0').encode());free(o+0x468,struct.pack('<Q',o+0x4000));free(o+0x4000,struct.pack('<QQ',fobj('A'),fobj('B')));return
        if o==SHOWN and hasattr(s,'old') and off not in(0xD70,0xD80,0xD88,0xD98) and OBJ<=s.old<OBJ+NOBJ*STEP: return free(a,s.load(s.old+off,size))
        if off==0xD88 and size==8: return free(a,struct.pack('<Q',LIGHT))
        if off==0xD70 and size==8: return free(a,struct.pack('<Q',SHOWNFULL if o==SHOWN else FULL))
        if off in(0xD80,0xD98): return free(a,struct.pack('<I',12))
        if size==8:
            c=r.random();return free(a,struct.pack('<Q',0 if c<.12 else s.new(3,a if o!=SHOWN else getattr(s,'old',0)+off)))
        if size>8:
            return free(a,b''.join(struct.pack('<Q',s.new(4,a,k)) for k in range(size//8)))
        if size==4 and off==0x14 or size==1 and a%4==3: return free(a&~3,struct.pack('<I',s.val(('form',r.randrange(7)))))
        if size==4:
            c=r.random();return free(a,struct.pack('<I',s.val(('form',r.randrange(7))) if c<.3 else 0x2345 if c<.65 else r.randrange(4)))
        free(a,r.randrange(4).to_bytes(size,'little'))
    def write(s,uc,acc,a,size,v,_):
        s.known.update(range(a,a+size));s.written.update(range(a&~7,a+size,8))
        if not STACK<=a<STACK+0x40000: s.ev.append(('w',s.prev,a,size,v&((1<<8*size)-1)))
    def reg(s,i): return s.uc.reg_read(G[i])
    def set(s,i,v): s.uc.reg_write(G[i],v&(1<<64)-1)
    def where(s,p,skip=0):
        a=None
        if p[0]==1:
            if not p[3]: return ('r',p[1])
            return ('m',s.reg(p[1])+p[4])
        a=s.reg(4)+skip+p[2]
        return ('m',struct.unpack('<Q',s.load(a,8))[0]+p[4]) if p[3] else ('m',a)
    def load(s,a,n):
        if (OBJ<=a<OBJ+NOBJ*STEP or STACK<=a<STACK+0x40000) and a not in s.known: s.make(a,n)
        return bytes(s.uc.mem_read(a,n))
    def get(s,p,n=4):
        k,x=s.where(p);return s.reg(x)&((1<<8*n)-1) if k=='r' else int.from_bytes(s.load(x,n),'little')
    def store(s,p,num):
        k,x=s.where(p)
        if k=='r': v=s.reg(x);s.set(x,v&~0xFFFFFF|num)
        else: v=int.from_bytes(s.load(x,4),'little');s.put(x,struct.pack('<I',v&0xFF000000|num))
    def fid(s,q): return s.kept.get(q['at'],0) if q['before'] else s.get(q['id'])
    def fileat(s,p): return s.filekind(OBJ+(p-OBJ)//STEP*STEP) if OBJ<=p<OBJ+NOBJ*STEP else None
    def differ(s,q):
        a,b=s.get(q['id']),s.get(q['copies24'][0]);return a>>24==b>>24==5 and a in OWNER and b in OWNER and OWNER[a][0]!=OWNER[b][0]
    def handler(s,q,what,pc):
        """in the sharing world: what Redirect.cpp does; gives the address to go on at, or None"""
        u=q['use'];end=q['at']+q['length']
        if what=='before': s.kept[q['at']]=s.reg(q['file'][1]) if u=='join' else s.differ(q) if u=='pair' else s.get(q['id']);return
        s.hit.add(q['at'])
        if u=='hand': s.handed=s.get(q['id']);return
        if u in('owner','number'):
            f=s.fileat(s.reg(q['file'][1])+0);i=FILES[f][1] if f else 0
            if i==5:
                if u=='owner':
                    v=s.fid(q)
                    if v>>24==5 and not(v in OWNER and OWNER[v][0]==f): i^=1
                elif q['id'][0]:
                    num=number(f,s.get(q['id'])&0xFFFFFF)
                    for p in [q['id']]+q['copies24']: s.store(p,num)
            t=q['to']-4*q['high'];cur=s.reg(t);r8=cur>>(8*q['high'])&0xFF
            if q['compares']:
                l,r=(r8,i) if q['swapped'] else (i,r8);x=(l-r)&0xFF
                fl=(l<r)|(bin(x).count('1')%2==0)<<2|((l^r^x)&0x10)|(x==0)<<6|x&0x80|(((l^r)&(l^x)&0x80)!=0)<<11
                s.uc.reg_write(UC_X86_REG_EFLAGS,s.uc.reg_read(UC_X86_REG_EFLAGS)&~0x8D5|fl)
            elif q['address']: s.set(q['to'],s.reg(q['file'][1])+q['disp'])
            elif q['byte']: s.set(t,cur&~(0xFF<<8*q['high'])|i<<8*q['high'])
            else: s.set(q['to'],i<<12 if q['wide'] and i==5 else i)
            return end
        if u=='pair':
            differ=s.kept.get(q['at'],False) if q['before'] else s.differ(q)
            if q['mixes']:
                if differ: s.set(q['to'],s.reg(q['to'])|0x1000000)
                return
            m=0xFF if q['byte'] else 0xFFFFFFFF;t=0x80 if q['byte'] else 0x80000000;l=s.reg(q['to'])&m;r=s.reg(q['position'])&m
            if l==r and differ: l^=1
            x=(l-r)&m;fl=(l<r)|(bin(x&255).count('1')%2==0)<<2|((l^r^x)&0x10)|(x==0)<<6|(0x80 if x&t else 0)|(0x800 if (l^r)&(l^x)&t else 0)
            s.uc.reg_write(UC_X86_REG_EFLAGS,s.uc.reg_read(UC_X86_REG_EFLAGS)&~0x8D5|fl);return pc+q['skip']
        if u=='tag': s.set(q['to'],tag(s.fileat(s.reg(q['file'][1]))));return end
        if u=='join':
            if s.reg(q['to'])>>32 or (not q['fixed'] and q['id'][0]==1 and s.reg(q['id'][1])>>32): s.odd.add((pc,'put together with an address'))
            v=s.reg(q['to'])&0xFFFFFFFF;p=s.kept.get(q['at'],0) if q['before'] else s.get(q['file'],8);f=s.fileat(p) if p else None
            if q['fixed']:
                if v>>24==5 and f in('A','B'): s.set(q['to'],v&0xFF000000|number(f,v&0xFFFFFF))
                return
            if (q['alone'] or (v>>24==5 and not v&0xFFFFFF)) and f in('A','B'):
                n=s.get(q['id'])
                if q['sumLength']: s.back[pc+q['sumLength']]=(s.where(q['id']),n)
                s.store(q['id'],number(f,n&0xFFFFFF))
            return pc+q['skip'] if q['skip'] else None
        if u=='original':
            if q['mask']!=0xFF and s.reg(q['mask'])&0xFFF!=0xFFF: s.odd.add((pc,'the mask is %X'%(s.reg(q['mask'])&0xFFFFFFFF)))
            v=s.get(q['id']);m=q['disp']&0xFFFFFFFF if q['mask']==0xFF else s.reg(q['mask'])&0xFFFFFFFF
            n=(OWNER[v][1] if v>>24==5 and v in OWNER else v)&m;s.set(q['to'],n)
            s.uc.reg_write(UC_X86_REG_EFLAGS,s.uc.reg_read(UC_X86_REG_EFLAGS)&~0x8D5|(n==0)<<6|(bin(n&255).count('1')%2==0)<<2|n>>24&0x80);return pc+q['skip']
        if u=='shown':
            if q['chooses']:
                d=s.get(q['file'],8);s.set(0,(SHOWN-d if s.w else 0)+q['disp']);s.kind['data',d]=1;return end
            if q['after']:
                if s.reg(q['to'])==FULL: s.set(q['to'],SHOWNFULL)
                return
            r=q['file'][1]
            s.old=s.reg(r) if s.reg(r)!=SHOWN else getattr(s,'old',DATA);s.set(r,SHOWN);return
        if u=='position':
            v=s.handed if q['handed'] else s.fid(q);w=(s.reg(q['file'][1])+(s.reg(q['offset']) if q['sum'] else q['disp']))&(1<<64)-1
            l=int.from_bytes(s.load(w,8),'little');i=s.reg(q['position']);i=i&0xFF if q['handed'] else i
            if i==v>>24==5 and v in OWNER: a=s.mine();s.put(a,struct.pack('<Q',fobj(OWNER[v][0])));l=a-i*8
            if q['copies']:
                a=s.mine();s.put(a,struct.pack('<Q',l)+s.load(w+8,40));s.set(q['offset'] if q['sum'] else q['file'][1],a-(s.reg(q['file'][1]) if q['sum'] else 0));return
            s.set(q['to'],l);return end
    def code(s,uc,pc,size,_):
        pc-=BASE;x=s.D.get(pc);s.n+=1
        if x is None or s.n>4000: s.why='left' if x is None else 'long';uc.emu_stop();return
        if s.w and pc in s.hide and hasattr(s,'old'):
            q=s.hide[pc]
        if pc in s.back:
            (k,to),n=s.back.pop(pc)
            if k=='r': s.set(to,n)
            else: s.put(to,struct.pack('<I',n))
        finder=None
        for q,what in s.hook.get(pc,()):
            if q['use'] in('by index','find') and what=='at': finder=q;continue
            if not s.w and not q['chooses']:
                if what=='before': s.kept[q['at']]=s.get(q['id']) if q['id'][0] and q['use']!='pair' else 0
                continue
            to=s.handler(q,what,pc)
            if to is not None and to!=pc: s.uc.reg_write(UC_X86_REG_RIP,BASE+to);s.prev=pc;return
        s.visits[pc]+=1;m=x.mnemonic
        if m=='call' or (m=='jmp' and x.operands[0].type!=X.X86_OP_IMM) or (m=='jmp' and x.operands[0].imm not in s.D):
            t=looks(s.im,x.operands[0].imm) if x.operands[0].type==X.X86_OP_IMM and s.depth<4 and not finder else None
            if t and m=='call':
                if finder: s.hit.add(finder['at'])
                s.D.update(s.im.fn(t));s.depth+=1;s.prev=pc;return
            args=tuple(s.reg(i) for i in(1,2,8,9));s.ev.append(('c',pc,args));s.calls+=1;r=random.Random(s.seed*131+pc*17+s.calls)
            v=s.new(5,pc,s.calls) if (c:=r.random())<.68 else 0 if c<.78 else r.randrange(4) if c<.92 else s.val(('form',r.randrange(7)))
            if finder:
                s.hit.add(finder['at'])
                if finder['use']=='find':
                    k=s.reg(finder['to'])&0xFFFFFFFF;v=next((fobj(f) for f in 'ABD' if (tag(f) if s.w else MOVE.get(FILES[f][0],FILES[f][0]) if s.other else FILES[f][0])==k),0)
                else:
                    i=s.fid(finder);rec=OWNER.get(i) if s.w else next((q for q in RECS if s.form(q)==i),None)
                    if not s.w and not any((a&0xFF)==i>>24 for a in args): s.ev.append(('x',pc,'the finder is not given the first byte of the FormID meant'))
                    v=fobj(rec[0]) if rec and rec[0] else 0
            if m=='jmp': s.why='end';uc.emu_stop();return
            for a in args:
                if s.reg(4)<=a<STACK+0x40000 and r.random()<.5: s.known-=set(range(a&~7,(a&~7)+16))
            for k,i in enumerate((1,2,8,9,10,11)): s.set(i,0x4242424200000000+k*16)
            s.set(0,v);s.prev=pc;s.uc.reg_write(UC_X86_REG_RIP,BASE+pc+size);return
        if m[0]=='j' and m!='jmp' and x.operands and x.operands[0].type==X.X86_OP_IMM and (m in CC or m in NEG):
            c=cond(m,uc.reg_read(UC_X86_REG_EFLAGS));s.ev.append(('b',pc,c));t=x.operands[0].imm;nx=pc+size
            r=random.Random(s.seed*77+pc*3+s.visits[pc]);dt,dn=s.near.get(t,9999),s.near.get(nx,9999);want=c
            if s.visits[pc]<4 and dt!=dn and r.random()<.75: want=int(dt<dn)
            elif s.visits[pc]>=4: want=1-c if s.visits[pc]%2 else c
            if want!=c:
                p=s.D.get(s.prev)
                if p is not None and p.mnemonic=='test' and len(p.operands)==2 and p.operands[0].type==X.X86_OP_REG and p.operands[0].reg==p.operands[1].reg and p.operands[0].size==8 and m in('je','jne') and uc.reg_read(p.operands[0].reg)==0: uc.reg_write(p.operands[0].reg,s.new(6,pc,s.visits[pc]))
                if t not in s.D and want: want=0
                s.prev=pc;uc.reg_write(UC_X86_REG_RIP,BASE+(t if want else nx));return
        if m=='ret' and s.depth: s.depth-=1;s.prev=pc;return
        if m=='ret': s.ev.append(('r',pc,s.reg(0)));s.why='end';uc.emu_stop();return
        if m in('int3','ud2','syscall') : s.why='stop';uc.emu_stop();return
        s.prev=pc
    def go(s):
        try: s.uc.emu_start(BASE+s.root,0,count=0)
        except UcError as e: s.why='memory' if s.why=='end' else s.why
        return s
PAIR={}
for g,r,u,v in RECS:
    PAIR.setdefault(u,set()).add(v)
IDX={(5,5),(6,5),(5,TAG['A']),(6,TAG['B']),(7,7)}
def same(u,v,n):
    k=same0(u,v,n)
    if k!='yes' and n>=4 and u>>32==v>>32:  # a FormID that was counted on from
        for i in range(-16,17):
            if (v+i)&0xFFFFFFFF in PAIR.get((u+i)&0xFFFFFFFF,()): return 'yes'
    return k
def same0(u,v,n):
    if u==v: return 'yes'
    if (u,v)==(FULL,SHOWNFULL) or (SHOWN<=v<SHOWN+STEP and u%STEP==v%STEP): return 'yes'
    hi=u>>32
    if hi!=v>>32: return 'no'
    a,b=u&0xFFFFFFFF,v&0xFFFFFFFF
    if b in PAIR.get(a,()) or (a,b) in IDX: return 'yes'
    if a>>24==6 and b>>24==5 and a&0xFFFFFF==b&0xFFFFFF and b&0xFFFFFF not in(0x2345,0x1234): return 'yes'
    if a>>24==6 and b>>24==5 and a&0xFFFFFF==b&0xFFFFFF==0: return 'yes'
    if (a>>16,b>>16)==(6<<8,5<<8) and a&0xFFFF==0: return 'yes'
    if (a>>8,b>>8)==(6,5) or (a>>12,b>>12)==(6,5): return 'yes'
    if (a&0xFFFFFF) in(0x2345,) and (b&0xFFFFFF) in(0xFFFFFF,0xFFFFFE): return 'number' if a>>24==b>>24 else 'no'
    if (a>>24,b>>24)==(12,10) or (a>>24==b>>24 and a>>24 not in(0,5) and a&0xFFFFFF==0x2345): return 'yes'  # a FormID, taken for a number, on another plugin's index
    if a>>24 in(5,6) and b in(0,0x5000000): return 'yes'  # a number of no record
    return 'no'
MOVE={5:9,6:10}
def moved(u,v,n):                                 # the same in a world where only the load order is another
    if u==v or (u,v) in MOVE.items(): return 'yes'
    if u>>32!=v>>32: return 'no'
    a,b=u&0xFFFFFFFF,v&0xFFFFFFFF
    for k in (24,16,12,8):
        if MOVE.get(a>>k)==b>>k and a&((1<<k)-1)==b&((1<<k)-1): return 'yes'
    return 'no'
def moved3(u,v,n):
    k=moved(u,v,n)
    if k=='yes' or u>>32!=v>>32: return k
    a,b=u&0xFFFFFFFF,v&0xFFFFFFFF
    for g,q,x,y in RECS:
        if a==x and b==(MOVE.get(x>>24,x>>24)<<24|y&0xFFFFFF): return 'yes'
    return 'no'
def compare(U,S,same=same):
    out=[]
    for e,f in zip(U.ev,S.ev):
        if e[:2]!=f[:2]: out.append(('way',f[1],e,f));break
        if e[0]=='b' and e[2]!=f[2]: out.append(('branch',e[1],e[2],f[2]));break
        if e[0]=='x': out.append(('finder',e[1],e[2],''))
        if e[0]=='w':
            if same(e[2],f[2],8)!='yes': out.append(('write where',e[1],hex(e[2]),hex(f[2])))
            elif e[3]>1 and (k:=same(e[4],f[4],e[3]))!='yes': out.append(('write '+k,e[1],hex(e[4]),hex(f[4])))
        if e[0]=='c':
            for i,(p,q) in enumerate(zip(e[2],f[2])):
                if i and p<1<<24 and p==e[2][0]&0xFFFFFF: continue  # left over from the FormID in the first one
                if (k:=same(p,q,8))!='yes': out.append(('argument '+k,e[1],i,hex(p)+' / '+hex(q)));break
        if e[0]=='r' and (k:=same(e[2],f[2],8))!='yes': out.append(('result '+k,e[1],hex(e[2]),hex(f[2])))
    return out
def distances(D,targets):
    back=collections.defaultdict(list)
    for a,x in D.items():
        m=x.mnemonic
        if m!='ret' and m!='jmp' and a+x.size in D: back[a+x.size].append(a)
        if m[0]=='j' and x.operands and x.operands[0].type==X.X86_OP_IMM and x.operands[0].imm in D: back[x.operands[0].imm].append(a)
    d={t:0 for t in targets};todo=collections.deque(targets)
    while todo:
        a=todo.popleft()
        for b in back[a]:
            if b not in d: d[b]=d[a]+1;todo.append(b)
    return d
WORDS=(0x478,0x47A,0xD70,0xD88)
def uses(x):
    return any(o.type==X.X86_OP_MEM and o.mem.disp in WORDS and o.mem.base not in(X.X86_REG_RSP,X.X86_REG_RBP,X.X86_REG_RIP) for o in x.operands) or (x.mnemonic=='shr' and len(x.operands)==2 and x.operands[1].type==X.X86_OP_IMM and x.operands[1].imm==0x18)
def one(args):
    path,sites,seeds,bare=args;im=Image(path);roots=collections.defaultdict(list);out=[];cov=[0,0]
    for q in sites: roots[im.root(q['at'])].append(q)
    for w in WORDS:
        p=struct.pack('<I',w)
        for a,e in im.code:
            i=im.img.find(p,a,e)
            while i>=0:
                roots[im.root(i)];i=im.img.find(p,i+1,e)
    asked={looks(im,q['target']) or im.root(q['target']) for q in sites if q['target']}  # what finds a plugin by an index: its callers are looked at
    n=0;miss=[]
    for root,Q in sorted(roots.items()):
        D=im.fn(root);T=[a for a,x in D.items() if uses(x)]+[q['at'] for q in Q if q['at'] in D]
        if not T or root not in D: continue
        n+=1;bad={};seen=set();plain=set();plain2=set();cov[1]+=len(set(T))
        tries=[(seed,T[seed%len(T)] if seed%3 else None) for seed in range(seeds)];more=0
        while tries or more<12:
            if not tries:                       # those not reached yet
                more+=1;tries=[(1000*more+k,t) for k,t in enumerate(sorted(set(T)-seen))]
                if not tries: break
            if len(tries)&1: gc.collect()       # each try has a copy of the image
            seed,t=tries.pop(0);near=distances(D,[t] if t is not None else T)
            U=Run(im,root,[] if bare else sites,0,seed,near,root in asked).go();S=Run(im,root,[] if bare else sites,1,seed,near,root in asked).go()
            seen|=set(U.visits)&set(T);R=compare(U,S)+[('odd',a,w,'') for a,w in S.odd]
            if not R: continue
            if any(e[0]=='w' and SHOWN<=e[2]<SHOWN+STEP for e in S.ev): continue  # writes where the lists would be: not the game's data, which is all that Redirect.cpp exchanges
            O=Run(im,root,[] if bare else sites,2,seed,near,root in asked).go();plain|={x[1] for x in compare(U,O,moved)}
            if any(x[0].split()[-1] in('no','where','branch') for x in R):
                O=Run(im,root,[] if bare else sites,3,seed,near,root in asked).go();plain2|={x[1] for x in compare(U,O,moved3)}
            for x in R: bad.setdefault((x[0],x[1]),[0,seed,x]);bad[x[0],x[1]][0]+=1
        cov[0]+=len(seen);use={q['at']:q['use'] for q in Q}
        for t in sorted(set(T)-seen): miss.append((t,root,use.get(t,'?')))
        for k,(c,seed,r) in bad.items():
            if k[0]=='odd' or (k[1] not in plain and not(k[1] in plain2 and k[0].split()[-1] in('no','where','branch'))): out.append((os.path.basename(path)[:-4],root,k[0],k[1],c,seed,str(r[2])[:70],str(r[3])[:70]))
    return os.path.basename(path)[:-4],n,cov,out,miss
def main():
    A=[a for a in sys.argv[1:] if a[0]!='-'];seeds=int(sys.argv[sys.argv.index('--seeds')+1]) if '--seeds' in sys.argv else 40
    if '--seeds' in sys.argv: A.remove(str(seeds))
    S=collections.defaultdict(list)
    for l in open(A[1],encoding='utf-8',errors='replace'):
        if l.startswith('SITE '): q=json.loads(l[5:]);S[q['dll']].append(q)
    jobs=[];done=set()
    for p in sorted(glob.glob(A[0]+'/**/*.dll',recursive=True)):
        n=os.path.basename(p)[:-4]
        if n in done or (len(A)>2 and A[2].lower() not in n.lower()): continue
        b=open(p,'rb').read()
        if b'SKSEPlugin_' not in b and not n.startswith('skse64_'): continue
        done.add(n);jobs.append((p,S.get(n,[]),seeds,'--bare' in sys.argv))
    F=C=T=0
    with cf.ProcessPoolExecutor(4) as ex:
        for name,n,cov,out,miss in ex.map(one,jobs):
            if '--missed' in sys.argv:
                for t,root,use in miss: print(f'MISSED {name} {t:X} in {root:X} {use}')
            F+=n;C+=cov[0];T+=cov[1]
            for o in out: print(f'{o[0]} fn {o[1]:X}: {o[2]} at {o[3]:X} ({o[4]}x, seed {o[5]}): {o[6]} | {o[7]}',flush=True)
    print(len(jobs),'DLLs,',F,'functions,',C,'of',T,'places reached')
if __name__=='__main__': main()
