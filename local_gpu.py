from pathlib import Path
import re,struct,hashlib,json
def clean(p):
    return re.sub(r'/\*.*?\*/|//[^\n]*','',p.read_text(encoding='utf-8'),flags=re.S)
def words(s):return [int(x.strip(),0) for x in s.split(',') if x.strip()]
def pack(v):return struct.pack('<%dI'%len(v),*v)
def nouveau(gr,files,output):
    table={}
    for p in gr.glob('ctx*.c'):
        for name,body in re.findall(r'(\w+)\[\]\s*=\s*\{(.*?)\};',clean(p),re.S):
            if '_grctx_' in name:table[name]=[x.strip() for x in re.findall(r'\{([^{}]*)\}',body) if x.strip()]
    for i in files:
        if 'nouveau' not in i['license']:continue
        rel=i['path']
        chip=rel.split('/')[1]
        if rel.endswith('csdata.bin'):
            targets=dict(re.findall(r'\.(hub|gpc_0|gpc_1|tpc|ppc)\s*=\s*&?(\w+)_grctx_pack_',clean(gr/('ctx'+chip+'.c'))))
            vectors=[]
            for key,base in [('hub',0),('gpc_0',0x418000),('gpc_1',0x418000),('tpc',0x419800),('ppc',0x41be00)]:
                if key=='ppc' and key not in targets:
                    vectors.append([0xffffffff])
                    continue
                prev=None
                vec=[]
                for name in table[targets[key]+'_grctx_pack_'+key]:
                    for fields in table[name]:
                        addr,count,pitch,value=words(fields)
                        for j in range(count):
                            x=addr-base+j*pitch
                            if vec and x==prev+4 and vec[-1]>>26<31:vec[-1]+=1<<26
                            else:vec.append(x)
                            prev=x
                vectors.append(vec)
            data=pack([0x54445343,1,*map(len,vectors)]+sum(vectors,[]))
        else:
            prefix='hub' if '/fecs_' in rel else 'gpc'
            src,=(gr/'fuc').glob(prefix+chip+'.fuc*.h')
            arrays=dict(re.findall(chip+'_gr'+prefix+r'_(code|data)\[\]\s*=\s*\{(.*?)\};',clean(src),re.S))
            data=pack(words(arrays['code' if rel.endswith('inst.bin') else 'data']))
        if hashlib.sha256(data).hexdigest()!=i['sha256']:raise ValueError(rel)
        p=output/rel
        p.parent.mkdir(parents=True,exist_ok=True)
        p.write_bytes(data)

import tarfile
def prepare_gpu(cache,out):
    base=out/'work/gpu'
    spec=json.loads((Path(__file__).parent/'gpu-inputs.json').read_text())
    extra=spec.pop('extra')
    gr='drivers/gpu/drm/nouveau/nvkm/engine/gr/'
    with tarfile.open(cache/'linux-6.14.tar.xz','r:xz') as tar:
        for i in tar:
            key=i.name.partition('/')[2]
            if not key.startswith(gr) or not i.isfile():continue
            if not re.fullmatch(r'(?:ctx\w+\.c|fuc/\w+\.fuc\d+\.h|fuc/hub\.fuc)',key[len(gr):]):continue
            p=base/key
            p.parent.mkdir(parents=True,exist_ok=True)
            p.write_bytes(tar.extractfile(i).read())
    nouveau(base/gr,spec['files'],base)
    dest={i['path']:(base/i['path'],i['sha256']) for i in spec['files'] if 'nouveau' not in i['license']}
    dest.update({k:(out/'work'/target,h) for k,(target,h) in extra.items()})
    dest.update({k:(base/k,v['sha256']) for k,v in spec['licenses'].items() if 'nouveau' not in k})
    with tarfile.open(cache/'linux-firmware-20261124.tar.xz','r:xz') as tar:
        for info in tar:
            key=info.name.partition('/')[2]
            if key not in dest or not info.isfile():continue
            path,h=dest.pop(key)
            data=tar.extractfile(info).read()
            if hashlib.sha256(data).hexdigest()!=h:raise ValueError(key)
            path.parent.mkdir(parents=True,exist_ok=True)
            path.write_bytes(data)
    if dest:raise ValueError('Missing firmware inputs '+str(list(dest)))
    (base/'MANIFEST.json').write_text(json.dumps(spec),encoding='utf-8')
    return base
