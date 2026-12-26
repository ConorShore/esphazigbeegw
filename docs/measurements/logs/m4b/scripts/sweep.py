# SPDX-License-Identifier: AGPL-3.0-or-later
import os,pathlib,sys,time
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[5]/'host/tools'))
import spinel_probe as s
dw=float(sys.argv[1]); chs=s.channels_arg(sys.argv[2]) if len(sys.argv)>2 else range(11,27)
t=s.SerialTransport(os.environ['ESPPORT'],921600); r=s.Rcp(t); s.settle(r,1.5); r.reset(); r.start_radio(11,True)
for c in chs:
    a=r.stats(); r.set(s.PHY_CHAN,bytes((c,))); e=time.time()+dw; n=0; rs=[]
    while time.time()<e:
        ev=r.next_event(max(0,e-time.time()),s.STREAM_RAW)
        if ev:
            f=s.RxFrame(ev[1]); n+=1; rs.append(int.from_bytes(r.get(s.PHY_RSSI),signed=True))
            print(f"ch{c} t={f.timestamp/1e6:.6f} rssi {f.rssi} lqi {f.lqi} fch {f.channel} {f.psdu.hex()[:70]}",flush=True)
    b=r.stats(); print('ch',c,'frames',n,'good',b['rx_good']-a['rx_good'],'badfcs',b['rx_bad_fcs']-a['rx_bad_fcs'],flush=True)
r.stop_radio()
