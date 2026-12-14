// SPDX-License-Identifier: Apache-2.0
#include "http_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "battery.h"
#include "board.h"
#include "engine.h"
#include "frontend.h"
#include "pmu.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "logbuf.h"
#include "memstat.h"
#include "lwip/sockets.h"
#include "net.h"
#include "net_usb.h"
#include "rtltcp_server.h"
#include "sdkconfig.h"
#include "settings.h"
#include "sondehub.h"
#include "sondehub_record.h"
#include "tracker.h"
#include "ui_task.h"
#include "ui_view.h"

static const char *TAG = "http";

// A buffer for one answer (free() it). From PSRAM where the board has some:
// plain malloc() only ever takes internal RAM here, which is short on the
// boards with a display and GNSS, and the page asks for several kilobytes of
// status every second.
static void *resp_buf(size_t cap)
{
    return heap_caps_malloc_prefer(cap, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
}

// A long answer, a piece at a time. lwIP copies what is being sent into
// internal RAM, as much as its send buffer takes (32 KB here, for the SDR
// stream): one send of the 30 KB page needs more than the boards with a
// display have free, and fails; a piece is acknowledged and freed before many
// more are queued.
static esp_err_t send_pieces(httpd_req_t *req, const char *p, size_t len)
{
    while (len) {
        const size_t n = len < 1400 ? len : 1400;
        const esp_err_t err = httpd_resp_send_chunk(req, p, (ssize_t)n);
        if (err != ESP_OK) {
            return err;
        }
        p += n;
        len -= n;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

#if defined(CONFIG_FOXNODE_UI_TEST_API) && CONFIG_FOXNODE_UI_TEST_API
#define UI_TEST_API 1
#else
#define UI_TEST_API 0
#endif

static const char INDEX_HTML[] =
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>SDR-FOX node</title><style>"
    ":root{--bg:#f6f7f9;--fg:#15181d;--mut:#5d6672;--card:#fff;--line:#dde1e6;--acc:#d9480f;--ok:#2b8a3e;--bad:#c92a2a}"
    "@media(prefers-color-scheme:dark){:root{--bg:#101215;--fg:#e8eaed;--mut:#9aa3ad;--card:#1a1d21;--line:#2c3138;--acc:#ff7a3d;--ok:#51cf66;--bad:#ff6b6b}}"
    "body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.4 -apple-system,system-ui,sans-serif}"
    "main{max-width:640px;margin:0 auto;padding:16px}h1{font-size:20px;margin:4px 0 12px}"
    "h1 span{color:var(--acc)}section{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:12px 14px;margin:0 0 12px}"
    "h2{font-size:13px;text-transform:uppercase;letter-spacing:.06em;color:var(--mut);margin:0 0 8px}h3{font-size:14px;margin:14px 0 4px}h2+h3{margin-top:0}"
    "dl{display:grid;grid-template-columns:auto 1fr;gap:4px 12px;margin:0}dt{color:var(--mut)}dd{margin:0;font-variant-numeric:tabular-nums}"
    "label{display:block;margin:8px 0 2px;color:var(--mut);font-size:13px}"
    "input,select,button{font:inherit;width:100%;box-sizing:border-box;padding:8px;border-radius:8px;border:1px solid var(--line);background:var(--bg);color:var(--fg)}"
    "button{background:var(--acc);color:#fff;border:0;margin-top:10px;font-weight:600}"
    ".row{display:flex;gap:8px}.row>*{flex:1}.row>div{display:flex;flex-direction:column;justify-content:flex-end}.ok{color:var(--ok)}.bad{color:var(--bad)}"
    ".bar{height:8px;background:var(--line);border-radius:4px;overflow:hidden}.bar i{display:block;height:100%;background:var(--acc)}"
    "a{color:var(--acc)}.ban{border-color:var(--acc)}.note{color:var(--bad);font-size:13px;min-height:1em;margin-top:6px}"
    "canvas{width:100%;max-width:384px;image-rendering:pixelated;background:#000;border-radius:6px;display:block;margin:4px auto}"
    ".sd{border-top:1px solid var(--line);padding:6px 0;margin-top:6px}#trk details{margin-top:8px}#trk summary{color:var(--mut);font-size:13px;cursor:pointer}"
    "small{color:var(--mut)}</style></head><body><main>"
    "<h1>SDR-FOX <span>node</span></h1>"
    "<section id=pend class=ban hidden><b id=pendt></b><button onclick=\"if(confirm('Restart now? Clients drop for a few seconds.'))post('/api/reboot')\">Restart now</button></section>"
    "<section><h2>Link</h2><dl id=link></dl></section>"
    "<section><h2>Signal</h2><div class=bar><i id=snrbar style=width:0></i></div><dl id=sig style=margin-top:8px></dl></section>"
    "<section id=trk hidden><h2>Tracker</h2><dl id=trs></dl><div id=trl></div><div id=trb hidden><form id=tr>"
    "<div class=row><div><label>Decode when no client is connected</label><select name=enabled><option value=1>On</option><option value=0>Off</option></select></div>"
    "<div><label>Decoder runs on</label><select name=core><option value=0>Core 0 (with the network)</option><option value=1>Core 1 (with the radio)</option></select></div></div>"
    "<label>Frequencies (MHz, separated by commas, up to 8)</label><input name=freqs maxlength=120 autocomplete=off autocapitalize=off spellcheck=false placeholder='404.000, 405.300'>"
    "<div class=row><div><label>RS41</label><select name=rs41><option value=1>On</option><option value=0>Off</option></select></div>"
    "<div><label>DFM, M10, M20</label><select name=others><option value=1>On</option><option value=0>Off</option></select></div>"
    "<div id=afw hidden><label>iMet-1/4, SRS-C50</label><select name=afsk><option value=1>On</option><option value=0>Off</option></select></div></div>"
    "<div id=amw hidden><div class=row><div><label>Horus Binary (amateur balloons)</label><select name=horus><option value=1>On</option><option value=0>Off</option></select></div>"
    "<div><label>RTTY (openSTRATOkit)</label><select name=rtty><option value=1>On</option><option value=0>Off</option></select></div></div>"
    "<small>They listen on the frequencies above. With more than one tune, a payload is heard only if its whole packet falls inside one stay: 2 to 10 s for Horus. Raise the stay under More settings.</small></div>"
    "<details><summary>More settings</summary>"
    "<div class=row><div><label>One tune covers frequencies within (Hz)</label><input name=span_hz inputmode=numeric></div>"
    "<div><label>Stay on each tune for (ms)</label><input name=dwell_ms inputmode=numeric></div></div>"
    "<div class=row><div><label>Channel width (Hz)</label><input name=bw_hz inputmode=numeric></div>"
    "<div><label>Demodulator rate</label><select name=demod_96k><option value=0>About 50 kS/s</option><option value=1>About 96 kS/s (wide)</option></select></div></div>"
    "<div class=row><div><label>DC notch in the channel</label><select name=dc_notch><option value=0>Off</option><option value=1>On</option></select></div>"
    "<div><label>Load test: chains on the first frequency (0 = off)</label><input name=repeat inputmode=numeric></div></div></details>"
    "<button>Apply</button><div class=note id=trn></div></form>"
    "<div class=row><button onclick=tclear()>Forget the sondes, zero the counters</button></div>"
    "<details><summary>Decode a recording (test)</summary><label>IQ file, 4 KB to 6 MB</label><input type=file id=rpf>"
    "<div class=row><div><label>Format</label><select id=rpm><option value=cs16>int16 I/Q</option><option value=cu8>Unsigned 8-bit I/Q (rtl_sdr)</option></select></div>"
    "<div><label>Its centre frequency (MHz)</label><input id=rpl inputmode=decimal></div></div>"
    "<div class=row><div><label>Sample rate (S/s)</label><input id=rpr inputmode=numeric value=250000></div>"
    "<div><label>Passes</label><input id=rpc inputmode=numeric value=1></div>"
    "<div><label>Speed</label><select id=rpp><option value=0>Flat out</option><option value=1>Real time</option></select></div></div>"
    "<div class=row><button onclick=rplay()>Upload and decode</button><button onclick=rstop()>Stop</button></div><div class=note id=rpx></div></details>"
    "</div></section>"
    "<section id=shb hidden><h2>SondeHub upload</h2><div id=shm class=note hidden></div><dl id=shs></dl><div id=shf hidden><form id=sh>"
    "<div class=row><div><label>Upload the sondes decoded here</label><select name=upload><option value=1>On</option><option value=0>Off</option></select></div>"
    "<div><label>Show this station on the SondeHub map</label><select name=listener><option value=1>On</option><option value=0>Off</option></select></div></div>"
    "<div id=sha hidden><label>Amateur balloon payloads (Horus, RTTY), to SondeHub Amateur</label><select name=amateur><option value=1>Upload them too</option><option value=0>Keep them on the node</option></select></div>"
    "<div class=row><div><label>Callsign (required; public)</label><input name=callsign maxlength=31 autocomplete=off autocapitalize=characters spellcheck=false></div>"
    "<div><label>Antenna</label><input name=antenna maxlength=47 autocomplete=off></div></div>"
    "<div id=shg hidden><label>Station position and time from</label><select name=gps><option value=0>The position typed in below</option><option value=1>The board's GPS (switches it on)</option></select></div>"
    "<div class=row><div><label>Latitude (&deg;, north positive)</label><input name=lat autocomplete=off></div>"
    "<div><label>Longitude (&deg;, east positive)</label><input name=lon autocomplete=off></div>"
    "<div><label>Height (m)</label><input name=alt autocomplete=off></div></div>"
    "<small>A position, typed in or from GPS, is sent with every upload and is public on SondeHub. Leave latitude and longitude empty to send none.</small>"
    "<details><summary>More</summary><label>Radio, as SondeHub shows it</label><input name=radio maxlength=47 autocomplete=off>"
    "<label>Contact e-mail for SondeHub's admins (optional)</label><input name=email maxlength=63 autocomplete=off autocapitalize=off spellcheck=false></details>"
    "<button>Apply</button><div class=note id=shn></div></form>"
    "<div class=row><button onclick=\"post('/api/sondehub','test=1').then(()=>setTimeout(utick,1500))\">Test the connection (sends nothing)</button><button onclick=\"location.href='/api/sondehub/last'\">Last upload as JSON</button><button id=shl hidden onclick=\"location.href='/api/sondehub/last?api=amateur'\">Last amateur upload as JSON</button><button id=shc hidden onclick=\"post('/api/sondehub','clock_ms='+Date.now()).then(utick)\">Set the clock from this browser (test build)</button></div>"
    "</div></section>"
    "<section id=rcb hidden><h2>Record for SondeHub's check</h2>"
    "<small>Keeps the telemetry entries this node would upload, one file per sonde in flash, built by the uploader exactly as for an upload (same checks, same 15 s bundles) but sent nowhere. Works with upload off. Download a sonde's file to send to SondeHub.</small>"
    "<div id=rcm class=note></div><dl id=rcs></dl><form id=rc>"
    "<div class=row><div><label>Record</label><select name=enabled><option value=1>On</option><option value=0>Off</option></select></div>"
    "<div><label>Per sonde, at most (kB)</label><input name=max_kb inputmode=numeric></div>"
    "<div><label>Write to flash every (s)</label><input name=save_s inputmode=numeric></div></div>"
    "<button>Apply</button><div class=note id=rcn></div></form>"
    "<div class=row><button onclick=\"post('/api/sondehub/record','save=1').then(()=>setTimeout(rtick,1500))\">Write to flash now</button>"
    "<button onclick=\"if(confirm('Delete the whole record, every sonde?'))post('/api/sondehub/record','clear=1').then(()=>setTimeout(rtick,1500))\">Delete the record</button></div>"
    "<dl id=rcl></dl></section>"
    "<section><h2>Receiver</h2><form id=rx>"
    "<label>Listen mode</label><select name=listen_mode><option value=0>Follow client centre</option>"
    "<option value=1>Fixed frequency</option><option value=2>Scan client span, lock strongest</option></select>"
    "<div class=row><div><label>Fixed frequency (Hz)</label><input name=fixed_hz inputmode=numeric></div>"
    "<div><label>Follow offset (Hz)</label><input name=follow_offset_hz inputmode=numeric></div></div>"
    "<label>Sonde profile</label><select name=profile id=profiles></select>"
    "<div class=row><div><label>AFC</label><select name=afc><option value=1>On</option><option value=0>Off</option></select></div>"
    "<div><label>Crystal trim (ppm)</label><input name=ppm_trim inputmode=numeric></div></div>"
    "<div class=row><div><label>Synthetic noise (LSB)</label><input name=noise inputmode=numeric></div>"
    "<div><label>Invert FSK</label><select name=invert><option value=0>No</option><option value=1>Yes</option></select></div></div>"
    "<div class=row><div><label>LR2021 gain step (0 = chip AGC, 1-13)</label><input name=lr_gain_step inputmode=numeric></div>"
    "<div><label>IQ scale: 255 = auto, else int16 &gt;&gt; n</label><input name=iq_shift inputmode=numeric></div></div>"
    "<button>Apply</button><div class=note id=rxn></div></form>"
    "<div class=row><button onclick=\"post('/api/afc-reset')\">Reset AFC</button><button onclick=\"post('/api/rescan')\">Rescan</button></div></section>"
    "<section><h2>Wi-Fi (applies now)</h2><h3>The node's own network</h3><form id=wifi>"
    "<div id=apw><label>Access point</label><select name=ap_enabled><option value=1>On</option><option value=0>Off (the node is reached over USB)</option></select></div>"
    "<div class=row><div><label>Name (empty = default)</label><input name=ap_ssid maxlength=32></div>"
    "<div><label id=chl>Channel</label><select name=ap_channel>"
    "<option>1</option><option>2</option><option>3</option><option>4</option><option>5</option><option>6</option><option>7</option>"
    "<option>8</option><option>9</option><option>10</option><option>11</option></select></div></div>"
    "<label>Password (8-63 characters)</label><input name=ap_pass autocomplete=off autocapitalize=off spellcheck=false minlength=8 maxlength=63>"
    "<small id=defpw></small>"
    "<div class=row><button>Apply</button><button type=button onclick=newpw()>New random password</button></div><div class=note id=wifin></div></form>"
    "<div id=upl hidden><h3>Joining another network, for internet</h3><dl id=ups></dl><form id=ul>"
    "<div class=row><div><label>Join a network</label><select name=enabled><option value=1>On</option><option value=0>Off</option></select></div>"
    "<div><label>That network's name</label><input name=ssid maxlength=32 autocomplete=off autocapitalize=off spellcheck=false></div></div>"
    "<label>That network's password</label><input name=pass id=ulp type=password maxlength=63 autocomplete=new-password>"
    "<small id=ulh></small>"
    "<div class=row><button>Apply</button><button type=button onclick=ulopen()>Forget the password (open network)</button></div><div class=note id=uln></div></form></div></section>"
    "<section><h2>Hardware (restart to apply)</h2><form id=hw>"
    "<label>Front end</label><select name=frontend><option value=0>SX127x radio</option>"
    "<option value=1>Test generator (resynthesis path)</option><option value=2>Test generator (native IQ path)</option>"
    "<option value=3>LR2021 raw IQ</option></select>"
    "<div id=usbw><label>USB port (ESP32-S2/S3 boards)</label><select name=usb_mode><option value=0>Network device (192.168.7.1)</option>"
    "<option value=1>Serial console (logs, esptool)</option></select></div>"
    "<button>Save</button><div class=note id=hwn></div></form></section>"
    "<section id=disp hidden><h2>Display</h2><details id=dd><summary>Live mirror of the node's screen</summary><canvas id=cv width=128 height=64></canvas>"
    "<div class=row id=tst hidden><button onclick=press(150)>Tap</button><button onclick=press(1500)>Hold</button><button onclick=\"press(12000)\">Recovery (12 s)</button></div></details>"
    "<label>Screen off after</label><select id=so onchange=\"post('/api/config','screen_off='+this.value)\"><option value=3>30 s</option><option value=6>60 s</option>"
    "<option value=30>5 min</option><option value=0>never</option></select></section>"
    "<section><h2>Maintenance</h2><div class=row><button onclick=\"if(confirm('Restart with the USB port as a serial port for one boot (to flash with esptool)?'))post('/api/usb-serial')\">USB serial for flashing</button>"
    "<button onclick=\"location.href='/api/log'\">Recent log</button></div></section>"
    "<small>rtl_tcp on port 1234 &middot; <a href=/api/status>status JSON</a> &middot; <a href=/api/tracker>tracker JSON</a> &middot; <a href=/api/sondehub>upload JSON</a></small>"
    "</main><script>"
    "const $=s=>document.querySelector(s);let C={},W={},U=null,T=null,B=null,Bu=null,Bs=null,Br=null,Td=-1,To=0,up=0;"
    "function dl(el,rows){el.innerHTML=rows.map(r=>'<dt>'+r[0]+'</dt><dd>'+r[1]+'</dd>').join('')}"
    "function mhz(h){return (h/1e6).toFixed(4)+' MHz'}"
    "function esc(t){return String(t).replace(/[&<>\"]/g,c=>'&#'+c.charCodeAt(0)+';')}"
    "async function post(u,body){let j={};try{const r=await fetch(u,{method:'POST',body:body||''});j=await r.json()}catch(e){j={ok:false,note:'no answer'}}tick();return j}"
    "async function press(ms){await post('/api/ui/press','ms='+ms)}"
    "async function tick(){try{const s=await (await fetch('/api/status')).json();const w=s.wifi||{},b=s.battery;W=w;"
    "dl($('#link'),[['Client',s.client?'<b class=ok>'+esc(s.peer)+'</b> ('+(s.client_link=='usb'?'USB':'Wi-Fi')+')':'<span class=bad>none</span>'],"
    "['Own Wi-Fi',w.up?'<b class=ok>'+esc(s.ssid)+'</b> ch '+w.channel+' &middot; '+w.stations+' joined'+(w.forced?' (on for this boot only)':''):'<span class=bad>off</span>'],"
    "...(U&&U.built&&U.enabled?[['Uplink',U.state=='up'?'<b class=ok>'+esc(U.ssid)+'</b> '+U.rssi+' dBm':'<span class=bad>'+esc(U.state.replace(/-/g,' '))+'</span>']]:[]),"
    "['USB network',s.usb.mode=='off'?(s.usb.serial_once?'serial (1 boot, for flashing)':s.usb.failed?'<b class=bad>start failed</b>':'off'):(s.usb.mounted?(s.usb.suspended?s.usb.mode.toUpperCase()+' suspended (host asleep or unplugged)':'<b class=ok>'+s.usb.mode.toUpperCase()+' up</b>, node '+s.usb.ip):s.usb.mode.toUpperCase()+', no host')],"
    "...(b?[['Battery',(b.mv/1000).toFixed(2)+' V'+(b.charging?' (USB power / charging)':b.pct>=0?' &middot; '+b.pct+'%':'')+(b.calibrated?'':' ?')]]:[]),"
    "['Throughput',s.mbit_s.toFixed(2)+' Mbit/s'],['Rate',(s.rate_hz/1e3)+' kS/s'+(s.rate_too_high?' <b class=bad>too high: this node gives '+(s.max_rate_hz/1e3)+' kS/s, so most of the stream is lost. Set the client to '+(s.max_rate_hz/1e3)+' kHz.</b>':'')],"
    "['Dropped blocks',s.blocks_dropped+' / '+s.blocks_total],['Front end',s.frontend+(s.chip?' ('+s.chip+(s.fe_max_hz?', '+s.fe_min_hz/1e6+'-'+s.fe_max_hz/1e6+' MHz':'')+')':'')+(s.frontend_ok?'':' <b class=bad>(not found)</b>')],"
    "['Board',s.board+(s.pmu?' &middot; '+s.pmu.chip+(s.pmu.usb_power?', USB power':'')+', GPS '+(s.pmu.gps_power?'on':'off')+(s.pmu.charger=='ok'?'':' <b class=bad>charger '+s.pmu.charger+' (see /api/log)</b>'):'')],['CPU (core 1)',(s.cpu_load*100).toFixed(0)+'%'],['Free heap',(s.heap/1024|0)+' KB']]);"
    "dl($('#sig'),[['Centre',mhz(s.center_hz)+(s.freq_out_of_range?' <b class=bad>out of range: the '+s.chip+' tunes '+s.fe_min_hz/1e6+'-'+s.fe_max_hz/1e6+' MHz, so this is noise.</b>':'')],['Listening',mhz(s.listen_hz)+' ('+s.mode+(s.mode=='scan'?', '+s.scan_state:'')+')'],"
    "...(s.native_iq?[]:[['Carrier offset',s.carrier_in_span?(s.carrier_offset_hz/1e3).toFixed(2)+' kHz':'<span class=bad>outside client span</span>']]),"
    "(s.native_iq?['Level',s.rssi_dbm.toFixed(1)+' dBFS (IQ, '+s.iq_in_rate.toFixed(0)+' S/s in, scale '+s.iq_scale.toFixed(3)+(s.iq_clipped?', '+s.iq_clipped+' clipped':'')+')']"
    ":['RSSI',s.rssi_dbm.toFixed(1)+' dBm (floor '+s.floor_dbm.toFixed(1)+')']),['SNR',s.snr_db.toFixed(1)+' dB'],"
    "...(s.frontend=='lr2021'?[['LR2021','step '+s.lr2021.gain_step+', sessions '+s.lr2021.sessions+', FIFO losses '+s.lr2021.losses+', errors '+s.lr2021.errors+', peak FIFO '+s.lr2021.peak_fifo+' B']]:[]),"
    "['AFC',s.afc_hz+' Hz (duty '+(s.duty*100).toFixed(1)+'%)'],['Profile',s.profile],['Edges',s.edges_per_s+'/s'+(s.edge_overflows?' <b class=bad>'+s.edge_overflows+' lost</b>':'')],"
    "['Gain',s.agc?'auto':(s.gain_tenth_db/10)+' dB'],['ppm',s.ppm]]);"
    "const p=s.pending_restart||[];$('#pend').hidden=!p.length;"
    "$('#pendt').textContent='Saved: '+p.map(k=>k=='usb_mode'?'USB port':'front end').join(' and ')+' changed. Restart to apply.';"
    "$('#snrbar').style.width=Math.max(0,Math.min(100,s.snr_db*100/30))+'%'}catch(e){}}"
    "function changed(f){const d=new URLSearchParams();for(const el of f.elements){if(el.name&&el.name in C&&String(C[el.name])!==el.value)d.set(el.name,el.value)}return d}"
    "function clean(){return ['rx','wifi','hw'].every(f=>!changed($('#'+f)).toString())}"
    "async function load(){C=await (await fetch('/api/config')).json();"
    "$('#profiles').innerHTML=C.profiles.map((p,i)=>'<option value='+i+'>'+p+'</option>').join('');"
    "for(const f of ['rx','wifi','hw'])for(const el of $('#'+f).elements){if(el.name&&el.name in C)el.value=C[el.name]}"
    "$('#apw').hidden=!C.caps.usb_otg;$('#usbw').hidden=!C.caps.usb_otg;"
    "for(const o of $('#hw').elements.frontend.options)o.hidden=!C.fe_choices.includes(+o.value);"
    "$('#defpw').textContent=C.ap_pass==C.default_pass?'This is the default password, the same on every node: change it.':'';"
    "$('#disp').hidden=!C.caps.ui;$('#tst').hidden=!C.caps.ui_test_api;$('#so').value=C.screen_off}"
    "async function save(f,d){if(!d.toString()){$('#'+f+'n').textContent='No changes.';return}"
    "const j=await post('/api/config',d);$('#'+f+'n').textContent=j.ok?(j.restart&&j.restart.length?'Saved: restart to apply.':'Saved.'):(j.note||'not saved');load()}"
    "$('#rx').onsubmit=e=>{e.preventDefault();save('rx',changed(e.target))};"
    "$('#hw').onsubmit=e=>{e.preventDefault();save('hw',changed(e.target))};"
    "$('#wifi').onsubmit=e=>{e.preventDefault();const d=changed(e.target);if(!C.caps.usb_otg)d.delete('ap_enabled');"
    "if(C.via=='wifi'&&d.toString()&&!confirm('This browser is on the node\\'s Wi-Fi and will disconnect. Continue?'))return;save('wifi',d)};"
    "async function newpw(){if(!confirm('Make a new random Wi-Fi password? Phones on the node\\'s Wi-Fi drop and need the new one.'))return;"
    "const j=await post('/api/wifi/new-password');$('#wifin').textContent=j.ok?'New password: '+j.ap_pass:(j.note||'failed');load()}"
    "async function mirror(){if($('#dd').open&&!$('#disp').hidden){try{const r=await fetch('/api/screen?fmt=raw'),off=(r.headers.get('X-UI-State')||'').startsWith('off');"
    "$('#cv').style.opacity=off?.3:1;$('#cv').title=off?'screen off: the first press only wakes it':'';const a=new Uint8Array(await r.arrayBuffer());"
    "const g=$('#cv').getContext('2d'),im=g.createImageData(128,64);for(let y=0;y<64;y++)for(let x=0;x<128;x++){const on=a[(y>>3)*128+x]>>(y&7)&1,i=(y*128+x)*4;"
    "if(on){if(y<16){im.data[i]=255;im.data[i+1]=210;im.data[i+2]=40}else{im.data[i]=80;im.data[i+1]=170;im.data[i+2]=255}}im.data[i+3]=255}"
    "g.putImageData(im,0,0)}catch(e){}}setTimeout(mirror,500)}"
    "function fq(h){return (h/1e6).toFixed(6).replace(/0{1,3}$/,'')}"
    "function nv(v,d,u){return v==null?'':v.toFixed(d)+u}"
    "function pc(x){return (x*100).toFixed(0)+'%'}"
    "function tval(t,k){return k=='freqs'?t.freqs.map(fq).join(', '):String(t[k])}"
    "function tch(){const d=new URLSearchParams();if(B)for(const el of $('#tr').elements){if(el.name in B&&B[el.name]!==el.value)d.set(el.name,el.value)}return d}"
    "async function ttick(){let t;try{t=await (await fetch('/api/tracker')).json()}catch(e){return}"
    "$('#trk').hidden=false;const ok=t.built&&t.running;$('#trb').hidden=!ok;"
    "if(!ok){dl($('#trs'),[['State',!t.built?'not in this firmware: it was built without the decoder':t.no_iq?'<b class=bad>no raw IQ from this front end: the tracker needs the LR2021</b>':'<b class=bad>not started: see the log</b>']]);$('#trl').innerHTML='';return}"
    "T=t;const nb={};for(const el of $('#tr').elements){if(el.name&&el.name in t){const v=tval(t,el.name);if(!B||el.value===B[el.name])el.value=v;nb[el.name]=v}}B=nb;"
    "$('#afw').hidden=!t.has_afsk;$('#amw').hidden=!t.has_amateur;const st=t.stats,rp=t.replay,m=t.groups.length>1,live=t.state=='decoding',cps=rp.state=='running'?rp.cycles_per_sample:st.cycles_per_sample,dd=Td<0?0:st.dropped_samples-Td;Td=st.dropped_samples;if(st.shedding||dd>0)To=Date.now();"
    "dl($('#trs'),[['State',rp.state=='running'?'decoding a recording (pass '+Math.min(rp.loop+1,rp.loops)+' of '+rp.loops+')':t.state=='off'?'off'"
    ":t.state=='idle'?'<span class=bad>on, with nothing to decode: it needs a frequency and a decoder</span>':t.state=='sdr-client'?'paused: an SDR client has the radio'"
    ":'<b class=ok>decoding</b>'],"
    "...(t.groups.length?[['Listening',t.groups.map(g=>(m&&g.active?'<b>':'')+g.chains.map(c=>'<span'+(live&&c.locked&&c.since_valid_s<5?' class=ok':'')+'>'+fq(c.hz)+'</span>').join(', ')+' MHz'+(m&&g.active?' (now)</b>':'')).join('<br>')]]:[]),"
    "['Decoder load','<span'+(st.task_cpu>.85?' class=bad':'')+'>'+pc(st.task_cpu)+' of core '+t.core+'</span> (core 0 at '+pc(st.core0_load)+', core 1 at '+pc(st.core1_load)+')'+(cps>0?' &middot; '+cps.toFixed(0)+' cycles/sample':'')],"
    "['Frames',st.frames+' &middot; buffer '+pc(st.ring_fill/st.ring_pairs)+' full, peak '+pc(st.ring_peak/st.ring_pairs)],"
    "['Input lost',(Date.now()-To<10000?'<b class=bad>Overloaded: more to decode than one core carries.</b> ':'')+(st.dropped_samples/(st.rate_hz||250000)).toFixed(1)+' s in '+st.overruns+' overrun'+(st.overruns==1?'':'s')],"
    "...(rp.state=='done'?[['Recording',rp.frames+' frames from '+rp.signal_s.toFixed(1)+' s of signal, '+rp.x_realtime.toFixed(2)+'&times; real time, '+rp.cycles_per_sample.toFixed(0)+' cycles/sample']]"
    ":rp.state=='no-frequency-in-span'?[['Recording','<span class=bad>not decoded: the tracker must be on, with a decoder and a frequency inside the recording</span>']]:[])]);"
    "$('#trl').innerHTML=t.sondes.map(s=>'<div class=sd'+(s.age_s>10?' style=opacity:.5':'')+'><b>'+esc(s.serial||'no serial yet')+'</b>'+(s.confirmed||!s.serial?'':' ?')+' '+esc(s.subtype||s.type)+' &middot; '+fq(s.hz)+' MHz &middot; frame '+s.frame+' ('+s.frames+' decoded) &middot; '"
    "+(s.age_s<100?s.age_s.toFixed(1)+' s':(s.age_s/60).toFixed(0)+' min')+' ago<br><small>'+[s.lat!=null&&s.lon!=null?s.lat.toFixed(5)+', '+s.lon.toFixed(5):'',nv(s.alt_m,0,' m'),s.climb_mps!=null?'climb '+s.climb_mps.toFixed(1)+' m/s':'',"
    "s.speed_mps!=null?s.speed_mps.toFixed(1)+' m/s'+(s.heading_deg!=null?' at '+s.heading_deg.toFixed(0)+'&deg;':''):'',nv(s.temp_c,1,' &deg;C'),nv(s.rh_pct,0,'% RH'),nv(s.press_hpa,1,' hPa'),nv(s.batt_v,1,' V'),s.sats>0?s.sats+' sats':'']"
    ".filter(x=>x).join(' &middot; ')+'</small></div>').join('')||(t.state=='decoding'&&rp.state!='running'?'<small>No sonde heard yet.</small>':'')}"
    "$('#tr').onsubmit=async e=>{e.preventDefault();const d=tch();if(!d.toString()){$('#trn').textContent='No changes.';return}"
    "const j=await post('/api/tracker',d);$('#trn').textContent=j.ok?'Saved.':(j.note||'not saved');if(j.ok)B=null;ttick()};"
    "async function tclear(){if(!confirm('Forget the sondes heard and zero the counters?'))return;await post('/api/tracker','clear=1');Td=-1;To=0;ttick()}"
    "async function rplay(){if(up)return;const f=$('#rpf').files[0],n=$('#rpx'),v=+$('#rpl').value,lo=Math.round(v<1e5?v*1e6:v),rs=$('#rpr').value.trim(),cs=$('#rpc').value.trim(),rate=rs?Math.round(+rs):250000,loops=cs?Math.round(+cs):1;if(!f){n.textContent='Choose a file first.';return}"
    "if(f.size<4096||f.size>6291456){n.textContent='The node takes recordings of 4 KB to 6 MB.';return}if(!(lo>0)){n.textContent='Give the centre frequency of the recording.';return}if(!(rate>=48000)){n.textContent='The sample rate is in samples per second, 48000 or more.';return}if(!(loops>=1&&loops<=1000)){n.textContent='Passes: 1 to 1000.';return}"
    "if(T&&!T.groups.length){n.textContent='Turn the tracker on first, with a decoder and a frequency inside the recording: a recording is decoded with the tracker settings.';return}"
    "n.textContent='Uploading...';up=1;let j;try{j=await (await fetch('/api/tracker/replay?fmt='+$('#rpm').value+'&lo='+lo+'&rate='+rate+'&loops='+loops+'&pace='+$('#rpp').value,{method:'POST',body:f})).json()}"
    "catch(e){j={ok:false,note:'upload failed'}}up=0;n.textContent=j.ok?'Decoding: the result appears above, under Recording.':(j.note||'not started');ttick()}"
    "async function rstop(){await post('/api/tracker/replay?stop=1');ttick()}"
    "function fset(f,o,b){const nb={};for(const el of f.elements){if(el.name&&el.name in o){const v=o[el.name]==null?'':String(o[el.name]);if(!b||el.value===b[el.name])el.value=v;nb[el.name]=v}}return nb}"
    "function fdiff(f,b){const d=new URLSearchParams();if(b)for(const el of f.elements){if(el.name in b&&b[el.name]!==el.value)d.set(el.name,el.value)}return d}"
    "async function utick(){let u,h;try{u=await (await fetch('/api/uplink')).json();h=await (await fetch('/api/sondehub')).json()}catch(e){return}"
    "U=u;$('#upl').hidden=!u.built;if(u.built){const j=u.enabled&&W.up;$('#chl').textContent='Channel'+(j?u.state=='up'?' (now '+u.channel+': it follows the joined network; this one applies when not joined)':' (the joined network\\'s is used while joined)':'');$('#ulh').textContent='For SondeHub uploads and the clock. '+(W.up?'While joined, the node\\'s own network moves to that network\\'s channel: devices on it see one short interruption. ':'The node\\'s own network is off, so Wi-Fi is used for this alone. ')+'This page and the SDR stream are never offered on the joined network.';Bu=fset($('#ul'),{enabled:u.enabled,ssid:u.ssid,pass:''},Bu);$('#ulp').placeholder=u.pass_set?'saved (leave empty to keep it)':'none saved';"
    "const why={2:'the network dropped the node',15:'wrong password?',200:'signal lost',201:'network not found',202:'wrong password?',204:'wrong password?',210:'network not found with that security'}[u.last_reason]||(u.last_reason?'reason '+u.last_reason:'');"
    "dl($('#ups'),[['State',u.state=='up'?'<b class=ok>connected</b> to '+esc(u.ssid)+' &middot; '+u.ip+' &middot; '+u.rssi+' dBm &middot; channel '+u.channel:u.state=='connecting'?'connecting to '+esc(u.ssid)"
    ":u.state=='deferred'?'waiting: an SDR client is streaming over the node\\'s Wi-Fi, and joining would interrupt it'"
    ":u.state=='waiting'?'<span class=bad>not connected</span>'+(why?' ('+why+')':'')+': next try in '+u.retry_in_s+' s':u.state=='no-address'?'joined, waiting for an address'"
    ":u.state=='address-conflict'?'<b class=bad>that network uses the same addresses as the node itself (192.168.4.x or 192.168.7.x): not usable</b>':u.state=='no-network-name'?'on, but no network name is set':'off']])}"
    "$('#shb').hidden=!h.built;if(!h.built)return;$('#shf').hidden=!h.running;if(!h.running){dl($('#shs'),[['State','<b class=bad>not started: see the log</b>']]);return}"
    "Bs=fset($('#sh'),h,Bs);$('#shg').hidden=!h.has_gps;$('#sha').hidden=$('#shl').hidden=!h.has_amateur;$('#shc').hidden=!h.mock;$('#shm').hidden=!h.mock;$('#shm').textContent=h.mock?'TEST BUILD: uploads go to '+h.server+', a stand-in server, never to SondeHub.':'';"
    "const st=h.stats,q=h.queue,g=h.gnss,sk=Object.entries(h.skips).map(([k,v])=>k.replace(/_/g,' ')+' '+v).join(', '),"
    "sent=a=>a.uploaded+' frames in '+a.requests+' requests'+(a.http?' &middot; last '+(a.last_s!=null?a.last_s+' s ago, ':'')+'HTTP '+a.http+', '+a.entries+' frames, '+a.sent_bytes+' bytes':'')+(a.held?' &middot; <span class=bad>waiting before the next try</span>':''),hn=h.horus_names;"
    "dl($('#shs'),[['State',{ready:'<b class=ok>uploading</b>',off:'off','no-callsign':'needs a callsign','no-clock':'<span class=bad>waiting for the time (from a time server over the uplink, or GPS)</span>',"
    "'no-uplink':'<span class=bad>no internet: the uplink is not connected</span>',backoff:'waiting before the next try, after an error','no-release-version':'<b class=bad>this build is not a release: it does everything but upload (docs/SONDEHUB.md)</b>','no-agreed-name':'<b class=bad>this build has no software name agreed with SondeHub: it does everything but upload (docs/SONDEHUB.md)</b>',"
    "'bad-address':'<b class=bad>upload address refused: see the log</b>'}[h.state]||esc(h.state)],['Uploads as',(h.software_name?esc(h.software_name+' '+(h.software_version||'(not a release)')):'no name set')+' to '+esc(h.server)],"
    "['Clock',h.clock=='none'?'not set':new Date(h.clock_ms).toISOString().slice(0,19).replace('T',' ')+' UTC ('+({sntp:'time server',gps:'GPS',test:'set by hand'}[h.clock])+')'],"
    "...(g?[['GPS',!g.enabled?'off':!g.seen?'<span class=bad>on, but no module answers</span>':g.fix?'<b class=ok>fix</b>, '+g.sats+' satellites':'searching ('+g.sentences+' sentences heard)']]:[]),"
    "['Sent',sent(h.apis.sondes)],...(h.amateur||h.apis.amateur.requests?[['Sent, amateur',sent(h.apis.amateur)]]:[]),"
    "...(h.amateur&&h.upload&&T&&T.enabled&&T.horus?[['Horus names',{none:'not fetched yet: Horus v1 and v2 payloads stay on the node until they are (it needs the uplink)',fetching:'fetching...',loaded:T.horus_ids>0?T.horus_ids+' payload numbers have a name':T.horus_ids<0?'<span class=bad>fetched, but the decoder refused the list (see the log): Horus v1 and v2 payloads stay on the node</span>':'fetched',failed:'<span class=bad>not fetched ('+esc(hn.error)+'): Horus v1 and v2 payloads stay on the node; next try within 10 minutes</span>'}[hn.state]]]:[]),"
    "['Waiting',q.pending+' frames'+(st.expired?' &middot; '+st.expired+' grew too old unsent':'')+(st.rejected?' &middot; '+st.rejected+' refused by the server':'')+(q.handoff_dropped?' &middot; '+q.handoff_dropped+' dropped':'')],"
    "['Held back',(st.offered-st.admitted)+' of '+st.offered+' decoded'+(sk?': '+esc(sk):'')],...(h.last.error?[['Last problem','<span class=bad>'+esc(h.last.error)+'</span>']]:[]),"
    "...(h.link_test.state!='none'?[['Connection test',{running:'running...',ok:'<b class=ok>reached the server</b> in '+h.link_test.ms+' ms (certificate checked; nothing sent)',failed:'<b class=bad>failed</b> after '+h.link_test.ms+' ms: '+esc(h.link_test.error)}[h.link_test.state]]]:[]),"
    "...(h.listener?[['Station record',h.station.puts?h.station.ok+' of '+h.station.puts+' sent (HTTP '+h.station.http+')':'not sent yet']]:[])])}"
    "async function rtick(){let r;try{r=await (await fetch('/api/sondehub/record')).json()}catch(e){return}$('#rcb').hidden=!r.built;if(!r.built)return;"
    "if(!r.running){dl($('#rcs'),[['State','<b class=bad>not started: see the log</b>']]);return}Br=fset($('#rc'),{enabled:r.enabled?1:0,max_kb:r.max_kb,save_s:r.save_s},Br);"
    "const st=r.stats,f=r.flash,kb=b=>(b/1024).toFixed(1)+' kB';"
    "$('#rcm').textContent=(r.identity_placeholder?'Entries carry a stand-in software name and version ('+r.software_name+' '+r.software_version+'): this build has none agreed with SondeHub. ':'')+(r.callsign_placeholder?'No valid callsign is set: entries carry '+'N0CALL. ':'');"
    "dl($('#rcs'),[['State',r.enabled?'<b class=ok>recording</b>':'off'],['Entries as',esc(r.software_name+' '+r.software_version)],"
    "['Flash',f.mounted?kb(f.used)+' of '+kb(f.total)+' used'+(st.saves?' &middot; '+st.saves+' writes, last '+st.save_ms_last+' ms ('+kb(st.saved_bytes_last)+'), longest '+st.save_ms_max+' ms':''):'<span class=bad>not available'+(f.error?': '+esc(f.error):'')+'</span>'],"
    "['Recorded',st.entries+' entries in '+st.bundles+' bundles &middot; '+st.admitted+' of '+st.offered+' frames taken'+(st.last_skip?' (last held back: '+esc(st.last_skip.replace(/_/g,' '))+')':'')+(st.write_errors?' &middot; <span class=bad>'+st.write_errors+' write errors</span>':'')]]);"
    "dl($('#rcl'),r.sondes.map(s=>{const u='/api/sondehub/record/data?key='+encodeURIComponent(s.key);return[esc(s.key),esc(s.type)+' &middot; '+s.entries+' entries, '+kb(s.bytes)+(s.unsaved?' ('+s.unsaved+' not yet in flash)':'')+(s.full?' &middot; <b>full</b>':'')+(s.dropped?' &middot; <span class=bad>'+s.dropped+' lost</span>':'')"
    "+(s.first?'<br><small>'+esc(s.first)+' to '+esc(s.last)+'</small>':'')+'<br><a href=\"'+u+'\" target=_blank>view</a> &middot; <a href=\"'+u+'&download=1\">download</a> &middot; <a href=# onclick=\"rdel(\\''+s.key+'\\');return false\">delete</a>']}))}"
    "async function rdel(k){if(!confirm('Delete the record of '+k+'?'))return;await post('/api/sondehub/record','delete='+encodeURIComponent(k));setTimeout(rtick,1500)}"
    "$('#rc').onsubmit=async e=>{e.preventDefault();const d=fdiff(e.target,Br);if(!d.toString()){$('#rcn').textContent='No changes.';return}"
    "const j=await post('/api/sondehub/record',d);$('#rcn').textContent=j.ok?'Saved.':(j.note||'not saved');if(j.ok)Br=null;rtick()};"
    "$('#sh').onsubmit=async e=>{e.preventDefault();const d=fdiff(e.target,Bs);if(!d.toString()){$('#shn').textContent='No changes.';return}"
    "if(d.get('upload')=='1'&&!confirm('Uploads are public: decoded sonde telemetry, your callsign and any station position go to SondeHub. Switch upload on?'))return;"
    "if(d.get('amateur')=='1'&&!confirm('Amateur payloads decoded here will go to SondeHub Amateur (amateur.sondehub.org), public like the rest. For the names of Horus v1 and v2 payloads the node fetches a list from github.com. Upload them too?'))return;"
    "const j=await post('/api/sondehub',d);$('#shn').textContent=j.ok?'Saved.':(j.note||'not saved');if(j.ok)Bs=null;utick()};"
    "async function ulsend(d){if(C.via=='wifi'&&!confirm('The node\\'s Wi-Fi restarts or changes channel, and this browser may drop for a moment. Continue?'))return;"
    "const j=await post('/api/uplink',d);$('#uln').textContent=j.ok?'Saved.':(j.note||'not saved');if(j.ok){$('#ulp').value='';Bu=null}setTimeout(utick,1500)}"
    "$('#ul').onsubmit=e=>{e.preventDefault();const d=fdiff(e.target,Bu);if(!d.toString()){$('#uln').textContent='No changes.';return}ulsend(d)};"
    "function ulopen(){if(!confirm('Forget the saved password? The network is then joined as an open one.'))return;const d=fdiff($('#ul'),Bu);d.delete('pass');d.set('pass_clear','1');ulsend(d)}"
    "let n=0;load();tick();ttick();utick();rtick();mirror();setInterval(()=>{if(up)return;tick();ttick();if(++n%3==0){utick();rtick()}if(n%10==0&&clean())load()},1000)</script></body></html>";

// DNS rebinding and CSRF: answer only requests addressed to the node by one
// of its own names, and refuse cross-site POSTs. Non-browser clients send no
// Origin and are unaffected.
static bool host_allowed(const char *h)
{
    char mdns[48];
    snprintf(mdns, sizeof(mdns), "%s.local", net_hostname());
    return !strcasecmp(h, "192.168.4.1") || !strcasecmp(h, "192.168.7.1") || !strcasecmp(h, mdns);
}

// The address the request came in on, host byte order; 0: not IPv4.
static uint32_t req_local_ip(httpd_req_t *req)
{
    // httpd listens on an IPv6 socket when lwIP has IPv6, so an IPv4 client
    // shows up as an IPv4-mapped address (::ffff:a.b.c.d).
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    uint32_t v4 = 0;
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&ss, &len) == 0) {
        if (ss.ss_family == AF_INET) {
            v4 = ntohl(((struct sockaddr_in *)&ss)->sin_addr.s_addr);
        }
#if LWIP_IPV6
        else if (ss.ss_family == AF_INET6) {
            const uint8_t *b = ((struct sockaddr_in6 *)&ss)->sin6_addr.s6_addr;
            static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
            if (!memcmp(b, mapped, sizeof(mapped))) {
                v4 = (uint32_t)b[12] << 24 | (uint32_t)b[13] << 16 | (uint32_t)b[14] << 8 | b[15];
            }
        }
#endif
    }
    return v4;
}

static bool req_ok(httpd_req_t *req, bool post)
{
    // The page has no login: it answers on the node's own access point and
    // USB network only, never on the uplink (someone else's network).
    if (net_uplink_active() && !net_local_is_own(req_local_ip(req))) {
        return false;
    }
    char v[96];
    esp_err_t e = httpd_req_get_hdr_value_str(req, "Host", v, sizeof(v));
    if (e == ESP_OK) {
        char *colon = strchr(v, ':');
        if (colon) {
            *colon = '\0';
        }
        if (!host_allowed(v)) {
            return false;
        }
    } else if (e != ESP_ERR_NOT_FOUND) {
        return false; // too long to be one of ours
    }
    if (post) {
        e = httpd_req_get_hdr_value_str(req, "Origin", v, sizeof(v));
        if (e == ESP_OK) {
            if (strncmp(v, "http://", 7)) {
                return false; // includes "null"
            }
            char *h = v + 7;
            h[strcspn(h, ":/")] = '\0';
            if (!host_allowed(h)) {
                return false;
            }
        } else if (e != ESP_ERR_NOT_FOUND) {
            return false;
        }
    }
    return true;
}

static esp_err_t forbidden(httpd_req_t *req)
{
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"note\":\"use the node's own address\"}");
}

#define GUARD_GET(req) do { if (!req_ok((req), false)) return forbidden(req); } while (0)
#define GUARD_POST(req) do { if (!req_ok((req), true)) return forbidden(req); } while (0)

// Which link this HTTP request came in on (the USB network device is
// 192.168.7.0/24), so the page can warn before cutting its own Wi-Fi.
static const char *req_link(httpd_req_t *req)
{
    return (req_local_ip(req) & 0xFFFFFF00u) == 0xC0A80700u ? "usb" : "wifi";
}

static esp_err_t h_index(httpd_req_t *req)
{
    GUARD_GET(req);
    httpd_resp_set_type(req, "text/html");
    return send_pieces(req, INDEX_HTML, sizeof(INDEX_HTML) - 1);
}

static void json_str(char *out, size_t cap, const char *in)
{
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 7 < cap; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') {
            out[j++] = '\\';
            out[j++] = (char)c;
        } else if (c < 0x20) {
            j += (size_t)snprintf(out + j, cap - j, "\\u%04x", c);
        } else {
            out[j++] = (char)c;
        }
    }
    out[j] = 0;
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body)
{
    if (status) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static int pending_json(char *out, size_t cap, uint32_t m)
{
    return snprintf(out, cap, "[%s%s%s]", (m & SETTINGS_PENDING_USB_MODE) ? "\"usb_mode\"" : "",
                    ((m & SETTINGS_PENDING_USB_MODE) && (m & SETTINGS_PENDING_FRONTEND)) ? "," : "",
                    (m & SETTINGS_PENDING_FRONTEND) ? "\"frontend\"" : "");
}

static esp_err_t h_status(httpd_req_t *req)
{
    GUARD_GET(req);
    engine_status_t s;
    engine_get_status(&s);
    rtltcp_stats_t r;
    rtltcp_server_stats(&r);
    uint32_t lr_sessions = 0, lr_losses = 0, lr_errors = 0, lr_drops = 0;
    uint16_t lr_peak = 0;
    uint8_t lr_step = 0;
    int lr_err = 0;
    fe_lr2021_stats(&lr_sessions, &lr_losses, &lr_errors, &lr_drops, &lr_peak, &lr_step, &lr_err);
    net_usb_status_t u;
    net_usb_get_status(&u);
    node_settings_t c;
    settings_get(&c);
    char ssid_json[80];
    json_str(ssid_json, sizeof(ssid_json), net_ssid());
    const size_t cap = 4096;
    char *buf = resp_buf(cap);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    int n = snprintf(buf, cap,
        "{\"frontend\":\"%s\",\"frontend_desc\":\"%s\",\"chip\":\"%s\",\"frontend_ok\":%s,\"native_iq\":%s,\"board\":\"%s\","
        "\"fe_min_hz\":%lu,\"fe_max_hz\":%lu,\"freq_out_of_range\":%s,"
        "\"client\":%s,\"peer\":\"%s\",\"mbit_s\":%.3f,\"bytes_sent\":%llu,\"sessions\":%lu,\"commands\":%lu,"
        "\"rate_hz\":%lu,\"max_rate_hz\":%lu,\"rate_too_high\":%s,\"center_hz\":%lu,\"listen_hz\":%lu,\"lo_offset_hz\":%ld,\"carrier_offset_hz\":%ld,\"carrier_in_span\":%s,"
        "\"ppm\":%ld,\"agc\":%s,\"gain_tenth_db\":%d,\"profile\":\"%s\",\"mode\":\"%s\",\"scan_state\":\"%s\","
        "\"rssi_dbm\":%.1f,\"floor_dbm\":%.1f,\"snr_db\":%.1f,\"amplitude\":%u,\"afc_hz\":%ld,\"duty\":%.4f,"
        "\"edges_per_s\":%lu,\"edge_overflows\":%lu,\"samples_out\":%llu,\"blocks_queued\":%lu,"
        "\"blocks_total\":%lu,\"blocks_dropped\":%lu,\"stalls\":%lu,\"cpu_load\":%.3f,"
        "\"iq_clipped\":%lu,\"iq_in_rate\":%.1f,\"iq_scale\":%.4f,\"uptime_s\":%lu,\"reset_reason\":%d,\"heap\":%u,\"heap_min\":%u,\"ssid\":\"%s\",\"stations\":%u,"
        "\"lr2021\":{\"sessions\":%lu,\"losses\":%lu,\"errors\":%lu,\"ring_drops\":%lu,\"peak_fifo\":%u,\"gain_step\":%u,\"last_err\":%d},"
        "\"usb\":{\"mode\":\"%s\",\"mounted\":%s,\"suspended\":%s,\"ip\":\"%s\",\"rx\":%lu,\"tx\":%lu,\"tx_retries\":%lu,\"tx_drops\":%lu,"
        "\"net_running\":%s,\"serial_once\":%s,\"failed\":%s},"
        "\"wifi\":{\"enabled\":%s,\"up\":%s,\"forced\":%s,\"channel\":%u,\"stations\":%u,\"default_pass\":%s},"
        "\"client_link\":%s,",
        s.frontend, s.frontend_desc, s.chip ? s.chip : "", s.frontend_ok ? "true" : "false", s.native_iq ? "true" : "false", s.board,
        (unsigned long)s.fe_min_hz, (unsigned long)s.fe_max_hz, s.freq_out_of_range ? "true" : "false",
        r.connected ? "true" : "false", r.peer, r.mbit_s, (unsigned long long)r.bytes_sent,
        (unsigned long)r.sessions, (unsigned long)r.commands,
        (unsigned long)s.rate_hz, (unsigned long)s.max_rate_hz, s.rate_too_high ? "true" : "false", (unsigned long)s.center_hz, (unsigned long)s.listen_hz,
        (long)s.lo_offset_hz, (long)s.carrier_offset_hz, s.carrier_in_span ? "true" : "false",
        (long)s.ppm, s.agc ? "true" : "false", s.gain_tenth_db, s.profile ? s.profile : "", s.mode ? s.mode : "",
        s.scan_state ? s.scan_state : "",
        s.rssi_dbm, s.floor_dbm, s.snr_db, s.amplitude, (long)s.afc_hz, s.duty,
        (unsigned long)s.edges_per_s, (unsigned long)s.edge_overflows, (unsigned long long)s.samples_out,
        (unsigned long)s.blocks_queued, (unsigned long)s.blocks_total, (unsigned long)s.blocks_dropped,
        (unsigned long)s.stalls, s.cpu_load, (unsigned long)s.iq_clipped, s.iq_in_rate, s.iq_scale,
        (unsigned long)s.uptime_s, (int)esp_reset_reason(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT), ssid_json,
        net_station_count(), (unsigned long)lr_sessions, (unsigned long)lr_losses,
        (unsigned long)lr_errors, (unsigned long)lr_drops, lr_peak, lr_step, lr_err,
        u.mode, u.mounted ? "true" : "false", u.suspended ? "true" : "false", u.ip, (unsigned long)u.rx_frames, (unsigned long)u.tx_frames,
        (unsigned long)u.tx_retries, (unsigned long)u.tx_drops,
        u.enabled ? "true" : "false", u.serial_once ? "true" : "false", u.failed ? "true" : "false",
        c.ap_enabled ? "true" : "false", net_ap_up() ? "true" : "false", net_ap_forced() ? "true" : "false",
        net_ap_channel(), net_station_count(), strcmp(c.ap_pass, CONFIG_FOXNODE_AP_PASSWORD) ? "false" : "true",
        !r.connected ? "null" : r.link == RTLTCP_LINK_USB ? "\"usb\"" : "\"wifi\"");
    int mv;
    if (n > 0 && (size_t)n < cap) {
        if (battery_last(&mv)) {
            const int pct = ui_batt_pct(mv);
            const bool charging = battery_charging() || pct > 100; // the PMU's state, sampled with the voltage
            n += snprintf(buf + n, cap - n, "\"battery\":{\"mv\":%d,\"pct\":%d,\"charging\":%s,\"calibrated\":%s},", mv,
                          pct > 100 ? 100 : pct, charging ? "true" : "false", battery_calibrated() ? "true" : "false");
        } else {
            n += snprintf(buf + n, cap - n, "\"battery\":null,");
        }
    }
    if (n > 0 && (size_t)n < cap && pmu_kind() != PMU_NONE) {
        n += snprintf(buf + n, cap - n, "\"pmu\":{\"chip\":\"%s\",\"usb_power\":%s,\"gps_power\":%s,\"charger\":\"%s\"},",
                      pmu_name(), pmu_usb_power() ? "true" : "false", pmu_gps_on() ? "true" : "false", pmu_charger_name());
    }
    if (n > 0 && (size_t)n < cap) {
        n += snprintf(buf + n, cap - n, "\"pending_restart\":");
        n += pending_json(buf + n, cap - n, settings_pending_restart());
        n += snprintf(buf + n, cap - n, ",\"ui\":");
        n += (int)ui_api_status_json(buf + n, cap - n);
        n += snprintf(buf + n, cap - n, "}");
    }
    if (n <= 0 || (size_t)n >= cap) {
        free(buf);
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = send_pieces(req, buf, (size_t)n);
    free(buf);
    return err;
}

// Front ends this board can run, in menu order (as the device UI offers them).
#if BOARD_HAS_LR20XX
static const uint8_t FE_CHOICES[] = {FRONTEND_LR2021, FRONTEND_TESTGEN_IQ, FRONTEND_TESTGEN_EDGES};
#define FE_CHOICES_JSON "[3,2,1]"
#else
static const uint8_t FE_CHOICES[] = {FRONTEND_SX127X, FRONTEND_TESTGEN_EDGES, FRONTEND_TESTGEN_IQ};
#define FE_CHOICES_JSON "[0,1,2]"
#endif

static esp_err_t h_config_get(httpd_req_t *req)
{
    GUARD_GET(req);
    node_settings_t c, boot;
    settings_get(&c);
    settings_boot(&boot);
    size_t np;
    const fe_profile_t *p = engine_profiles(&np);
    char ssid[80], pass[140], defp[80];
    json_str(ssid, sizeof(ssid), c.ap_ssid);
    // In clear: anyone on the Wi-Fi already has it, a USB host has physical
    // access, and the node's own screen shows it.
    json_str(pass, sizeof(pass), c.ap_pass);
    json_str(defp, sizeof(defp), CONFIG_FOXNODE_AP_PASSWORD);
    net_usb_status_t u;
    net_usb_get_status(&u);
    char pend[40];
    pending_json(pend, sizeof(pend), settings_pending_restart());
    char buf[1400];
    int n = snprintf(buf, sizeof(buf),
                     "{\"frontend\":%u,\"listen_mode\":%u,\"profile\":%u,\"afc\":%u,\"invert\":%u,"
                     "\"noise\":%u,\"iq_shift\":%u,\"lr_gain_step\":%u,\"usb_mode\":%u,\"ap_channel\":%u,\"fixed_hz\":%lu,"
                     "\"follow_offset_hz\":%ld,\"ppm_trim\":%ld,\"ap_ssid\":\"%s\",\"ap_enabled\":%u,\"screen_off\":%u,"
                     "\"ap_pass\":\"%s\",\"default_pass\":\"%s\","
                     "\"caps\":{\"usb_otg\":%s,\"ui\":%s,\"battery\":%s,\"ui_test_api\":%s},"
                     "\"boot\":{\"frontend\":%u,\"usb_mode\":%u},\"pending_restart\":%s,\"via\":\"%s\","
                     "\"fe_choices\":%s,\"profiles\":[",
                     c.frontend, c.listen_mode, c.profile, c.afc, c.invert, c.noise, c.iq_shift,
                     c.lr_gain_step, c.usb_mode, c.ap_channel, (unsigned long)c.fixed_hz, (long)c.follow_offset_hz,
                     (long)c.ppm_trim, ssid, c.ap_enabled, c.screen_off, pass, defp,
                     u.compiled ? "true" : "false", ui_present() ? "true" : "false",
                     battery_last(&(int){0}) ? "true" : "false", (UI_TEST_API && ui_present()) ? "true" : "false",
                     boot.frontend, boot.usb_mode, pend, req_link(req), FE_CHOICES_JSON);
    for (size_t i = 0; i < np && n < (int)sizeof(buf) - 60; ++i) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s\"%s (RxBw %.1f kHz)\"", i ? "," : "", p[i].name,
                      p[i].rxbw_hz / 1000.0);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, n);
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// false: a malformed %-escape or an encoded NUL (the value is refused, not
// silently shortened).
static bool url_decode(char *s)
{
    char *o = s;
    for (; *s; ++s) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%') {
            const int hi = hexval(s[1]), lo = hi < 0 ? -1 : hexval(s[2]);
            if (lo < 0 || (hi == 0 && lo == 0)) {
                *o = 0;
                return false;
            }
            *o++ = (char)(hi * 16 + lo);
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
    return true;
}

static bool printable(const char *v)
{
    for (; *v; ++v) {
        if ((unsigned char)*v < 0x20 || (unsigned char)*v > 0x7e) {
            return false;
        }
    }
    return true;
}

static int read_body(httpd_req_t *req, char *body, size_t cap)
{
    int len = req->content_len < (int)cap - 1 ? req->content_len : (int)cap - 1;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, body + got, len - got);
        if (r <= 0) {
            return -1;
        }
        got += r;
    }
    body[got] = 0;
    return got;
}

// Parsed POST /api/config body: applied to a fresh copy inside settings_update().
typedef struct {
    char body[512];
    bool bad;
    size_t n_profiles;
} config_patch_t;

static void apply_patch(node_settings_t *c, void *ctx)
{
    config_patch_t *p = ctx;
    char work[sizeof(p->body)];
    memcpy(work, p->body, sizeof(work));
    char *save = NULL;
    for (char *kv = strtok_r(work, "&", &save); kv; kv = strtok_r(NULL, "&", &save)) {
        char *eq = strchr(kv, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = kv, *v = eq + 1;
        if (!url_decode(v)) {
            p->bad = true;
            continue;
        }
        long iv = strtol(v, NULL, 10);
        bool ok = true;
        if (!strcmp(k, "listen_mode")) { ok = iv >= 0 && iv <= 2; if (ok) c->listen_mode = (uint8_t)iv; }
        else if (!strcmp(k, "fixed_hz")) { ok = iv > 100000000L; if (ok) c->fixed_hz = (uint32_t)strtoul(v, NULL, 10); }
        else if (!strcmp(k, "follow_offset_hz")) c->follow_offset_hz = (int32_t)iv;
        else if (!strcmp(k, "profile")) { ok = iv >= 0 && (size_t)iv < p->n_profiles; if (ok) c->profile = (uint8_t)iv; }
        else if (!strcmp(k, "afc")) c->afc = iv ? 1 : 0;
        else if (!strcmp(k, "invert")) c->invert = iv ? 1 : 0;
        else if (!strcmp(k, "noise")) { ok = iv >= 0 && iv <= 40; if (ok) c->noise = (uint8_t)iv; }
        else if (!strcmp(k, "iq_shift")) {
            ok = (iv >= 0 && iv <= 12) || iv == 255 || !strcmp(v, "auto");
            if (ok) c->iq_shift = (uint8_t)(!strcmp(v, "auto") ? 255 : iv);
        }
        else if (!strcmp(k, "ppm_trim")) { ok = iv >= -200 && iv <= 200; if (ok) c->ppm_trim = (int32_t)iv; }
        else if (!strcmp(k, "frontend")) {
            ok = false;
            for (size_t i = 0; i < sizeof(FE_CHOICES); ++i) {
                ok = ok || iv == FE_CHOICES[i];
            }
            if (ok) c->frontend = (uint8_t)iv;
        }
        else if (!strcmp(k, "lr_gain_step")) { ok = iv >= 0 && iv <= 13; if (ok) c->lr_gain_step = (uint8_t)iv; }
        else if (!strcmp(k, "usb_mode")) { ok = iv == USB_MODE_NETWORK || iv == USB_MODE_SERIAL; if (ok) c->usb_mode = (uint8_t)iv; }
        else if (!strcmp(k, "ap_channel")) { ok = iv >= 1 && iv <= 11; if (ok) c->ap_channel = (uint8_t)iv; } // the IDF's default country refuses 12-13
        else if (!strcmp(k, "ap_enabled")) { ok = iv == 0 || iv == 1; if (ok) c->ap_enabled = (uint8_t)iv; }
        else if (!strcmp(k, "screen_off")) { ok = iv >= 0 && iv <= 255; if (ok) c->screen_off = (uint8_t)iv; }
        else if (!strcmp(k, "ap_ssid")) { ok = strlen(v) <= 32 && printable(v); if (ok) snprintf(c->ap_ssid, sizeof(c->ap_ssid), "%s", v); }
        else if (!strcmp(k, "ap_pass")) {
            const size_t l = strlen(v);
            ok = (l == 0 || (l >= 8 && l <= 63)) && printable(v);
            if (ok) snprintf(c->ap_pass, sizeof(c->ap_pass), "%s", v);
        }
        if (!ok) {
            p->bad = true;
        }
    }
    if (p->bad) {
        c->ap_channel = 0; // makes settings_validate() refuse the whole request
    }
}

typedef struct {
    node_settings_t before; // AP fields to restore if the radio refuses the change
    bool kick;
} ap_job_t;

static void ed_restore_ap(node_settings_t *s, void *c)
{
    const node_settings_t *b = c;
    s->ap_enabled = b->ap_enabled;
    s->ap_channel = b->ap_channel;
    memcpy(s->ap_ssid, b->ap_ssid, sizeof(s->ap_ssid));
    memcpy(s->ap_pass, b->ap_pass, sizeof(s->ap_pass));
}

static void run_ap_job(const ap_job_t *j)
{
    if (j->kick) {
        rtltcp_server_kick(RTLTCP_LINK_WIFI);
    }
    const esp_err_t e = net_ap_apply();
    if (e != ESP_OK) {
        // As on the device (docs/UI.md §9.1): RAM, NVS and the radio agree.
        ESP_LOGW(TAG, "AP change from the web failed (%s): previous Wi-Fi settings restored", esp_err_to_name(e));
        settings_update(ed_restore_ap, (void *)&j->before, NULL, NULL);
        net_ap_apply();
    }
}

// Live AP changes from the web run 500 ms after the reply, so a browser on
// the node's Wi-Fi gets its answer before the AP restarts.
static void ap_apply_task(void *arg)
{
    ap_job_t *j = arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    run_ap_job(j);
    free(j);
    vTaskDelete(NULL);
}

static void schedule_ap_apply(const node_settings_t *b, const node_settings_t *a)
{
    const bool ap_changed = b->ap_enabled != a->ap_enabled || b->ap_channel != a->ap_channel ||
                            strcmp(b->ap_ssid, a->ap_ssid) || strcmp(b->ap_pass, a->ap_pass);
    if (!ap_changed) {
        return;
    }
    ap_job_t *j = malloc(sizeof(*j));
    if (!j) {
        ap_job_t now = {.before = *b, .kick = !(a->ap_enabled && !b->ap_enabled)};
        run_ap_job(&now); // no memory for a task: apply now, before the reply
        return;
    }
    j->before = *b;
    // The AP stops or restarts unless it is only being switched on.
    j->kick = !(a->ap_enabled && !b->ap_enabled);
    if (xTaskCreatePinnedToCore(ap_apply_task, "apapply", 4096, j, 5, NULL, 0) != pdPASS) {
        run_ap_job(j);
        free(j);
    }
}

// One line per web change, naming every field that changed (docs/UI.md
// §15.9); the password itself is never logged.
static void log_changes(const node_settings_t *b, const node_settings_t *a)
{
    char line[200];
    int n = 0;
#define CH(f)                                                                                            \
    if (b->f != a->f && n < (int)sizeof(line) - 32)                                                     \
        n += snprintf(line + n, sizeof(line) - n, " " #f "=%ld->%ld", (long)b->f, (long)a->f);
    CH(frontend) CH(listen_mode) CH(profile) CH(afc) CH(invert) CH(noise) CH(iq_shift) CH(ap_channel)
    CH(lr_gain_step) CH(usb_mode) CH(ap_enabled) CH(screen_off) CH(fixed_hz) CH(follow_offset_hz) CH(ppm_trim)
#undef CH
    if (strcmp(b->ap_ssid, a->ap_ssid) && n < (int)sizeof(line) - 16) {
        n += snprintf(line + n, sizeof(line) - n, " ap_ssid");
    }
    if (strcmp(b->ap_pass, a->ap_pass) && n < (int)sizeof(line) - 16) {
        n += snprintf(line + n, sizeof(line) - n, " ap_pass=<new>");
    }
    if (n > 0) {
        ESP_LOGI(TAG, "apply%s (web)", line);
    }
}

static esp_err_t h_config_post(httpd_req_t *req)
{
    GUARD_POST(req);
    static config_patch_t patch; // httpd runs one handler at a time
    memset(&patch, 0, sizeof(patch));
    if (read_body(req, patch.body, sizeof(patch.body)) < 0) {
        return httpd_resp_send_500(req);
    }
    engine_profiles(&patch.n_profiles);
    node_settings_t b, a;
    esp_err_t err = settings_update(apply_patch, &patch, &b, &a);
    if (err == ESP_ERR_INVALID_ARG) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"value out of range\"}");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json(req, "409 Conflict", "{\"ok\":false,\"note\":\"no network link would remain\"}");
    }
    if (err != ESP_OK) {
        return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"note\":\"not saved\"}");
    }
    engine_settings_changed();
    schedule_ap_apply(&b, &a);
    char reply[200];
    const bool live_ap = b.ap_enabled != a.ap_enabled || b.ap_channel != a.ap_channel ||
                         strcmp(b.ap_ssid, a.ap_ssid) || strcmp(b.ap_pass, a.ap_pass);
    char restart[40]; // what still waits for a restart, compared with this boot
    pending_json(restart, sizeof(restart), settings_pending_restart());
    snprintf(reply, sizeof(reply), "{\"ok\":true,\"live\":[%s%s],\"restart\":%s}", live_ap ? "\"wifi\"" : "",
             b.screen_off != a.screen_off ? (live_ap ? ",\"screen_off\"" : "\"screen_off\"") : "", restart);
    log_changes(&b, &a);
    return send_json(req, NULL, reply);
}

static void ed_pass(node_settings_t *s, void *c)
{
    snprintf(s->ap_pass, sizeof(s->ap_pass), "%s", (const char *)c);
}

static esp_err_t h_new_password(httpd_req_t *req)
{
    GUARD_POST(req);
    char pw[13];
    if (net_new_password(pw) != ESP_OK) {
        return send_json(req, "409 Conflict", "{\"ok\":false,\"note\":\"the Wi-Fi AP is off\"}");
    }
    node_settings_t b, a;
    if (settings_update(ed_pass, pw, &b, &a) != ESP_OK) {
        return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"note\":\"not saved\"}");
    }
    ESP_LOGI(TAG, "apply ap_pass=<new, 12 chars> (web)");
    schedule_ap_apply(&b, &a);
    char reply[80];
    snprintf(reply, sizeof(reply), "{\"ok\":true,\"ap_pass\":\"%s\"}", pw);
    return send_json(req, NULL, reply);
}

static esp_err_t h_afc_reset(httpd_req_t *req)
{
    GUARD_POST(req);
    engine_afc_reset();
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_rescan(httpd_req_t *req)
{
    GUARD_POST(req);
    engine_rescan();
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// GET /api/mem: the heaps and what each start-up step left; with ?tasks=1
// every task's stack as well (that list briefly stops both cores: see
// memstat.h).
static esp_err_t h_mem(httpd_req_t *req)
{
    GUARD_GET(req);
    char q[24], v[4];
    const bool tasks = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
                       httpd_query_key_value(q, "tasks", v, sizeof(v)) == ESP_OK && v[0] == '1';
    char *buf = resp_buf(6144);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    const size_t n = memstat_json(buf, 6144, tasks);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = send_pieces(req, buf, n);
    free(buf);
    return err;
}

static esp_err_t h_log(httpd_req_t *req)
{
    GUARD_GET(req);
    char *buf = resp_buf(8192);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    size_t n = logbuf_copy(buf, 8192);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = send_pieces(req, buf, n);
    free(buf);
    return err;
}

// ------------------------------------------------------------ tracker API

// GET /api/tracker: configuration, decoder load and the sondes heard.
static esp_err_t h_tracker_get(httpd_req_t *req)
{
    GUARD_GET(req);
    char *buf = resp_buf(8192);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    size_t n = tracker_json(buf, 8192);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = send_pieces(req, buf, n);
    heap_caps_free(buf);
    return err;
}

// POST /api/tracker: form fields named after the tracker settings
// (tracker.h), all applied together and saved; clear=1 forgets the sondes
// heard and zeroes the counters.
static esp_err_t h_tracker_post(httpd_req_t *req)
{
    GUARD_POST(req);
    static char body[512]; // httpd runs one handler at a time
    if (req->content_len >= sizeof(body)) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"request too long\"}");
    }
    if (read_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_500(req);
    }
    if (!tracker_built()) {
        return send_json(req, "501 Not Implemented",
                         "{\"ok\":false,\"note\":\"this firmware was built without the decoder\"}");
    }
    static const char *const keys[] = {"enabled", "rs41",   "others",   "afsk",  "horus",   "rtty", "core",
                                       "demod_96k", "dc_notch", "repeat", "dwell_ms", "bw_hz", "span_hz", "freqs"};
    tracker_config_t cfg;
    tracker_get_config(&cfg);
    char v[160];
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        const esp_err_t found = httpd_query_key_value(body, keys[i], v, sizeof(v));
        if (found == ESP_ERR_NOT_FOUND) {
            continue;
        }
        // A value too long for `v`, or with a broken %-escape, is a bad value,
        // not an absent key.
        if (found != ESP_OK || !url_decode(v) || tracker_edit(&cfg, keys[i], v) != ESP_OK) {
            char reply[96];
            snprintf(reply, sizeof(reply), "{\"ok\":false,\"note\":\"bad value for %s\"}", keys[i]);
            return send_json(req, "400 Bad Request", reply);
        }
    }
    esp_err_t err = tracker_commit(&cfg);
    if (err == ESP_ERR_INVALID_ARG) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"value out of range\"}");
    }
    if (err != ESP_OK) {
        return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"note\":\"applied, not saved\"}");
    }
    if (httpd_query_key_value(body, "clear", v, sizeof(v)) == ESP_OK && v[0] == '1') {
        tracker_clear();
    }
    ESP_LOGI(TAG, "tracker %s, %u frequenc%s (web)", cfg.enabled ? "on" : "off", cfg.n_freqs,
             cfg.n_freqs == 1 ? "y" : "ies");
    return send_json(req, NULL, "{\"ok\":true}");
}

// POST /api/tracker/replay?fmt=cu8|cs16&lo=<Hz>[&rate=250000][&loops=1][&pace=1]
// with a recording as the body: decode it on the node instead of the radio.
// POST /api/tracker/replay?stop=1 ends one.
static esp_err_t h_tracker_replay(httpd_req_t *req)
{
    GUARD_POST(req);
    char q[160] = "", v[24];
    httpd_req_get_url_query_str(req, q, sizeof(q));
    if (httpd_query_key_value(q, "stop", v, sizeof(v)) == ESP_OK) {
        tracker_replay_stop();
        return send_json(req, NULL, "{\"ok\":true}");
    }
    int fmt = TRACKER_REPLAY_CU8;
    uint32_t lo = 0, rate = 250000, loops = 1;
    bool pace = false;
    if (httpd_query_key_value(q, "fmt", v, sizeof(v)) == ESP_OK && !strcmp(v, "cs16")) {
        fmt = TRACKER_REPLAY_CS16;
    }
    if (httpd_query_key_value(q, "lo", v, sizeof(v)) == ESP_OK) {
        lo = (uint32_t)strtoul(v, NULL, 10);
    }
    if (httpd_query_key_value(q, "rate", v, sizeof(v)) == ESP_OK) {
        rate = (uint32_t)strtoul(v, NULL, 10);
    }
    if (httpd_query_key_value(q, "loops", v, sizeof(v)) == ESP_OK) {
        loops = (uint32_t)strtoul(v, NULL, 10);
    }
    if (httpd_query_key_value(q, "pace", v, sizeof(v)) == ESP_OK) {
        pace = v[0] == '1';
    }
    const size_t len = req->content_len;
    const char *bad = !tracker_built() ? "this firmware was built without the decoder"
                      : lo == 0 ? "lo=<Hz>, the recording's centre frequency, is required"
                      : len < 4096 || len > 7u * 1024 * 1024 ? "the recording must be 4 KB to 7 MB"
                      : loops == 0 || loops > 1000 ? "loops must be 1 to 1000"
                      : rate < 48000 ? "rate must be 48000 S/s or more"
                      : NULL;
    if (bad) {
        char reply[112];
        snprintf(reply, sizeof(reply), "{\"ok\":false,\"note\":\"%s\"}", bad);
        return send_json(req, "400 Bad Request", reply);
    }
    tracker_replay_stop(); // also frees the previous recording: two do not fit
    uint8_t *data = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (data && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < tracker_replay_reserve()) {
        // The decoders it would run through still need their own memory.
        heap_caps_free(data);
        return send_json(req, "507 Insufficient Storage",
                         "{\"ok\":false,\"note\":\"too large to decode with these settings: a shorter recording, or fewer frequencies or decoders\"}");
    }
    if (!data) {
        return send_json(req, "507 Insufficient Storage", "{\"ok\":false,\"note\":\"no PSRAM for the recording\"}");
    }
    size_t got = 0;
    int idle = 0; // receive timeouts in a row (5 s each)
    while (got < len) {
        int r = httpd_req_recv(req, (char *)data + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++idle < 6) {
            continue;
        }
        if (r <= 0) {
            // Error, or a sender silent for 30 s: this is the server's only
            // task, so it must not wait on a peer that has gone.
            heap_caps_free(data);
            return ESP_FAIL;
        }
        idle = 0;
        got += (size_t)r;
    }
    esp_err_t err = tracker_replay(data, len & ~(size_t)3, fmt, rate, lo, loops, pace);
    if (err != ESP_OK) {
        return send_json(req, "409 Conflict",
                         err == ESP_ERR_INVALID_STATE ? "{\"ok\":false,\"note\":\"the tracker is not running\"}"
                         : err == ESP_ERR_TIMEOUT     ? "{\"ok\":false,\"note\":\"the replay before this one did not stop\"}"
                                                      : "{\"ok\":false,\"note\":\"replay not started\"}");
    }
    ESP_LOGI(TAG, "tracker replay: %u bytes, LO %lu Hz, %lu loop(s)%s", (unsigned)len, (unsigned long)lo,
             (unsigned long)loops, pace ? ", real time" : "");
    return send_json(req, NULL, "{\"ok\":true}");
}

// ------------------------------------------------- uplink and SondeHub API

// GET /api/uplink: the Wi-Fi client's settings (never its password) and state.
static esp_err_t h_uplink_get(httpd_req_t *req)
{
    GUARD_GET(req);
    net_uplink_status_t u;
    net_uplink_status(&u);
    char ssid[140], buf[480];
    json_str(ssid, sizeof(ssid), u.ssid);
    snprintf(buf, sizeof(buf),
             "{\"built\":%s,\"enabled\":%d,\"ssid\":\"%s\",\"pass_set\":%s,\"state\":\"%s\",\"ip\":\"%s\","
             "\"rssi\":%d,\"channel\":%u,\"fails\":%u,\"last_reason\":%u,\"retry_in_s\":%lu,\"clock_set\":%s}",
             u.built ? "true" : "false", u.enabled, ssid, u.pass_set ? "true" : "false", u.state, u.ip, u.rssi,
             u.channel, u.fails, u.last_reason, (unsigned long)u.retry_in_s, u.clock_set ? "true" : "false");
    return send_json(req, NULL, buf);
}

// Joining or leaving a network restarts Wi-Fi: after the reply, like a
// change to the access point.
static void uplink_apply_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    if (arg) {
        rtltcp_server_kick(RTLTCP_LINK_WIFI); // the access point restarts with the mode
    }
    net_ap_apply();
    vTaskDelete(NULL);
}

// POST /api/uplink: enabled, ssid, pass (left out or empty: the saved one
// stays), pass_clear=1 (an open network). The body, the value buffer and the
// settings copy hold the password: the caller wipes all three on every path.
static esp_err_t uplink_post(httpd_req_t *req, char *body, size_t body_cap, char *v, size_t vcap,
                             net_uplink_config_t *c)
{
    if (req->content_len >= body_cap) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"request too long\"}");
    }
    if (read_body(req, body, body_cap) < 0) {
        return httpd_resp_send_500(req);
    }
    if (!net_uplink_built()) {
        return send_json(req, "501 Not Implemented", "{\"ok\":false,\"note\":\"this board has no uplink\"}");
    }
    net_uplink_get(c);
    const uint8_t was = c->enabled;
    esp_err_t f = httpd_query_key_value(body, "enabled", v, vcap);
    if (f != ESP_ERR_NOT_FOUND) {
        if (f != ESP_OK || (v[0] != '0' && v[0] != '1') || v[1]) {
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"bad value for enabled\"}");
        }
        c->enabled = (uint8_t)(v[0] - '0');
    }
    f = httpd_query_key_value(body, "ssid", v, vcap);
    if (f != ESP_ERR_NOT_FOUND) {
        if (f != ESP_OK || !url_decode(v) || strlen(v) >= sizeof(c->ssid)) {
            return send_json(req, "400 Bad Request",
                             "{\"ok\":false,\"note\":\"bad network name (at most 32 bytes)\"}");
        }
        memset(c->ssid, 0, sizeof(c->ssid));
        strcpy(c->ssid, v);
    }
    f = httpd_query_key_value(body, "pass", v, vcap);
    if (f != ESP_ERR_NOT_FOUND) {
        if (f != ESP_OK || !url_decode(v) || strlen(v) >= sizeof(c->pass)) {
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"bad password\"}");
        }
        if (v[0]) {
            memset(c->pass, 0, sizeof(c->pass));
            strcpy(c->pass, v);
        }
    }
    if (httpd_query_key_value(body, "pass_clear", v, vcap) == ESP_OK && v[0] == '1') {
        memset(c->pass, 0, sizeof(c->pass));
    }
    const esp_err_t err = net_uplink_set(c);
    if (err == ESP_ERR_INVALID_ARG) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"note\":\"needs a network name, and a password of 8 to 63 characters or none\"}");
    }
    if (err != ESP_OK) {
        return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"note\":\"not saved\"}");
    }
    if (xTaskCreatePinnedToCore(uplink_apply_task, "ulapply", 4096, (void *)(uintptr_t)(was != c->enabled), 5, NULL,
                                0) != pdPASS) {
        net_ap_apply();
    }
    return send_json(req, NULL, "{\"ok\":true}");
}

static esp_err_t h_uplink_post(httpd_req_t *req)
{
    GUARD_POST(req);
    static char body[640]; // httpd runs one handler at a time
    char v[200];
    net_uplink_config_t c;
    const esp_err_t err = uplink_post(req, body, sizeof(body), v, sizeof(v), &c);
    memset(body, 0, sizeof(body));
    memset(v, 0, sizeof(v));
    memset(&c, 0, sizeof(c));
    return err;
}

// GET /api/sondehub: upload settings, where to and as what, queue and counters.
static esp_err_t h_sondehub_get(httpd_req_t *req)
{
    GUARD_GET(req);
    char *buf = resp_buf(6144);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    const size_t n = sondehub_json(buf, 6144);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = send_pieces(req, buf, n);
    heap_caps_free(buf);
    return err;
}

// GET /api/sondehub/last[?api=amateur]: the JSON of the last upload of
// radiosondes, or of amateur payloads, as the server got it before gzip (to
// compare with another uploader's, or to hand to SondeHub when they check a
// new uploader's output).
static esp_err_t h_sondehub_last(httpd_req_t *req)
{
    GUARD_GET(req);
    char q[64], v[16];
    int api = SONDEHUB_API_SONDES;
    if (httpd_req_get_url_query_len(req) > 0) {
        // No `api` is the radiosondes; anything else must name one of the two.
        esp_err_t e = httpd_req_get_url_query_str(req, q, sizeof(q));
        if (e == ESP_OK) {
            e = httpd_query_key_value(q, "api", v, sizeof(v));
        }
        if (e == ESP_OK && !strcmp(v, "amateur")) {
            api = SONDEHUB_API_AMATEUR;
        } else if (e != ESP_ERR_NOT_FOUND && !(e == ESP_OK && !strcmp(v, "sondes"))) {
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"api is sondes or amateur\"}");
        }
    }
    const size_t len = sondehub_last_batch(api, NULL, 0);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (len == 0) {
        return httpd_resp_sendstr(req, "[]");
    }
    char *buf = heap_caps_malloc_prefer(len + 1, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    size_t n = sondehub_last_batch(api, buf, len + 1);
    if (n > len) {
        n = len; // a longer bundle went out in between: what fitted
    }
    const esp_err_t err = send_pieces(req, buf, n);
    heap_caps_free(buf);
    return err;
}

// POST /api/sondehub: fields named after the settings (sondehub.h), applied
// together and saved. In a build for a stand-in server only, clock_ms sets
// the node's clock.
static esp_err_t h_sondehub_post(httpd_req_t *req)
{
    GUARD_POST(req);
    static char body[1024]; // httpd runs one handler at a time
    if (req->content_len >= sizeof(body)) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"request too long\"}");
    }
    if (read_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_500(req);
    }
    if (!sondehub_built()) {
        return send_json(req, "501 Not Implemented",
                         "{\"ok\":false,\"note\":\"this firmware was built without the uploader\"}");
    }
    if (!sondehub_running()) {
        return send_json(req, "503 Service Unavailable",
                         "{\"ok\":false,\"note\":\"the uploader is not running on this node\"}");
    }
    char v[200];
    if (httpd_query_key_value(body, "clock_ms", v, sizeof(v)) == ESP_OK) {
        if (sondehub_test_clock(strtoll(v, NULL, 10)) != ESP_OK) {
            return send_json(req, "400 Bad Request",
                             "{\"ok\":false,\"note\":\"the clock can be set only in a build for a stand-in server\"}");
        }
    }
    if (httpd_query_key_value(body, "test", v, sizeof(v)) == ESP_OK && v[0] == '1') {
        sondehub_link_test(); // connects and disconnects; sends nothing
    }
    static const char *const keys[] = {"upload", "listener", "gps", "amateur", "callsign", "radio",
                                       "antenna", "email",    "lat", "lon",     "alt"};
    sondehub_config_t cfg;
    sondehub_get_config(&cfg);
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        const esp_err_t found = httpd_query_key_value(body, keys[i], v, sizeof(v));
        if (found == ESP_ERR_NOT_FOUND) {
            continue;
        }
        if (found != ESP_OK || !url_decode(v) || sondehub_edit(&cfg, keys[i], v) != ESP_OK) {
            char reply[96];
            snprintf(reply, sizeof(reply), "{\"ok\":false,\"note\":\"bad value for %s\"}", keys[i]);
            return send_json(req, "400 Bad Request", reply);
        }
    }
    const esp_err_t err = sondehub_commit(&cfg);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json(req, "409 Conflict", "{\"ok\":false,\"note\":\"set a callsign before switching upload on\"}");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"note\":\"value out of range (a position needs both latitude and longitude)\"}");
    }
    if (err != ESP_OK) {
        return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"note\":\"not saved\"}");
    }
    return send_json(req, NULL, "{\"ok\":true}");
}

// GET /api/sondehub/record: the record of what would be uploaded
// (sondehub_record.h): settings, flash, counters, one line per sonde.
static esp_err_t h_record_get(httpd_req_t *req)
{
    GUARD_GET(req);
    char *buf = resp_buf(8192);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    const size_t n = sondehub_record_json(buf, 8192);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = send_pieces(req, buf, n);
    heap_caps_free(buf);
    return err;
}

// POST /api/sondehub/record: enabled, max_kb, save_s (settings, saved);
// save=1, clear=1, delete=<key> (actions). Applied in that order.
static esp_err_t h_record_post(httpd_req_t *req)
{
    GUARD_POST(req);
    static char body[256]; // httpd runs one handler at a time
    if (req->content_len >= sizeof(body)) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"request too long\"}");
    }
    if (read_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_500(req);
    }
    static const char *const keys[] = {"enabled", "max_kb", "save_s", "save", "clear", "delete"};
    char v[64];
    bool any = false;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        const esp_err_t found = httpd_query_key_value(body, keys[i], v, sizeof(v));
        if (found == ESP_ERR_NOT_FOUND) {
            continue;
        }
        any = true;
        const esp_err_t err = found == ESP_OK && url_decode(v) ? sondehub_record_set(keys[i], v) : ESP_ERR_INVALID_ARG;
        if (err == ESP_ERR_NOT_SUPPORTED) {
            return send_json(req, "501 Not Implemented",
                             "{\"ok\":false,\"note\":\"this firmware was built without the uploader\"}");
        }
        if (err == ESP_ERR_NOT_FOUND) {
            return send_json(req, "404 Not Found", "{\"ok\":false,\"note\":\"no such sonde in the record\"}");
        }
        if (err != ESP_OK) {
            char reply[96];
            snprintf(reply, sizeof(reply), "{\"ok\":false,\"note\":\"bad value for %s\"}", keys[i]);
            return send_json(req, err == ESP_ERR_INVALID_ARG ? "400 Bad Request" : "500 Internal Server Error", reply);
        }
    }
    if (!any) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"nothing to do\"}");
    }
    return send_json(req, NULL, "{\"ok\":true}");
}

// GET /api/sondehub/record/data?key=<sonde>: that sonde's record, a JSON
// array of telemetry entries as they would have been uploaded (the body of a
// PUT /sondes/telemetry, or /amateur/telemetry for an amateur payload).
static esp_err_t h_record_data(httpd_req_t *req)
{
    GUARD_GET(req);
    char q[96], key[40] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "key", key, sizeof(key)) != ESP_OK || !url_decode(key) || !key[0]) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"needs key=<sonde>\"}");
    }
    char *buf = NULL;
    size_t len = 0;
    const esp_err_t err = sondehub_record_export(key, &buf, &len);
    if (err == ESP_ERR_NOT_FOUND) {
        return send_json(req, "404 Not Found", "{\"ok\":false,\"note\":\"no such sonde in the record\"}");
    }
    if (err != ESP_OK) {
        heap_caps_free(buf);
        char reply[96];
        snprintf(reply, sizeof(reply), "{\"ok\":false,\"note\":\"not read: %s\"}", esp_err_to_name(err));
        return send_json(req, err == ESP_ERR_NOT_SUPPORTED ? "501 Not Implemented" : "503 Service Unavailable",
                         reply);
    }
    char disp[96];
    // The key is letters, digits, '-' and '_' only (sondehub_record.cpp).
    snprintf(disp, sizeof(disp), "attachment; filename=\"sondehub-%.40s.json\"", key);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (httpd_query_key_value(q, "download", key, sizeof(key)) == ESP_OK && key[0] == '1') {
        httpd_resp_set_hdr(req, "Content-Disposition", disp);
    }
    const esp_err_t e = send_pieces(req, buf, len);
    heap_caps_free(buf);
    return e;
}

// POST /api/sondehub/vectors, in builds for a stand-in server only: one of
// SondeFox's golden vector files (uncompressed) as the body, checked against
// this build of the uploader on the node itself.
static esp_err_t h_sondehub_vectors(httpd_req_t *req)
{
    GUARD_POST(req);
    const size_t len = req->content_len;
    if (len < 16 || len > 3u * 1024 * 1024) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"a vector file of up to 3 MB\"}");
    }
    char *data = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) {
        return send_json(req, "507 Insufficient Storage", "{\"ok\":false,\"note\":\"no PSRAM for the file\"}");
    }
    size_t got = 0;
    int idle = 0; // receive timeouts in a row (5 s each)
    while (got < len) {
        const int r = httpd_req_recv(req, data + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++idle < 6) {
            continue;
        }
        if (r <= 0) {
            heap_caps_free(data);
            return ESP_FAIL;
        }
        idle = 0;
        got += (size_t)r;
    }
    data[len] = 0;
    char report[768];
    const esp_err_t err = sondehub_selftest(data, len, report, sizeof(report));
    heap_caps_free(data);
    if (err != ESP_OK) {
        return send_json(req, err == ESP_ERR_NO_MEM ? "507 Insufficient Storage" : "501 Not Implemented",
                         err == ESP_ERR_NO_MEM ? "{\"ok\":false,\"note\":\"no memory\"}"
                                               : "{\"ok\":false,\"note\":\"only in a build for a stand-in server\"}");
    }
    return send_json(req, NULL, report);
}

// ------------------------------------------------------------ display API

static esp_err_t no_display(httpd_req_t *req)
{
    return send_json(req, "404 Not Found", "{\"ok\":false,\"note\":\"no display\"}");
}

static esp_err_t h_ui(httpd_req_t *req)
{
    GUARD_GET(req);
    if (!ui_present()) {
        return no_display(req);
    }
    const size_t cap = 3072;
    char *buf = resp_buf(cap);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    size_t n = ui_api_json(buf, cap);
    esp_err_t e = n ? send_json(req, NULL, buf) : httpd_resp_send_500(req);
    free(buf);
    return e;
}

static esp_err_t h_screen(httpd_req_t *req)
{
    GUARD_GET(req);
    if (!ui_present()) {
        return no_display(req);
    }
    char q[32] = {0}, fmt[8] = "pbm";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "fmt", fmt, sizeof(fmt));
    }
    const ui_screen_fmt_t f = !strcmp(fmt, "raw") ? UI_SCREEN_RAW : !strcmp(fmt, "txt") ? UI_SCREEN_TXT : UI_SCREEN_PBM;
    const size_t cap = 64 * 129;
    uint8_t *buf = resp_buf(cap);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    uint32_t frame = 0;
    char state[32];
    size_t n = ui_api_screen(f, buf, cap, &frame, state, sizeof(state));
    char fr[12];
    snprintf(fr, sizeof(fr), "%lu", (unsigned long)frame);
    httpd_resp_set_type(req, f == UI_SCREEN_PBM ? "image/x-portable-bitmap" : f == UI_SCREEN_TXT ? "text/plain" : "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-UI-State", state);
    httpd_resp_set_hdr(req, "X-Frame", fr);
    esp_err_t e = send_pieces(req, (const char *)buf, (size_t)n);
    free(buf);
    return e;
}

static esp_err_t h_ui_press(httpd_req_t *req)
{
    GUARD_POST(req);
    if (!ui_present()) {
        return no_display(req);
    }
#if UI_TEST_API
    char body[64];
    if (read_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_500(req);
    }
    char v[16];
    if (httpd_query_key_value(body, "ms", v, sizeof(v)) == ESP_OK) {
        const long ms = strtol(v, NULL, 10);
        if (ms < 10 || ms > 25000) {
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"ms: 10-25000\"}");
        }
        if (ui_api_press_ms((uint32_t)ms) != ESP_OK) {
            return send_json(req, "409 Conflict", "{\"ok\":false,\"note\":\"a press is still playing\"}");
        }
        char reply[48];
        snprintf(reply, sizeof(reply), "{\"ok\":true,\"ends_in_ms\":%ld}", ms);
        return send_json(req, NULL, reply);
    }
    if (httpd_query_key_value(body, "ev", v, sizeof(v)) == ESP_OK) {
        const esp_err_t e = ui_api_event(v);
        if (e == ESP_ERR_INVALID_ARG) {
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"ev: short, too_short, long, cancel, vlong, home\"}");
        }
        if (e != ESP_OK) {
            return send_json(req, "503 Service Unavailable", "{\"ok\":false,\"note\":\"the UI did not take the event in time\"}");
        }
        return h_ui(req); // the state after the event
    }
    return send_json(req, "400 Bad Request", "{\"ok\":false,\"note\":\"ms=N or ev=NAME\"}");
#else
    return send_json(req, "403 Forbidden", "{\"ok\":false,\"note\":\"test API disabled\"}");
#endif
}

// ------------------------------------------------------------ restarts

static void usb_serial_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(300)); // let the HTTP response go out
    net_usb_restart(); // the one-boot flag is already stored
}

static esp_err_t h_usb_serial(httpd_req_t *req)
{
    GUARD_POST(req);
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32S2
    // Store the one-boot flag before answering, so "ok" means it will happen.
    esp_err_t err = net_usb_request_serial_once();
    if (err == ESP_OK && xTaskCreatePinnedToCore(usb_serial_task, "usbser", 4096, NULL, 5, NULL, 0) != pdPASS) {
        net_usb_cancel_serial_once();
        err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "{\"ok\":false,\"note\":\"%s\"}", esp_err_to_name(err));
        return httpd_resp_sendstr(req, msg);
    }
    return httpd_resp_sendstr(req, "{\"ok\":true,\"note\":\"restarting with USB-Serial-JTAG for one boot: flash with esptool now\"}");
#else
    return httpd_resp_sendstr(req, "{\"ok\":false,\"note\":\"not needed: esptool resets this board via its USB-UART bridge\"}");
#endif
}

static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    net_usb_restart();
}

static esp_err_t h_reboot(httpd_req_t *req)
{
    GUARD_POST(req);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    xTaskCreatePinnedToCore(reboot_task, "reboot", 4096, NULL, 5, NULL, 0);
    return ESP_OK;
}

esp_err_t http_ui_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.core_id = 0;
    cfg.max_uri_handlers = 30;
    // Browsers keep idle keep-alive connections open: when all sessions are
    // taken, close the least recently used one instead of refusing the new
    // client (a phone and a laptop polling the page would otherwise lock
    // each other out).
    cfg.lru_purge_enable = true;
    cfg.stack_size = 6144;
    httpd_handle_t h = NULL;
    esp_err_t err = httpd_start(&h, &cfg);
    if (err != ESP_OK) {
        return err;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = h_index},
        {.uri = "/api/status", .method = HTTP_GET, .handler = h_status},
        {.uri = "/api/config", .method = HTTP_GET, .handler = h_config_get},
        {.uri = "/api/config", .method = HTTP_POST, .handler = h_config_post},
        {.uri = "/api/wifi/new-password", .method = HTTP_POST, .handler = h_new_password},
        {.uri = "/api/afc-reset", .method = HTTP_POST, .handler = h_afc_reset},
        {.uri = "/api/rescan", .method = HTTP_POST, .handler = h_rescan},
        {.uri = "/api/reboot", .method = HTTP_POST, .handler = h_reboot},
        {.uri = "/api/usb-serial", .method = HTTP_POST, .handler = h_usb_serial},
        {.uri = "/api/log", .method = HTTP_GET, .handler = h_log},
        {.uri = "/api/mem", .method = HTTP_GET, .handler = h_mem},
        {.uri = "/api/ui", .method = HTTP_GET, .handler = h_ui},
        {.uri = "/api/screen", .method = HTTP_GET, .handler = h_screen},
        {.uri = "/api/ui/press", .method = HTTP_POST, .handler = h_ui_press},
        {.uri = "/api/tracker", .method = HTTP_GET, .handler = h_tracker_get},
        {.uri = "/api/tracker", .method = HTTP_POST, .handler = h_tracker_post},
        {.uri = "/api/tracker/replay", .method = HTTP_POST, .handler = h_tracker_replay},
        {.uri = "/api/uplink", .method = HTTP_GET, .handler = h_uplink_get},
        {.uri = "/api/uplink", .method = HTTP_POST, .handler = h_uplink_post},
        {.uri = "/api/sondehub", .method = HTTP_GET, .handler = h_sondehub_get},
        {.uri = "/api/sondehub", .method = HTTP_POST, .handler = h_sondehub_post},
        {.uri = "/api/sondehub/last", .method = HTTP_GET, .handler = h_sondehub_last},
        {.uri = "/api/sondehub/vectors", .method = HTTP_POST, .handler = h_sondehub_vectors},
        {.uri = "/api/sondehub/record", .method = HTTP_GET, .handler = h_record_get},
        {.uri = "/api/sondehub/record", .method = HTTP_POST, .handler = h_record_post},
        {.uri = "/api/sondehub/record/data", .method = HTTP_GET, .handler = h_record_data},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
        const esp_err_t e = httpd_register_uri_handler(h, &uris[i]);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "%s not registered: %s", uris[i].uri, esp_err_to_name(e));
        }
    }
    ESP_LOGI(TAG, "web UI on port 80");
    return ESP_OK;
}
