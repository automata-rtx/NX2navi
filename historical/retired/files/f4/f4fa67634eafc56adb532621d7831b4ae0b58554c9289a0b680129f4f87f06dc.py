import struct,sys,os
from pathlib import Path
raw=next(Path(__file__).with_name('next7-workflow').joinpath('effect-inputs/attempt-08').glob(os.environ.get('EFFECT_FAMILY','121c')+'*-0*')).read_bytes()
n=struct.unpack_from('<Q',raw,92)[0];w=struct.unpack_from('<%dI'%n,raw,104);defs={};stores={};instructions=[];block=0;i=5
noresult={0,3,4,5,6,8,10,14,15,16,17,56,62,63,64,71,72,73,74,75,99,218,219,220,221,224,225,228,246,247,249,250,251,252,253,254,255,256,257,317,319,330}
while i<len(w):
 z,op=w[i]>>16,w[i]&65535;a=w[i+1:i+z]
 if op==248:block=a[0]
 instructions.append((i,block,op,a))
 if op not in noresult and len(a)>1:defs[a[0] if op in range(19,40) or op in [7,11,248] else a[1]]=(op,a,i,block)
 if op==62:stores.setdefault(a[0],[]).append((a[1],i,block))
 i+=z
def tree(x,depth=0,seen=None):
 seen=seen or set();r=defs.get(x)
 if not r:return str(x)
 op,a,i,b=r
 if op==43:return hex(a[2])
 if depth>7 or x in seen:return '%'+str(x)
 seen=seen|{x}
 if op==59:return 'local'+str(x)+' stores'+str(stores.get(x,[]))
 if op==12:return '%s:Ext%d(%s)'%(x,a[3],','.join(tree(v,depth+1,seen) for v in a[4:]))
 return '%s:op%d@%d/b%d(%s)'%(x,op,i,b,','.join(tree(v,depth+1,seen) for v in a[2:]))
if __name__=='__main__':
 for x in sys.argv[1:]:
  if ':' in x:
   a,b=map(int,x.split(':'))
   for i,block,op,args in instructions:
    if a<=i<b:print(i,block,op,args)
  else: print(tree(int(x)))
