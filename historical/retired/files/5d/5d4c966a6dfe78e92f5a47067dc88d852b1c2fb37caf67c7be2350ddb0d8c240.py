import struct,sys
from pathlib import Path
w=struct.unpack('<%dI'%((p:=Path('F:/Games/2X2Navi/shader-cache')/(sys.argv[1]+'.spv')).stat().st_size//4),p.read_bytes());defs={};stores={};i=5;names={}
noresult={0,3,4,5,6,8,10,14,15,16,17,56,62,63,64,71,72,73,74,75,99,218,219,220,221,224,225,228,246,247,249,250,251,252,253,254,255,256,257,317,319,330}
while i<len(w):
 n,op=w[i]>>16,w[i]&65535;a=w[i+1:i+n]
 if op not in noresult:defs[a[0] if op in range(19,40) or op in [7,11,248] else a[1]]=(op,a,i)
 if op==62:stores.setdefault(a[0],[]).append((a[1],i))
 if op==5:names[a[0]]=struct.pack('<%dI'%(len(a)-1),*a[1:]).split(b'\0')[0].decode()
 i+=n
ops={43:'C',61:'load',62:'store',65:'access',124:'cast',113:'uconv',114:'sconv',128:'add',130:'sub',132:'mul',194:'shr',195:'ashr',196:'shl',197:'or',198:'xor',199:'and',169:'select',120:'ptr',170:'eq',171:'ne',172:'ugt',173:'sgt',174:'uge',175:'sge',176:'ult',177:'slt',178:'ule',179:'sle',164:'leq',165:'lne',166:'lor',167:'land',168:'lnot',245:'phi',59:'var',234:'atomicadd',239:'atomicmax'}
def tree(x,depth=0,seen=None):
 seen=seen or set();r=defs.get(x)
 if not r:return str(x)
 op,a,i=r
 if op==43:return hex(a[2])
 if depth>15 or x in seen:return names.get(x,f'%{x}')
 seen=seen|{x}
 if op==59:return names.get(x,f'var{x}')
 if op==61 and a[2] in stores:
  ss=[(q,j) for q,j in stores[a[2]] if j<i]
  return f'%{x}='+('['+','.join(tree(q,depth+1,seen) for q,j in ss[-4:])+']')
 return f'%{x}:'+ops.get(op,str(op))+'('+','.join(tree(q,depth+1,seen) for q in a[2:])+')'
for id in sys.argv[2:]:print(id,tree(int(id)))
