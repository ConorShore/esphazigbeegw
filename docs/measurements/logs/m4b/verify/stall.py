# SPDX-License-Identifier: AGPL-3.0-or-later
import os,pathlib,sys,time,struct
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[5]/'host/tools'))
import spinel_probe as s
t=s.SerialTransport(os.environ['ESPPORT'],921600); r=s.Rcp(t); s.settle(r,1.5); r.reset(); r.start_radio(24); r.set(s.PANID,b'\xcd\xab'); time.sleep(.3)
try: r.send(s.SET,s.pack_uint(s.SADDR)+struct.pack('<H',0xDE04))
except Exception as e: print(e)
e=time.time()+12
while time.time()<e: r.poll(.05)
why=r.reset_seen(); print('last reset',s.STATUS.get(why,why))
print('channel',r.get(s.PHY_CHAN)[0],'enabled',r.get(s.PHY_ENABLED)[0],'pan',r.get(s.PANID).hex(),'short',r.get(s.SADDR).hex())
