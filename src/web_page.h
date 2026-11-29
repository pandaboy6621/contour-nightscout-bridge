#pragma once
#include <pgmspace.h>

static const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Contour Bridge</title>
<style>
:root{color-scheme:light dark;--b:#8885;--a:#0a7f6f}
body{font-family:system-ui,sans-serif;max-width:680px;margin:0 auto;padding:1rem;line-height:1.4}
h2{margin:.2rem 0 1rem}h3{margin:1.4rem 0 .3rem}
nav{display:flex;gap:.4rem;margin-bottom:1rem}nav button{flex:1}nav button.on{border-color:var(--a);color:var(--a);font-weight:600}
button{font:inherit;padding:.5rem .8rem;border-radius:8px;border:1px solid var(--b);background:#8881;color:inherit;cursor:pointer}
button.p{background:var(--a);color:#fff;border-color:var(--a)}
section{display:none}section.on{display:block}
label{display:block;margin:.7rem 0 .2rem;font-size:.9rem}
input,select{font:inherit;width:100%;box-sizing:border-box;padding:.45rem;border-radius:6px;border:1px solid var(--b);background:transparent;color:inherit}
input[type=checkbox]{width:auto;margin-right:.4rem}
.card{border:1px solid var(--b);border-radius:10px;padding:.8rem 1rem;margin:.8rem 0}
.pin{border:2px solid #d80}
table{width:100%;border-collapse:collapse}td{padding:4px;border-bottom:1px solid var(--b);vertical-align:top}td:first-child{opacity:.7;width:35%}
pre{background:#8881;padding:8px;font-size:12px;white-space:pre-wrap;max-height:320px;overflow:auto}
.dev{display:flex;justify-content:space-between;align-items:center;gap:.5rem;padding:.55rem 0;border-bottom:1px solid var(--b)}
small,.m{opacity:.7;font-size:.85rem}
</style></head><body>
<h2>Contour Bridge</h2>
<div id=pinbox class="card pin" hidden><b>The meter is pairing.</b> Enter the 6-digit PIN shown on the meter (within ~30 s):
<form onsubmit="return sendPin(event)" style="margin-top:.5rem"><input id=pin inputmode=numeric maxlength=6 autocomplete=off style="font-size:1.6rem;width:9ch"> <button class=p id=pinb>Pair</button></form><div id=pinmsg class=m></div></div>
<nav><button data-t=st>Status</button><button data-t=mt>Meter</button><button data-t=cf>Settings</button></nav>

<section id=st><table id=stt></table><h3>Log</h3><pre id=log></pre></section>

<section id=mt>
<div class=card>Selected meter: <b id=cur></b></div>
<p class=m>Put the meter in Bluetooth pairing mode, then scan. Pick your meter; when it shows a PIN, type it into the box that appears at the top of this page.</p>
<button class=p id=scanb onclick=scan()>Scan for meters</button>
<label style="display:inline-block"><input type=checkbox id=all>Show all BLE devices</label>
<div id=devs></div>
<p><button onclick="pick('','')">Use automatic (first Contour found)</button> <button onclick=forget()>Forget pairing</button></p>
<h3>Readings on the meter</h3>
<p>Stored on meter: <b id=mcount>unknown until next sync</b></p>
<p class=m>The meter keeps about 800 readings and overwrites the oldest when full. Deleting runs at the next sync, only after every reading has reached Nightscout.</p>
<p><button id=delb onclick=mdel()>Delete all readings from meter</button> <small id=delmsg></small></p>
</section>

<section id=cf><form id=cfgf onsubmit="return saveCfg(event)">
<h3>Wi-Fi</h3>
<label>Network name</label><select id=netsel hidden></select><input name=ssid id=ssid autocomplete=off autocapitalize=off placeholder="Type it, or tap Scan Wi-Fi">
<p><button type=button onclick=wscan()>Scan Wi-Fi</button> <small id=wsr></small></p>
<label>Password <small id=ph></small></label><input name=pass type=password autocomplete=new-password>
<h3>Nightscout</h3>
<label>Site URL</label><input name=ns_url placeholder="https://my-site.example.com" autocomplete=off>
<label>Access token (recommended) or API_SECRET <small id=sh></small></label><input name=ns_secret type=password autocomplete=off>
<p><button type=button onclick=nstest()>Test connection</button></p><pre id=nsr hidden></pre>
<label><input type=checkbox name=treat value=1>Upload as "BG Check" treatment</label>
<label><input type=checkbox name=mbg value=1>Upload as "mbg" entry</label>
<label>On first sync, ignore readings older than (hours)</label><input name=backfill type=number min=0 max=8760>
<h3>Alerts</h3>
<p class=m>Get a message (for example through n8n → Discord) when the meter's clock drifts. Leave the URL blank to turn alerts off.</p>
<label>Alert webhook URL</label><input name=alert_url placeholder="https://n8n.example.com/webhook/..." autocomplete=off>
<label>Alert when the meter clock is off by at least (minutes)</label><input name=alert_min type=number min=1 max=600>
<p><button type=button onclick=alertTest()>Send test alert</button> <small id=atr></small></p>
<h3>Meter clock timezone</h3>
<label>Timezone</label><select id=tzs></select>
<label>POSIX TZ string</label><input name=tz id=tz autocomplete=off>
<p><button class=p>Save</button> <small id=sv></small></p>
</form></section>

<script>
const $=i=>document.getElementById(i);
const esc=s=>String(s??'').replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));
const j=(u,o)=>fetch(u,o).then(r=>r.json());
const post=(u,d)=>j(u,{method:'POST',body:new URLSearchParams(d)});
const TZ=[["UTC","UTC0","UTC"],["London / Lisbon","GMT0BST,M3.5.0/1,M10.5.0","Europe/London"],["Dublin","GMT0IST,M3.5.0/1,M10.5.0","Europe/Dublin"],
["Central Europe (Paris, Berlin)","CET-1CEST,M3.5.0,M10.5.0/3","Europe/Paris"],["Eastern Europe (Athens, Helsinki)","EET-2EEST,M3.5.0/3,M10.5.0/4","Europe/Athens"],
["Moscow","MSK-3","Europe/Moscow"],["Dubai","<+04>-4","Asia/Dubai"],["India","IST-5:30","Asia/Kolkata"],["Singapore","<+08>-8","Asia/Singapore"],
["China","CST-8","Asia/Shanghai"],["Japan","JST-9","Asia/Tokyo"],["Perth","AWST-8","Australia/Perth"],["Darwin","ACST-9:30","Australia/Darwin"],
["Adelaide","ACST-9:30ACDT,M10.1.0,M4.1.0/3","Australia/Adelaide"],["Brisbane","AEST-10","Australia/Brisbane"],
["Sydney / Melbourne / Canberra","AEST-10AEDT,M10.1.0,M4.1.0/3","Australia/Sydney"],["Hobart","AEST-10AEDT,M10.1.0,M4.1.0/3","Australia/Hobart"],
["Auckland","NZST-12NZDT,M9.5.0,M4.1.0/3","Pacific/Auckland"],["Honolulu","HST10","Pacific/Honolulu"],["Anchorage","AKST9AKDT,M3.2.0,M11.1.0","America/Anchorage"],
["Los Angeles / Vancouver","PST8PDT,M3.2.0,M11.1.0","America/Los_Angeles"],["Denver","MST7MDT,M3.2.0,M11.1.0","America/Denver"],["Phoenix","MST7","America/Phoenix"],
["Chicago","CST6CDT,M3.2.0,M11.1.0","America/Chicago"],["New York / Toronto","EST5EDT,M3.2.0,M11.1.0","America/New_York"],["São Paulo","<-03>3","America/Sao_Paulo"]];
$('tzs').innerHTML='<option value="">Custom…</option>'+TZ.map(t=>`<option value="${esc(t[1])}">${esc(t[0])}</option>`).join('');
$('tzs').onchange=e=>{if(e.target.value)$('tz').value=e.target.value};
$('tz').oninput=()=>{$('tzs').value=TZ.some(t=>t[1]==$('tz').value)?$('tz').value:''};
function tab(t){document.querySelectorAll('section').forEach(s=>s.classList.toggle('on',s.id==t));
 document.querySelectorAll('nav button').forEach(b=>b.classList.toggle('on',b.dataset.t==t));history.replaceState(null,'','#'+t)}
document.querySelectorAll('nav button').forEach(b=>b.onclick=()=>tab(b.dataset.t));
let first=true;
async function poll(){try{const s=await j('/api/status');
 const wasHidden=$('pinbox').hidden;$('pinbox').hidden=!s.pin;if(s.pin&&wasHidden){$('pinmsg').textContent='';$('pin').focus()}
 const w=s.wifi;
 const rows=[['State',s.state],['Wi-Fi',w.connected?`${w.ssid} · ${w.ip} · ${w.rssi} dBm`:(w.ssid?`connecting to ${w.ssid}…`:'not set up')],
  ['Setup hotspot',w.ap?`on (${w.apSsid}, ${w.apIp})`:'off'],['Nightscout',s.ns||'not set up'],['Meter',s.meter],['Meter clock',s.meterClock+(s.alertPending?' · alert queued':'')],['Pairing',s.paired?'✓ paired':'not paired — use the Meter tab'],
  ['Last upload',s.lastReading],['Last sync',s.lastSync],['Upload queue',s.queue+(s.queueNext?` (next ${s.queueNext})`:'')],['Free memory',`${s.heap} B (largest block ${s.heapMaxBlock} B)`],['Last record #',s.lastSeq],['Firmware',s.version]];
 $('stt').innerHTML=rows.map(r=>`<tr><td>${r[0]}</td><td>${esc(r[1])}</td></tr>`).join('');
 $('log').textContent=s.log.join('\n');$('mcount').textContent=s.meterCount>=0?s.meterCount+' (of ~800)':'unknown until next sync';
 $('delb').dataset.pending=s.deletePending?'1':'';$('delb').textContent=s.deletePending?'Cancel pending delete':'Delete all readings from meter';
 $('delmsg').textContent=s.deletePending?'Will delete at next sync (turn the meter on or take a reading)':'';
 $('cur').textContent=s.meter+(s.paired?' · ✓ paired':' · not paired');if(s.pinMsg&&!s.pin&&!wasHidden)$('pinmsg').textContent=s.pinMsg;
 if(first){first=false;const h=location.hash.slice(1);tab(['st','mt','cf'].includes(h)?h:(s.configured?'st':'cf'))}
}catch(e){}setTimeout(poll,2000)}
async function sendPin(e){e.preventDefault();const v=$('pin').value.replace(/\D/g,'');
 if(v.length!=6){$('pinmsg').textContent='Enter all 6 digits';return false}
 $('pinb').disabled=true;$('pinmsg').textContent='Sending…';
 try{const r=await post('/api/pin',{pin:v});$('pinmsg').textContent=r.msg||(r.ok?'PIN sent':'Not accepted');if(r.ok)$('pin').value=''}
 catch(err){$('pinmsg').textContent='Could not reach the bridge, try again'}
 $('pinb').disabled=false;return false}
async function scan(){$('scanb').disabled=true;$('devs').innerHTML='<p class=m>Scanning for 10 seconds…</p>';
 await post('/api/scan',{all:$('all').checked?1:0});
 for(;;){await new Promise(r=>setTimeout(r,1000));const r=await j('/api/scan');renderDevs(r.devices,r.scanning);if(!r.scanning)break}
 $('scanb').disabled=false}
function renderDevs(d,scanning){
 if(!d.length){$('devs').innerHTML=`<p class=m>${scanning?'Scanning…':'Nothing found. Is the meter in pairing mode?'}</p>`;return}
 d.sort((a,b)=>b.glucose-a.glucose||b.rssi-a.rssi);
 $('devs').innerHTML=d.map((x,i)=>`<div class=dev><div><b>${esc(x.name||'(no name)')}</b>${x.glucose?' · glucose meter':''}<br><small>${esc(x.addr)} · ${x.rssi} dBm</small></div><button data-i=${i}>Use this</button></div>`).join('');
 $('devs').querySelectorAll('button').forEach(b=>b.onclick=()=>pick(d[b.dataset.i].addr,d[b.dataset.i].name))}
async function pick(addr,name){await post('/api/meter',{addr,name});$('devs').innerHTML=addr?'<p class=m>Saved. Waiting for the meter to connect; enter the PIN when asked.</p>':'';poll()}
async function mdel(){const p=$('delb').dataset.pending=='1';
 if(!p&&!confirm('Delete ALL readings stored on the meter? This happens at the next sync, after everything is uploaded, and cannot be undone.'))return;
 await post('/api/meterdelete',p?{cancel:1}:{});poll()}
async function forget(){if(confirm('Forget the paired meter? You will need to pair it again.'))await post('/api/forget',{})}
async function loadCfg(){const c=await j('/api/config');const f=$('cfgf');
 f.ssid.value=c.ssid;f.ns_url.value=c.ns_url;f.treat.checked=c.treat;f.mbg.checked=c.mbg;f.backfill.value=c.backfill;f.alert_url.value=c.alert_url||'';f.alert_min.value=c.alert_min||10;
 $('ph').textContent=c.hasPass?'(leave blank to keep the saved one)':'';$('sh').textContent=c.hasSecret?'(leave blank to keep the saved one)':'';
 let tz=c.tz;if(!tz){const z=Intl.DateTimeFormat().resolvedOptions().timeZone;const m=TZ.find(t=>t[2]==z);if(m)tz=m[1]}
 $('tz').value=tz||'';$('tz').oninput()}
async function wscan(){$('wsr').textContent='scanning…';const r=await j('/api/wifiscan');r.sort((a,b)=>b.rssi-a.rssi);
 const sel=$('netsel');sel.innerHTML='<option value="">Choose a network ('+r.length+' found)…</option>'+r.map(n=>`<option value="${esc(n.ssid)}">${esc(n.ssid)} · ${n.rssi} dBm${n.secure?'':' · open'}</option>`).join('');
 sel.hidden=false;sel.onchange=()=>{if(sel.value)$('ssid').value=sel.value};$('wsr').textContent=''}
async function nstest(){const f=$('cfgf');$('nsr').hidden=false;$('nsr').textContent='testing…';
 const r=await post('/api/nstest',{ns_url:f.ns_url.value,ns_secret:f.ns_secret.value});$('nsr').textContent=r.result}
async function alertTest(){$('atr').textContent='…';const r=await post('/api/alerttest',{});$('atr').textContent=r.msg}
async function saveCfg(e){e.preventDefault();const f=$('cfgf');const d=new URLSearchParams(new FormData(f));
 $('sv').textContent='saving…';const r=await j('/api/config',{method:'POST',body:d});
 $('sv').textContent=r.restart?'Saved. Restarting to join Wi-Fi: reconnect your phone to that network and open http://'+r.host+'.local':'Saved.';
 f.pass.value='';f.ns_secret.value='';if(!r.restart)loadCfg();return false}
loadCfg();poll();
</script></body></html>)HTML";
