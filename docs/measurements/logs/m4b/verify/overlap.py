# SPDX-License-Identifier: AGPL-3.0-or-later
# 14 transmit requests outstanding at once (zoh's maximum), with a receiver running; channel 20
import os,pathlib,sys,time,struct,collections
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[5]/'host/tools'))
import spinel_probe as s
CH=20
t=s.SerialTransport(os.environ['ESPPORT'],921600); r=s.Rcp(t); s.settle(r,1.5); r.reset(); r.start_radio(CH,False); r.timeout=5
a=r.stats(); res=collections.Counter(); lat=[]
for rnd in range(5):
    t0=time.time(); tids=[]
    for i in range(14):
        ar=i%2
        p=s.add_fcs(bytes([0x61 if ar else 0x41,0x88,i])+bytes.fromhex('cdab')+(b'\x34\x12' if ar else b'\xff\xff')+b'\x01\x00hi')
        v=struct.pack('<H',len(p))+p+bytes((CH,1,1,1,1,0,1)); tids.append((r.send(s.SET,s.pack_uint(s.STREAM_RAW)+v),ar)); time.sleep(.001)
    for tid,ar in tids:
        _,rep=r.wait_raw(tid); st=s.unpack_uint(rep)[0]; res[(('broadcast','unicast')[ar],s.STATUS.get(st,st))]+=1
    lat.append(round((time.time()-t0)*1e3))
b=r.stats(); print(dict(res),'ms per round',lat,{k:b[k]-a[k] for k in b if b[k]!=a[k] and 'tx' in k})
# channel change storm between transmissions, never 13
t0=time.time(); n=0; bad=0
while time.time()-t0<10:
    c=(20,25)[n&1]; r.set(s.PHY_CHAN,bytes((c,))); st,_=r.transmit(s.add_fcs(bytes.fromhex('030800ffffffff07')),c); n+=1; bad+=st!=0
    if n>=60: break
print('retune+send',n,'not OK',bad,'in %.1f s'%(time.time()-t0))
r.stop_radio()
