# SPDX-License-Identifier: AGPL-3.0-or-later
import os,pathlib,sys,time,struct,collections
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[5]/'host/tools'))
import spinel_probe as s
CH=int(sys.argv[1]); assert CH!=13; T=float(sys.argv[2])
t=s.SerialTransport(os.environ['ESPPORT'],921600); r=s.Rcp(t); s.settle(r,1.5); r.reset(); r.start_radio(CH,False)
time.sleep(.1); r.set(s.PANID,struct.pack('<H',0xABCD))
e=time.time()+3
while time.time()<e: r.next_event(.2,s.STREAM_RAW)
print('--- self test on'); a=r.stats(); r.set(s.SADDR,struct.pack('<H',0x5A5A))
c=collections.Counter(); seq=[]; rs=[]
e=time.time()+T
while time.time()<e:
    ev=r.next_event(.2,s.STREAM_RAW)
    if ev:
        f=s.RxFrame(ev[1]); c[(len(f.psdu),f.flags)]+=1; seq.append(f.psdu[2]); rs.append((f.rssi,f.lqi,f.timestamp))
r.set(s.SADDR,b'\xfe\xff'); b=r.stats()
miss=sum((y-x-1)&255 for x,y in zip(seq,seq[1:]))
print('frames',dict(c),'missing seq',miss,'rssi/lqi',collections.Counter(x[:2] for x in rs).most_common(4))
print({k:b[k]-a[k] for k in b if a[k]!=b[k] and k!='ack_slack_min_us'},'slack min',b['ack_slack_min_us'])
e=time.time()+5.2
while time.time()<e: r.next_event(.2,s.STREAM_RAW)
r.stop_radio()
