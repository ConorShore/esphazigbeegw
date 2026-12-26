// SPDX-License-Identifier: AGPL-3.0-or-later
import {connect} from "node:net"; import {mkdtempSync,rmSync} from "node:fs"; import {tmpdir} from "node:os"; import {join} from "node:path"; import {pathToFileURL} from "node:url";
const Z=join(import.meta.dirname,"../../../../../host/z2m/node_modules/zigbee-on-host/dist/");
const {OTRCPDriver}=await import(pathToFileURL(Z+"drivers/ot-rcp-driver.js")); const {setLogger}=await import(pathToFileURL(Z+"utils/logger.js"));
const CH=Number(process.argv[2]), SECS=Number(process.argv[3]); if (CH===13) process.exit(9);
const text=(m)=>typeof m==="function"?m():m; let c={beaconOut:0,brIn:0}; const t0=Date.now();
const show=(l)=>(m,ns)=>{const x=text(m); if (/key/i.test(x)) return; if (/BEACON|beacon/i.test(x)) {c[x.slice(0,70).replace(/[0-9a-f]{2,}|\d+/gi,"#")]=(c[x.slice(0,70).replace(/[0-9a-f]{2,}|\d+/gi,"#")]||0)+1;} if (l!=="D") console.log(((Date.now()-t0)/1000).toFixed(3),l,ns,x);};
setLogger({debug:show("D"),info:show("I"),warning:show("W"),error:show("E")});
const dir=mkdtempSync(join(tmpdir(),"net-"));
const sock=connect({port:6638,host:"127.0.0.1",noDelay:true}); await new Promise(r=>sock.once("connect",r));
// tcKey is the public default key "ZigBeeAlliance09"; the network key is random
const nop=()=>{}; const d=new OTRCPDriver(sock,{onFatalError:(m)=>console.log("FATAL",m),onMACFrame:nop,onFrame:nop,onGPFrame:nop,onDeviceJoined:(...a)=>console.log("JOINED?!",a),onDeviceRejoined:nop,onDeviceLeft:nop,onDeviceAuthorized:nop},
 {txChannel:CH,ccaBackoffAttempts:1,ccaRetries:4,enableCSMACA:true,headerUpdated:true,reTx:false,securityProcessed:true,txDelay:0,txDelayBaseTime:0,rxChannelAfterTxDone:CH},
 {eui64:0x025a6e6f486f5a11n,panId:0x5a6b,extendedPanId:0x0242424242424211n,channel:CH,nwkUpdateId:0,txPower:5,tcKey:Buffer.from("5a6967426565416c6c69616e63653039","hex"),tcKeyFrameCounter:0,networkKey:Buffer.from(crypto.getRandomValues(new Uint8Array(16))),networkKeyFrameCounter:0,networkKeySequenceNumber:0},join(dir,"net"));
await d.start(); await d.formNetwork(); console.log("network up",d.isNetworkUp,"join allowed", d.context.associationPermit);
await new Promise(r=>setTimeout(r,SECS*1000)); await d.stop(); console.log(c); sock.destroy(); rmSync(dir,{recursive:true}); process.exit(0);
