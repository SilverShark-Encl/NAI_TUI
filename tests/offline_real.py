"""Acceptance tests against pinned, downloaded SQLite data. Linux x86_64 only.
Each child runs under seccomp: any socket/connect/send/recv syscall kills it.
No credentials, external network, or image generation are used.
"""
import ctypes
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import time

def forbid_network():
    if platform.system() != 'Linux' or platform.machine() not in {'x86_64', 'amd64'}:
        raise RuntimeError('Network-isolated acceptance test requires Linux x86_64')
    class Filter(ctypes.Structure):
        _fields_ = [('code',ctypes.c_ushort),('jt',ctypes.c_ubyte),('jf',ctypes.c_ubyte),('k',ctypes.c_uint)]
    class Program(ctypes.Structure):
        _fields_ = [('length',ctypes.c_ushort),('filters',ctypes.POINTER(Filter))]
    instructions = [Filter(0x20,0,0,0)]
    for syscall in [41,42,43,44,45,46,47,49,50,53,288,299,307]:
        instructions.extend([Filter(0x15,0,1,syscall),Filter(0x06,0,0,0x80000000)])
    instructions.append(Filter(0x06,0,0,0x7fff0000))
    filters = (Filter * len(instructions))(*instructions)
    program = Program(len(instructions),filters)
    libc = ctypes.CDLL(None,use_errno=True)
    if libc.prctl(38,1,0,0,0) != 0 or libc.prctl(22,2,ctypes.byref(program),0,0) != 0:
        raise RuntimeError('Failed to install network-blocking seccomp filter')

exe = str(Path(sys.argv[1]).resolve())
data = Path(sys.argv[2]).resolve()
files = [data/name for name in ['tag_catalog.db','zh_dictionary.sqlite','cooccurrence.db']]
def digest(path):
    with path.open('rb') as f: return hashlib.file_digest(f,'sha256').hexdigest()
before = [digest(p) for p in files]
env = {k:v for k,v in os.environ.items() if not k.startswith('NAI_')}
env.update(http_proxy='http://127.0.0.1:1',https_proxy='http://127.0.0.1:1')
with tempfile.TemporaryDirectory(prefix='nai-real-offline-') as temp:
    config = Path(temp)/'invalid-api.json'
    config.write_text(json.dumps({'image_url':'invalid-api-url','request_format':'invalid',
        'timeout_seconds':0,'suggest_url':'http://127.0.0.1:1/must-not-be-used'}))
    def run(mode,*args,ok=True):
        started = time.monotonic()
        result = subprocess.run([exe,mode,'--config',str(config),'--data-dir',str(data),*args],
            cwd=temp,env=env,text=True,capture_output=True,timeout=15,preexec_fn=forbid_network)
        assert (result.returncode==0)==ok,(result.args,result.returncode,result.stderr)
        assert result.returncode >= 0, 'Offline command attempted a forbidden network syscall'
        print(f'{mode} {args}: {time.monotonic()-started:.3f}s')
        return json.loads(result.stdout) if ok else result.stderr
    stats=run('data-info')
    assert stats['all_databases_ready'] and stats['fts5']
    expected={'tag_catalog.db':{'tags':221787,'aliases':71504,'tag_search':293291,'zh_translations':517},
        'zh_dictionary.sqlite':{'tags':316346},'cooccurrence.db':{'tags':31060,'edges':6473918}}
    for file,counts in expected.items():
        assert stats['databases'][file]['valid']
        for table,count in counts.items(): assert stats['databases'][file]['counts'][table]==count
    for term in ['blue_h','blue hair','蓝发','aqua_hair']:
        results=run('suggest','--prompt',term,'--limit','20')
        blue=next((v for v in results if v['tag']=='blue_hair'),None)
        assert blue is not None,(term,results)
        assert blue['translation']=='蓝发'
        if term=='aqua_hair': assert blue['matched_alias']=='aqua_hair'
    related=run('related','--prompt','blue_hair','--limit','10')
    assert related and len(related)<=10
    assert all(x['tag']!='blue_hair' and x['count']>0 for x in related)
    alias_related=run('related','--prompt','bluehair','--limit','10')
    assert [x['tag'] for x in related]==[x['tag'] for x in alias_related]
    run('suggest','--prompt','blue_h','--limit','0',ok=False)
    run('suggest','--prompt','blue_h','--limit','101',ok=False)
    run('suggest','--prompt','blue" OR "hair','--limit','10')
assert [digest(p) for p in files]==before,'Offline queries modified source databases'
print('REAL OFFLINE: all datasets, English/Chinese/alias/cooccurrence, readonly hashes, network seccomp: PASS')
