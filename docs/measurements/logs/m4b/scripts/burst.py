# SPDX-License-Identifier: AGPL-3.0-or-later
# one host write of N bytes made of whole SET LADDR commands; every reply checked
import os,pathlib,sys,time,random
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[5]/'host/tools'))
import spinel_probe as s
t=s.SerialTransport(os.environ['ESPPORT'],921600); r=s.Rcp(t); s.settle(r,1.5); r.reset(); rng=random.Random(1)
for size in (128,256,320,384,512,768,1024,2048):
    bad=tot=0; e0=r.stats()['spinel.hdlc_errors']
    for rep in range(30):
        buf=b''; want=[]; k=0
        while True:
            v=rng.randbytes(8); f=s.hdlc_encode(bytes((0x80|(k%14+1),s.SET))+s.pack_uint(s.LADDR)+v)
            if len(buf)+len(f)>size: break
            buf+=f; want.append(v); k+=1
        got=[]; t.write(buf); e=time.time()+.08
        while time.time()<e:
            for fr in r.decoder.feed(t.read(.01)):
                if len(fr)>3 and fr[0]&15 and fr[1]==s.IS: got.append(fr[3:])
        tot+=len(want); bad+=len(want)-sum(1 for v in want if v in got)
    print('write',size,'commands',tot,'lost',bad,'RCP saw bad frames',r.stats()['spinel.hdlc_errors']-e0,flush=True)
