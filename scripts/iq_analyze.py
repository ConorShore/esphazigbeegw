#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Offline analysis of SFD-triggered I/Q dumps (bring-up command "sdump"): amplitude, carrier offset,
noise and chip errors for several chip filters. Needs numpy.  iq_analyze.py LOG (uncompressed)"""
import re,sys,numpy as np
def bursts(p):
    cur=None
    with open(p,errors='replace') as f:
        lines=f.readlines()  # not splitlines(): that also splits at control characters
    for l in lines:
        l=l.strip()  # noqa: PLW2901
        if l.startswith('DUMP ch'):cur=[]
        elif l.startswith('DUMP end'):
            yield np.array(cur,dtype=np.uint32);cur=None
        elif cur is not None and re.fullmatch('[0-9a-f]+',l): cur+=[int(l[k:k+7],16) for k in range(0,len(l),7)]
s10=lambda v:((v.astype(np.int64)+512)&1023)-512
base=[0xd9c3522e,0x8c96077b]
def chips(s):
    b=base[s>>3];n=4*(s&7);w=((b>>n)|(b<<(32-n)))&0xffffffff if n else b
    return np.array([(w>>(31-k))&1 for k in range(32)])*2-1
code=np.array([[0]]) 
def wave(syms):
    c=np.concatenate([chips(s) for s in syms]);n=len(c)*8+8
    x=np.zeros(n,complex);p=np.sin(np.pi*np.arange(16)/16)
    for j,v in enumerate(c): x[j*8:j*8+16]+=v*p*(1 if j%2==0 else 1j)
    return x
ref=wave([0]*8+[7,10])
T=[(chips(s)) for s in range(16)]
trans=[]
for s in range(16):
    w=int(''.join('1' if v>0 else '0' for v in chips(s)),2); trans.append((w^(w>>1)^0x55555555)&0x7fffffff)
def decode(x,at,taps,nsym):
    y=np.convolve(x,taps,'same')
    z=y[at::8]; d=(np.conj(z[:-1])*z[1:]).imag>0
    errs=[];out=[]
    for k in range(nsym):
        seg=d[k*32:k*32+31]
        if len(seg)<31:break
        w=int(''.join('1' if b else '0' for b in seg),2)
        e=[min(bin((w^t)&0x7fffffff).count('1'),99) for t in trans]; out.append(int(np.argmin(e)));errs.append(min(e))
    return out,errs
for n,w in enumerate(bursts(sys.argv[1])):
    x=s10((w>>10)&1023)+1j*s10(w&1023)
    dc=x[:1500].mean(); best=(0,)
    x0=x-dc
    for inv in (0,1):
        r=np.conj(ref) if inv else ref
        for f in range(-160,161,10):
            rr=r*np.exp(2j*np.pi*f*1e3*np.arange(len(r))/16e6)
            c=np.abs(np.correlate(x0,rr,'valid')); k=c.argmax()
            if c[k]>best[0]: best=(c[k],k,f,inv)
    c,k,f,inv=best
    r=np.conj(ref) if inv else ref
    rr=r*np.exp(2j*np.pi*f*1e3*np.arange(len(r))/16e6)
    # piecewise complex gain over symbols of preamble -> channel stability & fine CFO
    seg=x0[k:k+len(r)]; g=[np.vdot(rr[a:a+256],seg[a:a+256])/np.vdot(rr[a:a+256],rr[a:a+256]).real for a in range(0,2560,256)]
    ph=np.unwrap(np.angle(g)); df=np.polyfit(np.arange(10),ph,1)[0]/(2*np.pi*16e-6)
    A=np.abs(g).mean()
    model=np.concatenate([rr[a:a+256]*g[a//256] for a in range(0,2560,256)]); res=seg[:2560]-model
    noise=x0[:max(k-64,256)] if k>400 else x0[:256]
    H=lambda v:(np.abs(np.fft.fftshift(np.fft.fft(v[:len(v)//256*256].reshape(-1,256)*np.hanning(256),axis=1)))**2).mean(0)/(np.hanning(256)**2).sum()
    fr=np.fft.fftshift(np.fft.fftfreq(256,1/16.)); inb=np.abs(fr)<1
    db=lambda p:10*np.log10(max(p,1e-9))
    print(f"#{n} at={k} cfo={f+df/1e3:.0f}kHz inv={inv} A={A:.1f} ({db(A*A):.1f}dB) dc={dc:.1f} noise_wide={db((abs(noise)**2).mean()):.1f} noise_inband2MHz={db(H(noise)[inb].sum()/256):.1f} residual_inband={db(H(res)[inb].sum()/256):.1f} residual_wide={db((abs(res)**2).mean()):.1f} |g|={np.round(np.abs(g),0).astype(int)}")
    y=x0*np.exp(-2j*np.pi*(f*1e3+df)*np.arange(len(x0))/16e6)
    if inv:y=np.conj(y);x1=np.conj(x0)
    else:x1=x0
    ns=(len(x)-k)//256
    tests={'ref: 2+2 of 8 (step2)':np.array([1,0,1,0,1,0,1,0.]),'boxcar 8':np.ones(8),'halfsine 16':np.sin(np.pi*(np.arange(17))/16)}
    for name,t in tests.items():
        r=[]
        for off in (-4,0,4): 
            at=k+8+off
            r.append(sum(decode(x1,at,t,ns)[1][:ns]))
        r2=[sum(decode(y,k+8+o,t,ns)[1][:ns]) for o in (-4,0,4)]
        print(f"   {name:24s} chip errors/sym: {min(r)/ns:.2f}   with CFO removed {min(r2)/ns:.2f}")
