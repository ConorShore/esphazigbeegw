# SPDX-License-Identifier: AGPL-3.0-or-later
import os,pathlib,sys,time,struct
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[5]/'host/tools'))
import spinel_probe as s
baud=int(sys.argv[1])
t=s.SerialTransport(os.environ['ESPPORT'],baud)
for kind,name in ((1,'abort()'),(2,'interrupt watchdog'),(3,'core 1 watch -> esp_restart')):
    r=s.Rcp(t); s.settle(r,1.5); r.reset(); r.start_radio(24); r.set(s.PANID,b'\xcd\xab'); time.sleep(.3); r.events.clear()
    t0=time.time(); 
    try: r.send(s.SET,s.pack_uint(s.SADDR)+struct.pack('<H',0xDE00+kind))
    except Exception as e: print(e)
    why=None
    while time.time()-t0<6 and why is None: r.poll(.05); why=r.reset_seen()
    dt=time.time()-t0
    if why is None: print(name,'NO RESET SEEN'); continue
    print(name,'->',s.STATUS.get(why,why),'after %.2f s'%dt,'channel',r.get(s.PHY_CHAN)[0],'enabled',r.get(s.PHY_ENABLED)[0],'pan',r.get(s.PANID).hex(),'raw',r.get(s.RAW_STREAM)[0],'rssi',int.from_bytes(r.get(s.PHY_RSSI),signed=True),flush=True)
