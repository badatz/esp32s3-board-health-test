// web_pages.h - the web pages of the board health test (board_health_test).
// Kept in this separate file on purpose: the Arduino IDE scans only the .ino for functions and inserts its own lines
// there, and text inside a web page could end up changed. Nothing in this file is touched by the IDE.
#pragma once
#include <Arduino.h>

const char PAGE_MAIN[] PROGMEM = R"rawliteral(<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Board health test</title>
<style>
:root{--bg:#0f1420;--card:#182033;--line:#26314a;--text:#e6ebf5;--dim:#8a96b0;--acc:#4fc3f7;--ok:#4caf50;--warn:#ffc107;--bad:#f44336}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font-family:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
header{display:flex;align-items:center;justify-content:space-between;padding:10px 16px;border-bottom:1px solid var(--line)}
h1{font-size:20px;margin:0;color:var(--acc)}
.dot{width:10px;height:10px;border-radius:50%;background:var(--bad);display:inline-block;margin-right:6px}
.dot.on{background:var(--ok)}
main{max-width:1050px;margin:0 auto;padding:12px;display:grid;gap:12px}
.cols2{display:grid;gap:12px;grid-template-columns:3fr 2fr;align-items:start}
@media(max-width:760px){.cols2{grid-template-columns:1fr}}
.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:12px 14px;min-width:0}
.card h2{font-size:11px;letter-spacing:.08em;text-transform:uppercase;color:var(--dim);margin:0 0 8px}
.sub{color:var(--dim);font-size:13px;margin-top:6px}
.bar{height:9px;border-radius:5px;background:var(--line);overflow:hidden;margin-top:8px}
.bar i{display:block;height:100%;width:0;background:var(--acc);transition:width .3s}
.btns{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px}
button,.btn,select{background:#24314f;color:var(--text);border:1px solid var(--line);border-radius:9px;padding:8px 13px;font-size:14px;cursor:pointer;text-decoration:none;font-family:inherit}
button:hover,.btn:hover{border-color:var(--acc)}
.primary{background:var(--acc);color:#0f1420;border-color:var(--acc);font-weight:600}
pre{background:#0b0f18;border-radius:10px;padding:12px;max-height:340px;overflow:auto;font-size:12px;white-space:pre-wrap;margin:12px 0 0;display:none}
dl{display:grid;grid-template-columns:auto 1fr;gap:4px 12px;margin:0;font-size:14px}
dt{color:var(--dim)}dd{margin:0;word-break:break-word}
table{width:100%;border-collapse:collapse;font-size:14px;margin-top:12px}
td{padding:7px 4px;border-bottom:1px solid var(--line);vertical-align:top}
.bd{display:inline-block;min-width:66px;text-align:center;border-radius:6px;padding:2px 6px;font-size:11px;font-weight:700;background:var(--line);color:var(--dim)}
.s1{background:var(--ok);color:#fff}.s2{background:var(--bad);color:#fff}.s3{background:var(--warn);color:#0f1420}.s4{background:#3a4560;color:#c7cfe0}.s5{background:var(--acc);color:#0f1420}
.verdict{font-size:22px;font-weight:800;padding:14px;border-radius:10px;text-align:center;margin-top:12px;color:#fff}
.v1{background:var(--ok)}.v2,.v4{background:var(--bad)}.v3{background:#b7791f}
.now{font-size:16px;font-weight:600}
.frow{display:flex;justify-content:space-between;align-items:center;gap:10px;padding:6px 0;border-bottom:1px solid var(--line);font-size:14px;word-break:break-all}
.frow small{color:var(--dim);margin-left:6px}
.mini .btn,.mini button{padding:4px 10px;font-size:13px}
#toast{position:fixed;left:50%;bottom:20px;transform:translateX(-50%);background:#24314f;border:1px solid var(--acc);padding:10px 18px;border-radius:10px;opacity:0;transition:opacity .3s;pointer-events:none}
#toast.show{opacity:1}
</style></head><body>
<header><h1>Board health test</h1><span class="sub" style="margin:0"><span class="dot" id="dot"></span><span id="conn">connecting</span></span></header>
<main>
<div class="cols2">
<div class="card"><h2>Health test</h2>
<div id="idle"><div class="btns" style="align-items:center;margin-top:0"><span>Length of the main test</span>
<select id="len"><option value="5">5 min</option><option value="10">10 min</option><option value="15">15 min</option><option value="30">30 min (soak)</option><option value="60">60 min (soak)</option></select>
<button class="primary" onclick="start()">&#9654; Start test</button></div>
<div class="sub" id="plan"></div></div>
<div id="run" style="display:none"><div class="now" id="rstage">--</div><div class="bar"><i id="rbar"></i></div><div class="sub" id="rtime"></div>
<div class="btns"><button onclick="stopTest()">&#9632; Stop test</button></div></div>
<div id="verdict"></div>
<div class="btns" id="repbtns" style="display:none"><a class="btn" id="vrep" target="_blank" href="/report">&#128196; View report</a><a class="btn primary" id="drep" href="/report/download">&#11015; Download report</a></div>
<table id="stages"></table></div>
<div class="card"><h2>Board</h2><dl id="board"></dl></div>
</div>
<div class="card"><h2>Saved reports</h2><div id="reps" class="sub">--</div></div>
<div class="card"><h2>Log</h2><div class="btns" style="margin-top:0"><button onclick="viewLog()">&#128196; View log</button><a class="btn" href="/log/download">&#11015; Download log</a>
<button onclick="clearLog()">&#128465; Clear log</button><button onclick="restartBoard()">&#8635; Restart</button><a class="btn" href="/admin">&#9881; Admin</a></div>
<div class="sub" id="logmsg"></div><pre id="log"></pre></div>
</main><div id="toast"></div>
<script>
var logOpen=false,lastRep='?',first=true,offline=0;
document.getElementById('conn').textContent='page script running - asking the board';
function $(i){return document.getElementById(i)}
function toast(t){var e=$('toast');e.textContent=t;e.classList.add('show');clearTimeout(e.tm);e.tm=setTimeout(function(){e.classList.remove('show')},2500)}
function esc(t){var d=document.createElement('div');d.textContent=String(t);return d.innerHTML}
function size(b){if(b>=1073741824)return (b/1073741824).toFixed(1)+' GB';if(b>=1048576)return (b/1048576).toFixed(1)+' MB';if(b<1024)return b+' bytes';return (b/1024).toFixed(0)+' KB'}
function upt(s){var d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return (d?d+'d ':'')+h+'h '+m+'m '+(s%60)+'s'}
function mmss(s){return Math.floor(s/60)+':'+('0'+(s%60)).slice(-2)}
function show(d){
if(first){first=false;$('len').value=d.defmin}
var p=$('len').value;$('plan').textContent=(d.boots>0?'First the board restarts '+d.boots+' times to see if PSRAM is found every time (about 1-2 minutes; this page is offline then and comes back by itself). ':'')+'To cancel during the restarts, hold the BOOT button. Then the main test runs for about '+p+' minutes: CPU on both cores, internal RAM, PSRAM patterns, PSRAM under load, PSRAM while Wi-Fi downloads. At the end a report is saved here.';
var b=[['Chip',d.chip+' rev '+d.rev+' · '+d.cores+' cores · '+d.mhz+' MHz'],['Flash',size(d.flash)],['PSRAM',d.pstot?size(d.psfree)+' free of '+size(d.pstot):'NOT FOUND at this start'],
['Internal RAM',size(d.heap)+' free (lowest '+size(d.heapmin)+')'],['CPU load','core 0: '+(d.c0<0?'--':d.c0+'%')+' · core 1: '+(d.c1<0?'--':d.c1+'%')],['Chip temperature',d.temp.toFixed(1)+' °C'],
['Wi-Fi',d.ap?'own network '+d.ssid:(d.conn?d.ssid+' · '+d.rssi+' dBm':'not connected')],['IP',d.ip],['Storage',(d.sd?'SD card':(d.ff?'board flash':'none'))+' · '+size(d.sfree)+' free'],
['Time',d.time],['Last restart',d.reason],['Uptime',upt(d.up)],['Starts so far',d.life],['Firmware',d.fw+' ('+d.build+')']];
$('board').innerHTML=b.map(function(r){return '<dt>'+r[0]+'</dt><dd>'+esc(r[1])+'</dd>'}).join('');
var run=d.phase==1||d.phase==2;$('idle').style.display=run?'none':'block';$('run').style.display=run?'block':'none';
if(d.phase==2){$('rstage').textContent='Now: '+(d.stage>=0?d.names[d.stage]:'finishing');$('rbar').style.width=d.pct+'%';$('rtime').textContent=mmss(d.el)+' of about '+mmss(d.tot)+' · '+d.pct+'%'+(d.stop?' · stopping...':'')}
var v='';if(d.phase==3&&d.out>0){var tx=['','BOARD HEALTHY','BOARD NOT HEALTHY','TEST NOT COMPLETE (stopped or restarted)','BOARD NOT HEALTHY (it crashed during the test)'][d.out];v='<div class="verdict v'+d.out+'">'+tx+'</div>'}
$('verdict').innerHTML=v;
var t='';if(d.phase>0)for(var i=0;i<d.st.length;i++){var s=d.st[i];t+='<tr><td>'+esc(d.names[i])+(s[3]?'<div class="sub">'+esc(s[3])+'</div>':'')+'</td><td style="text-align:right;white-space:nowrap"><span class="bd s'+s[0]+'">'+['not run','PASS','FAIL','WARN','skipped','running'][s[0]]+'</span>'+(s[1]?'<div class="sub">'+(s[1]/1000).toFixed(0)+' s</div>':'')+'</td></tr>'}
$('stages').innerHTML=t;
$('repbtns').style.display=d.rep?'flex':'none';if(d.rep){$('vrep').href='/report?f='+encodeURIComponent(d.rep);$('drep').href='/report/download?f='+encodeURIComponent(d.rep)}
if(d.rep!=lastRep){lastRep=d.rep;loadReps()}}
var polling=false;
function get(u,ms){var c=new AbortController(),tm=setTimeout(function(){c.abort()},ms||6000);
return fetch(u,{cache:'no-store',signal:c.signal}).then(function(r){clearTimeout(tm);if(!r.ok)throw new Error(u+' answered '+r.status);return r.text()},function(e){clearTimeout(tm);throw new Error(e&&e.name=='AbortError'?u+': no answer in '+((ms||6000)/1000)+' s':u+': no connection')})}
function poll(){
fetch('/status',{cache:'no-store'}).then(function(r){return r.json()}).then(function(d){show(d);$('dot').className='dot on';$('conn').textContent='online'})
.catch(function(e){$('dot').className='dot';$('conn').textContent='offline'+(e&&e.message?' ('+e.message+')':'')})}
function post(u,b){return fetch(u,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b||''})}
function start(){var m=$('len').value;if(!confirm('Start the board health test now ('+m+' minutes plus the restart test)?\nThe board restarts by itself. Keep it powered and on Wi-Fi.'))return;
post('/test/start','m='+m).then(function(r){return r.text().then(function(t){toast(r.ok?'Test started - the board is restarting':t)})}).catch(function(){toast('No connection')})}
function stopTest(){if(!confirm('Stop the test? The report then shows the parts that were done.'))return;post('/test/stop').then(function(){toast('Stopping...')})}
function loadReps(){get('/reports').then(function(t){var d=JSON.parse(t);var l=$('reps');l.innerHTML='';l.className='';
var f=d.files.sort(function(a,b){return a.n<b.n?1:-1});if(!f.length){l.className='sub';l.textContent='No reports yet. Each finished test saves one here ('+d.where+').';return}
f.forEach(function(x){var r=document.createElement('div');r.className='frow';r.innerHTML='<span>'+esc(x.n)+'<small>'+size(x.s)+'</small></span><span class="btns mini" style="margin:0;flex:none"><a class="btn" target="_blank" href="/report?f='+encodeURIComponent(x.n)+'">View</a><a class="btn" href="/report/download?f='+encodeURIComponent(x.n)+'">Download</a><button>Delete</button></span>';
r.querySelector('button').onclick=function(){if(confirm('Delete '+x.n+'?'))post('/report/delete','f='+encodeURIComponent(x.n)).then(function(){loadReps()})};l.appendChild(r)})}).catch(function(){})}
function readLog(){get('/log',8000).then(function(t){var e=$('log'),end=e.scrollTop+e.clientHeight>=e.scrollHeight-20;e.textContent=t;if(end)e.scrollTop=e.scrollHeight}).catch(function(e){$('logmsg').textContent=e.message})}
function viewLog(){logOpen=!logOpen;$('log').style.display=logOpen?'block':'none';if(logOpen){readLog();setTimeout(function(){$('log').scrollTop=1e9},400)}}
function clearLog(){if(!confirm('Clear the log? Everything in it will be deleted (saved reports stay).'))return;post('/logclear').then(function(r){$('logmsg').textContent=r.ok?'Log cleared':'Clearing failed';if(logOpen)readLog()})}
function restartBoard(){if(!confirm('Restart the board now? A running test would stop.'))return;post('/restart').then(function(){toast('Restarting...')})}
setInterval(poll,1000);poll();setInterval(function(){if(logOpen)readLog()},3000);
</script></body></html>)rawliteral";

const char PAGE_ADMIN[] PROGMEM = R"rawliteral(<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Admin</title>
<style>
:root{--bg:#0f1420;--card:#182033;--line:#26314a;--text:#e6ebf5;--dim:#8a96b0;--acc:#4fc3f7}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font-family:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
header{display:flex;align-items:center;justify-content:space-between;padding:10px 16px;border-bottom:1px solid var(--line)}
h1{font-size:20px;margin:0;color:var(--acc)}
main{max-width:600px;margin:0 auto;padding:12px;display:grid;gap:12px}
.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px}
.card h2{font-size:11px;letter-spacing:.08em;text-transform:uppercase;color:var(--dim);margin:0 0 8px}
.sub{color:var(--dim);font-size:13px;margin-top:6px}
.bar{height:9px;border-radius:5px;background:var(--line);overflow:hidden;margin-top:10px}
.bar i{display:block;height:100%;width:0;background:var(--acc);transition:width .2s}
button,.btn{background:#24314f;color:var(--text);border:1px solid var(--line);border-radius:9px;padding:8px 13px;font-size:14px;cursor:pointer;text-decoration:none;font-family:inherit}
.primary{background:var(--acc);color:#0f1420;border-color:var(--acc);font-weight:600}
input[type=file]{color:var(--text);max-width:100%;margin-top:10px;display:block}
</style></head><body>
<header><h1>Admin</h1><a class="btn" href="/">Back</a></header>
<main>
<div class="card"><h2>Firmware</h2><div id="fw">--</div>
<div class="sub">In the Arduino IDE choose <b>Sketch &gt; Export compiled Binary</b>, then pick the main <b>.bin</b> file (not the .bootloader, .partitions or .merged files). An update stops a running test.</div>
<input type="file" id="f" accept=".bin">
<div style="margin-top:10px"><button class="primary" id="b" onclick="up()">&#11014; Upload and restart</button></div>
<div class="bar"><i id="p"></i></div><div class="sub" id="m">Do not power off the board while the update runs.</div></div>
</main>
<script>
function $(i){return document.getElementById(i)}
fetch('/status',{cache:'no-store'}).then(function(r){return r.json()}).then(function(d){$('fw').textContent=d.fw+' (built '+d.build+')';if(!d.otaweb){$('b').disabled=true;$('m').textContent='Web updates are switched off (OTA_WEB 0).'}}).catch(function(){})
function up(){var f=$('f').files[0];if(!f){$('m').textContent='Choose a .bin file first';return}
if(!confirm('Upload '+f.name+' and restart the board?'))return;$('b').disabled=true;
var fd=new FormData();fd.append('fw',f);var x=new XMLHttpRequest();
x.upload.onprogress=function(e){if(e.lengthComputable){var p=Math.round(e.loaded*100/e.total);$('p').style.width=p+'%';$('m').textContent='Uploading '+p+'%'}};
x.onload=function(){if(x.status==200){$('m').textContent='Update successful. The board is restarting...';wait()}else{$('m').textContent='Update failed: '+x.responseText+'. The old firmware is still running.';$('b').disabled=false}};
x.onerror=function(){$('m').textContent='Connection lost during the upload';$('b').disabled=false};
x.open('POST','/update');x.send(fd)}
function wait(){setTimeout(function(){fetch('/status',{cache:'no-store'}).then(function(r){if(r.ok)location.href='/';else wait()}).catch(wait)},3000)}
</script></body></html>)rawliteral";

