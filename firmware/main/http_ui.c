// SPDX-License-Identifier: MIT OR Apache-2.0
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
#include "lwip/sockets.h"
#include "net.h"
#include "net_usb.h"
#include "rtltcp_server.h"
#include "sdkconfig.h"
#include "settings.h"
#include "tracker.h"
#include "ui_task.h"
#include "ui_view.h"

static const char *TAG = "http";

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
    "h2{font-size:13px;text-transform:uppercase;letter-spacing:.06em;color:var(--mut);margin:0 0 8px}"
    "dl{display:grid;grid-template-columns:auto 1fr;gap:4px 12px;margin:0}dt{color:var(--mut)}dd{margin:0;font-variant-numeric:tabular-nums}"
    "label{display:block;margin:8px 0 2px;color:var(--mut);font-size:13px}"
    "input,select,button{font:inherit;width:100%;box-sizing:border-box;padding:8px;border-radius:8px;border:1px solid var(--line);background:var(--bg);color:var(--fg)}"
    "button{background:var(--acc);color:#fff;border:0;margin-top:10px;font-weight:600}"
    ".row{display:flex;gap:8px}.row>*{flex:1}.ok{color:var(--ok)}.bad{color:var(--bad)}"
    ".bar{height:8px;background:var(--line);border-radius:4px;overflow:hidden}.bar i{display:block;height:100%;background:var(--acc)}"
    ".ban{border-color:var(--acc)}.note{color:var(--bad);font-size:13px;min-height:1em;margin-top:6px}"
    "canvas{width:100%;max-width:384px;image-rendering:pixelated;background:#000;border-radius:6px;display:block;margin:4px auto}"
    "small{color:var(--mut)}</style></head><body><main>"
    "<h1>SDR-FOX <span>node</span></h1>"
    "<section id=pend class=ban hidden><b id=pendt></b><button onclick=\"if(confirm('Restart now? Clients drop for a few seconds.'))post('/api/reboot')\">Restart now</button></section>"
    "<section><h2>Link</h2><dl id=link></dl></section>"
    "<section><h2>Signal</h2><div class=bar><i id=snrbar style=width:0></i></div><dl id=sig style=margin-top:8px></dl></section>"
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
    "<section><h2>Wi-Fi (applies now)</h2><form id=wifi>"
    "<div id=apw><label>Access point</label><select name=ap_enabled><option value=1>On</option><option value=0>Off (USB is the only link)</option></select></div>"
    "<div class=row><div><label>Name (empty = default)</label><input name=ap_ssid maxlength=32></div>"
    "<div><label>Channel</label><select name=ap_channel>"
    "<option>1</option><option>2</option><option>3</option><option>4</option><option>5</option><option>6</option><option>7</option>"
    "<option>8</option><option>9</option><option>10</option><option>11</option></select></div></div>"
    "<label>Password (8-63 characters)</label><input name=ap_pass autocomplete=off autocapitalize=off spellcheck=false minlength=8 maxlength=63>"
    "<small id=defpw></small>"
    "<div class=row><button>Apply</button><button type=button onclick=newpw()>New random password</button></div><div class=note id=wifin></div></form></section>"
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
    "<small>rtl_tcp on port 1234 &middot; <a href=/api/status>status JSON</a></small>"
    "</main><script>"
    "const $=s=>document.querySelector(s);let C={};"
    "function dl(el,rows){el.innerHTML=rows.map(r=>'<dt>'+r[0]+'</dt><dd>'+r[1]+'</dd>').join('')}"
    "function mhz(h){return (h/1e6).toFixed(4)+' MHz'}"
    "function esc(t){return String(t).replace(/[&<>\"]/g,c=>'&#'+c.charCodeAt(0)+';')}"
    "async function post(u,body){let j={};try{const r=await fetch(u,{method:'POST',body:body||''});j=await r.json()}catch(e){j={ok:false,note:'no answer'}}tick();return j}"
    "async function press(ms){await post('/api/ui/press','ms='+ms)}"
    "async function tick(){try{const s=await (await fetch('/api/status')).json();const w=s.wifi||{},b=s.battery;"
    "dl($('#link'),[['Client',s.client?'<b class=ok>'+esc(s.peer)+'</b> ('+(s.client_link=='usb'?'USB':'Wi-Fi')+')':'<span class=bad>none</span>'],"
    "['Wi-Fi',w.up?'<b class=ok>'+esc(s.ssid)+'</b> ch '+w.channel+' &middot; '+w.stations+' joined'+(w.forced?' (on for this boot only)':''):'<span class=bad>off</span>'],"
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
    "let n=0;load();tick();mirror();setInterval(()=>{tick();if(++n%10==0&&clean())load()},1000)</script></body></html>";

// DNS rebinding and CSRF: answer only requests addressed to the node by one
// of its own names, and refuse cross-site POSTs. Non-browser clients send no
// Origin and are unaffected.
static bool host_allowed(const char *h)
{
    char mdns[48];
    snprintf(mdns, sizeof(mdns), "%s.local", net_hostname());
    return !strcasecmp(h, "192.168.4.1") || !strcasecmp(h, "192.168.7.1") || !strcasecmp(h, mdns);
}

static bool req_ok(httpd_req_t *req, bool post)
{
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
    return (v4 & 0xFFFFFF00u) == 0xC0A80700u ? "usb" : "wifi";
}

static esp_err_t h_index(httpd_req_t *req)
{
    GUARD_GET(req);
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, sizeof(INDEX_HTML) - 1);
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
    char *buf = malloc(cap);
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
    esp_err_t err = httpd_resp_send(req, buf, n);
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

static esp_err_t h_log(httpd_req_t *req)
{
    GUARD_GET(req);
    char *buf = malloc(8192);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    size_t n = logbuf_copy(buf, 8192);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, buf, (ssize_t)n);
    free(buf);
    return err;
}

// ------------------------------------------------------------ tracker API

// GET /api/tracker: configuration, decoder load and the sondes heard.
static esp_err_t h_tracker_get(httpd_req_t *req)
{
    GUARD_GET(req);
    char *buf = malloc(8192);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    size_t n = tracker_json(buf, 8192);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, buf, (ssize_t)n);
    free(buf);
    return err;
}

// POST /api/tracker: form fields named after the tracker settings
// (tracker.h), all applied together and saved; clear=1 forgets the sondes
// heard and zeroes the counters.
static esp_err_t h_tracker_post(httpd_req_t *req)
{
    GUARD_POST(req);
    static char body[512]; // httpd runs one handler at a time
    if (read_body(req, body, sizeof(body)) < 0) {
        return httpd_resp_send_500(req);
    }
    if (!tracker_built()) {
        return send_json(req, "501 Not Implemented",
                         "{\"ok\":false,\"note\":\"this firmware was built without the decoder\"}");
    }
    static const char *const keys[] = {"enabled", "rs41", "others", "core", "demod_96k", "dc_notch",
                                       "repeat", "dwell_ms", "bw_hz", "span_hz", "freqs"};
    tracker_config_t cfg;
    tracker_get_config(&cfg);
    char v[160];
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        if (httpd_query_key_value(body, keys[i], v, sizeof(v)) != ESP_OK) {
            continue;
        }
        url_decode(v);
        if (tracker_edit(&cfg, keys[i], v) != ESP_OK) {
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
    if (!tracker_built() || lo == 0 || len < 4096 || len > 7u * 1024 * 1024 || loops == 0 || loops > 1000) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"note\":\"needs the decoder, lo=<Hz> and a body of 4 KB to 7 MB\"}");
    }
    tracker_replay_stop(); // also frees the previous recording: two do not fit
    uint8_t *data = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
        return send_json(req, "409 Conflict", "{\"ok\":false,\"note\":\"replay not started\"}");
    }
    ESP_LOGI(TAG, "tracker replay: %u bytes, LO %lu Hz, %lu loop(s)%s", (unsigned)len, (unsigned long)lo,
             (unsigned long)loops, pace ? ", real time" : "");
    return send_json(req, NULL, "{\"ok\":true}");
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
    char *buf = malloc(cap);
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
    uint8_t *buf = malloc(cap);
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
    esp_err_t e = httpd_resp_send(req, (const char *)buf, (ssize_t)n);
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
    cfg.max_uri_handlers = 20;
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
        {.uri = "/api/ui", .method = HTTP_GET, .handler = h_ui},
        {.uri = "/api/screen", .method = HTTP_GET, .handler = h_screen},
        {.uri = "/api/ui/press", .method = HTTP_POST, .handler = h_ui_press},
        {.uri = "/api/tracker", .method = HTTP_GET, .handler = h_tracker_get},
        {.uri = "/api/tracker", .method = HTTP_POST, .handler = h_tracker_post},
        {.uri = "/api/tracker/replay", .method = HTTP_POST, .handler = h_tracker_replay},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
        httpd_register_uri_handler(h, &uris[i]);
    }
    ESP_LOGI(TAG, "web UI on port 80");
    return ESP_OK;
}
