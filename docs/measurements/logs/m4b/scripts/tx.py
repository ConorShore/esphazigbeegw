# SPDX-License-Identifier: AGPL-3.0-or-later
import os,pathlib,sys,time,struct,collections
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[5]/'host/tools'))
import spinel_probe as s
CH=int(sys.argv[1]); assert CH!=13
t=s.SerialTransport(os.environ['ESPPORT'],921600); r=s.Rcp(t); s.settle(r,1.5); r.reset(); r.start_radio(CH,False)
def st(): return r.stats()
def run(name,psdu,n,**k):
    a=st(); res=collections.Counter(); lat=[]
    for i in range(n):
        p=bytearray(psdu); p[2]=i&255
        t0=time.time(); x,_=r.transmit(s.add_fcs(bytes(p)),CH,**k); lat.append((time.time()-t0)*1e3); res[s.STATUS.get(x,x)]+=1
        time.sleep(.02)
    b=st(); lat.sort()
    print(name,dict(res),'ms median %.1f max %.1f'%(lat[n//2],lat[-1]),{k:b[k]-a[k] for k in b if isinstance(b[k],int) and b[k]!=a[k] and ('tx' in k or 'cca' in k)},flush=True)
br=bytes.fromhex('030800ffffffff07')
run('beacon request, 1 attempt CSMA',br,20)
e=time.time()+1
while time.time()<e:
    ev=r.next_event(.2,s.STREAM_RAW)
    if ev: print('rx',s.RxFrame(ev[1]).psdu.hex())
run('broadcast 100 octets',bytes.fromhex('418800cdabffff0100')+bytes(range(89)),5)
run('broadcast 100 octets no csma',bytes.fromhex('418800cdabffff0100')+bytes(range(89)),5,csma=False)
run('unicast to nobody, 3 retries',bytes.fromhex('618800cdab341201000102030405'),10)
run('unicast to nobody, 0 retries',bytes.fromhex('618800cdab341201000102030405'),5,retries=0)
r.set(s.PHY_CCA,struct.pack('b',-120))
run('threshold -120',br,10)
run('threshold -120, no csma',br,2,csma=False)
r.set(s.PHY_CCA,struct.pack('b',-75))
run('threshold -75 again',br,5)
e=time.time()+5.2
while time.time()<e: r.next_event(.2,s.STREAM_RAW)
r.stop_radio()
