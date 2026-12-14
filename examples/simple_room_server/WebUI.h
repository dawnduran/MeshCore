#pragma once
// custom.4b: web interface of the room server (HTTP only, LAN).
// Included by main.cpp after EthernetCLI.h and EthernetWeb.h. Login = admin password,
// shared failure counter / lock with the telnet CLI.

#if defined(ETHERNET_ENABLED) && defined(ETHERNET_WEB) && defined(ETHERNET_CLI_LOGIN)

#define WEB_IDLE_MS   (10UL * 60UL * 1000UL)

static WebSessions web_sessions;

static const char WEB_CSP[] =
  "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; "
  "img-src data:; form-action 'self'; frame-ancestors 'none'; base-uri 'none'";

static void web_head(EthernetClient& c, int code, const char* status, const char* ctype, const char* extra = NULL) {
  web_printf(c, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
           "X-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\nContent-Security-Policy: %s\r\nConnection: close\r\n",
           code, status, ctype, WEB_CSP);
  if (extra) web_print(c, extra);
  web_print(c, "\r\n");
}

static void web_redirect(EthernetClient& c, const char* extra = NULL) {
  web_print(c, "HTTP/1.1 303 See Other\r\nLocation: /\r\nCache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n");
  if (extra) web_print(c, extra);
  web_print(c, "\r\n");
}

static const char WEB_STYLE[] =
  "<style>body{font-family:system-ui,sans-serif;margin:0;background:#f4f5f7;color:#1d2330}"
  "header{background:#24415f;color:#fff;padding:12px 16px;display:flex;justify-content:space-between;align-items:center}"
  "main{max-width:880px;margin:16px auto;padding:0 12px}section{background:#fff;border-radius:8px;padding:12px 16px;margin-bottom:14px;box-shadow:0 1px 2px #0002}"
  "h1{font-size:18px;margin:0}h2{font-size:15px;margin:0 0 8px}table{border-collapse:collapse;width:100%}"
  "td{padding:4px 6px;border-bottom:1px solid #eee;vertical-align:top}td:first-child{color:#5a6372;width:42%}"
  "button,a.b{background:#24415f;color:#fff;border:0;border-radius:6px;padding:7px 12px;text-decoration:none;cursor:pointer;display:inline-block;margin:2px}"
  "input,select{padding:7px;border:1px solid #bbb;border-radius:6px;width:100%;box-sizing:border-box}.err{color:#b00020}.ok{color:#1b6e2a}.muted{color:#5a6372;font-size:13px}"
  "nav{max-width:880px;margin:10px auto 0;padding:0 12px}.tab{background:#dde3ea;color:#24415f}.tab.on{background:#24415f;color:#fff}"
  ".sm{padding:4px 8px;font-size:13px}.fi{width:auto;min-width:180px;margin-right:4px}.gh{font-weight:600;color:#24415f;padding-top:14px}"
  ".rl{display:inline-block;margin:0 10px 6px 0;font-size:13px}.rl .fi{min-width:0;width:90px}.rl select{width:auto}"
  ".post{border-bottom:1px solid #eee;padding:6px 0}.ph{font-size:14px}pre{background:#111;color:#ddd;padding:8px;border-radius:6px;max-height:360px;overflow:auto;white-space:pre-wrap}"
  "form.row{display:flex;gap:6px;margin-top:8px}form.row input{flex:1}#msg{max-width:880px;margin:8px auto;padding:0 12px;min-height:1em}"
  "</style>";

static void web_login_page(EthernetClient& c, const char* msg) {
  web_head(c, 200, "OK", "text/html; charset=utf-8");
  char name[100];
  webEscape(name, sizeof(name), the_mesh.getNodeName(), 'h');
  web_print(c, "<!doctype html><html lang=de><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
          "<link rel=icon href='data:,'><title>Anmelden</title>");
  web_print(c, WEB_STYLE);
  web_printf(c, "</head><body><header><h1>%s</h1></header><main><section style='max-width:360px;margin:40px auto'>"
           "<h2>Admin-Anmeldung</h2><form method=post action=/login>"
           "<p><input type=password name=pw maxlength=15 autofocus autocomplete=current-password placeholder=Admin-Passwort></p>"
           "<p><button type=submit>Anmelden</button></p></form>", name);
  if (msg && msg[0]) {
    char m[160];
    webEscape(m, sizeof(m), msg, 'h');
    web_printf(c, "<p class=err>%s</p>", m);
  }
  web_print(c, "<p class=muted>Verbindung ohne Verschl&uuml;sselung (HTTP). Nur im Heimnetz verwenden.</p></section></main></body></html>");
}

static const char WEB_APP_JS[] = "<script>" R"JS((function(){
var csrf=document.querySelector('meta[name=csrf]').content;
function $(id){return document.getElementById(id)}
function el(t,x,cls){var e=document.createElement(t);if(x!=null)e.textContent=x;if(cls)e.className=cls;return e}
function row(tb,k,v){var r=el('tr');r.appendChild(el('td',k));r.appendChild(el('td',v));tb.appendChild(r)}
function dur(s){var d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return (d?d+' d ':'')+h+' h '+m+' min'}
function ts(t){return t?new Date(t*1000).toLocaleString('de-DE'):'-'}
function msg(t,err){var m=$('msg');m.textContent=t;m.className=err?'err':'ok';if(t)setTimeout(function(){if(m.textContent==t)m.textContent=''},8000)}
function get(u){return fetch(u,{credentials:'same-origin',headers:{'X-Poll':'1'}}).then(function(r){
 if(r.status==401){location.href='/';throw new Error('Sitzung abgelaufen')}
 if(!r.ok)throw new Error('HTTP '+r.status);return r.text()}).then(function(t){try{return JSON.parse(t)}catch(e){throw new Error('ungültige Daten ('+t.length+' Zeichen)')}})}
// run a CLI command; handles "WARN ... Confirm in 60s: <cmd> <code>" with a confirmation dialog
function post(u,b,n){return fetch(u,{method:'POST',credentials:'same-origin',headers:{'X-CSRF':csrf,'Content-Type':'application/x-www-form-urlencoded'},body:b})
 .catch(function(e){if((n||0)>=2)throw e;return new Promise(function(r){setTimeout(r,500)}).then(function(){return post(u,b,(n||0)+1)})})}
function cli(cmd,quiet){return post('/api/cli','cmd='+encodeURIComponent(cmd)).then(function(r){if(r.status==401){location.href='/';throw new Error('Sitzung abgelaufen')}return r.text()}).then(function(t){
 var last=t.trim().split('\n').pop(),m=last.match(/WARN: (.*)\. Confirm in 60s: (.*)$/);
 if(m){if(confirm('Achtung: '+m[1]+'\n\nWirklich ausführen?'))return cli(m[2],quiet);msg('Abgebrochen, nichts geändert.');return t}
 if(!quiet)msg(last.replace(/^\s*-> /,''),/ERR/.test(last));return t})}
// ---- tabs ----
var tabs=['Status','Posts','Mitglieder','Einstellungen','Konsole'],cur='Status',st=null,tm=null;
function show(name){cur=name;tabs.forEach(function(n){$('t_'+n).style.display=n==name?'':'none';$('b_'+n).className=n==name?'tab on':'tab'});
 if(name=='Posts')loadPosts();if(name=='Mitglieder')loadMembers();if(name=='Einstellungen')renderSettings()}
var nav=$('nav');tabs.forEach(function(n){var b=el('button',n,'tab');b.id='b_'+n;b.onclick=function(){show(n)};nav.appendChild(b)});
// ---- status ----
function renderStatus(j){var t=$('st');t.textContent='';var tb=el('tbody');
 row(tb,'Name',j.name);row(tb,'Firmware',j.ver+' ('+j.build+')');row(tb,'Laufzeit',dur(j.uptime));row(tb,'Uhr (Gerät)',ts(j.clock));
 row(tb,'Akku',(j.batt_mv/1000).toFixed(2)+' V'+(j.batt_pct>=0?' (ca. '+j.batt_pct+' %)':''));
 row(tb,'Funk',(j.freq_khz/1000).toFixed(3)+' MHz, BW '+(j.bw_hz/1000)+' kHz, SF'+j.sf+', CR'+j.cr+', '+j.tx+' dBm');
 row(tb,'Empfang','Rauschen '+j.noise+' dBm, letztes RSSI '+j.rssi+' dBm, SNR '+(j.snr_x4/4).toFixed(2)+' dB');
 row(tb,'Pakete','empfangen '+j.recv+', gesendet '+j.sent+', Sendezeit '+j.airtime+' s, Warteschlange '+j.queue);
 row(tb,'Posts',j.posts+' / '+j.posts_max+' gespeichert, '+j.posted+' neu seit Start, '+j.pushes+' zugestellt');
 if(j.store!==undefined)row(tb,'Speicher',j.store+', '+j.fs_used+' / '+j.fs_total+' B, letzte Schreibdauer '+j.wms+' ms');
 if(j.members!==undefined)row(tb,'Mitglieder',j.members+' bekannt, '+j.clients+' verbunden');
 if(j.repeat!==undefined)row(tb,'Repeater',(j.repeat?'an':'aus')+', weitergeleitet '+j.fwd+', verworfen: Hops '+j.drop_hops+', Region '+j.drop_region+', Schleife '+j.drop_loop+', Nachbarn '+j.neighbours);
 if(j.rpt_name!==undefined)row(tb,'Repeater-Identität',j.rpt_name+', ID '+j.rpt_key.slice(0,2).toUpperCase()+' / '+j.rpt_key.slice(0,4).toUpperCase()+' / '+j.rpt_key.slice(0,6).toUpperCase()+(j.repeat?'':' (Adverts aus, Weiterleitung aus)'));
 if(j.sync){var y=j.sync;row(tb,'Synchronisierung','Speicher '+y.store_max+', Historie Erstanmeldung '+y.hist_first+', Wiederanmeldung '+y.hist_relogin+', Pfad '+(y.hist_path=='flood'?'Flood erlaubt':'nur direkt'));
  row(tb,'Historie','gesendet '+y.hist_sent+' (davon Wiederholungen '+y.hist_retries+'), bestätigt '+y.hist_acked+', nicht zugestellt (Limit) '+y.hist_skipped+', abgebrochen '+y.hist_giveup+', Pfadermittlungen '+y.discover+', Budget frei '+(y.hist_budget_ms/1000).toFixed(0)+' s');
  row(tb,'Live-Posts','gesendet '+y.live_sent+' (davon Wiederholungen '+y.live_retries+'), späte ACKs '+y.late_acks)}
 if(j.traffic){var T=j.traffic;function tr(t){return 'direkt '+t.direct+', Flood '+t.flood+', fehlgeschlagen '+t.fail+', Sendezeit ca. '+(t.air_ms/1000).toFixed(1)+' s'}
  var r={direct:T.room.direct+T.hist.direct,flood:T.room.flood+T.hist.flood,fail:T.room.fail+T.hist.fail,air_ms:T.room.air_ms+T.hist.air_ms};
  row(tb,'Funk Roomserver',tr(r));row(tb,'… davon Historie',tr(T.hist));row(tb,'Funk Repeater-Identität',tr(T.rpt));row(tb,'Funk weitergeleitet',tr(T.fwd))}
 if(j.batt_warn!==undefined)row(tb,'Akkuwarnung',(j.batt_warn?'an':'aus')+', gesendet: '+(['keine','50 %','30 %'][j.batt_warned]||'?'));
 row(tb,'Uhrkorrektur','Admin-Login +'+j.clock_admin_fwd+' s, NTP '+j.clock_ntp_delta+' s');
 if(j.eth){row(tb,'Ethernet',j.eth.mode+' '+j.eth.ip+', Gateway '+j.eth.gw+', MAC '+j.eth.mac);row(tb,'NTP',j.eth.ntp)}
 t.appendChild(tb);$('upd').textContent='Stand: '+new Date().toLocaleTimeString('de-DE')}
function later(ms){if(tm)clearTimeout(tm);tm=setTimeout(loadStatus,ms)}
function loadStatus(){get('/api/status').then(function(x){st=x.room;st.eth=x.eth;renderStatus(st);later(15000)})
 .catch(function(e){$('upd').textContent='Fehler beim Laden: '+e.message+' – neuer Versuch in 5 s';later(5000)})}
// ---- posts ----
function loadPosts(){var box=$('pl');box.textContent='Lade…';get('/api/posts').then(function(a){box.textContent='';
 if(!a.length){box.textContent='Keine Posts gespeichert.';return}
 a.slice().reverse().forEach(function(p){var d=el('div',null,'post');var h=el('div',null,'ph');
  h.appendChild(el('b',p.alias||p.device_name||p.author.slice(0,8)));h.appendChild(el('span',' '+ts(p.ts)+' · '+p.author.slice(0,8),'muted'));
  d.appendChild(h);d.appendChild(el('div',p.text));box.appendChild(d)})}).catch(function(e){box.textContent='Fehler: '+e.message})}
$('pf').onsubmit=function(e){e.preventDefault();var t=$('ptext').value.trim();if(!t)return;
 cli('room.post '+t).then(function(r){if(!/ERR/.test(r)){$('ptext').value='';setTimeout(loadPosts,500)}})};
// ---- members ----
var roles={guest:'Gast',ro:'nur lesen',rw:'lesen/schreiben',admin:'Admin'};
function act(label,f){var b=el('button',label,'sm');b.onclick=f;return b}
function loadMembers(){var tb=$('ml');tb.textContent='';get('/api/members').then(function(a){
 if(!a.length){var r=el('tr');r.appendChild(el('td','Keine Mitglieder.'));tb.appendChild(r);return}
 a.forEach(function(m){if(m.self)return;var r=el('tr'),k=m.key;
  var n=el('td');n.appendChild(el('b',m.alias||'-'));n.appendChild(el('div',(m.device||'')+' · '+k.slice(0,8),'muted'));r.appendChild(n);
  var f=[roles[m.role]||m.role];if(m.blocked)f.push('gesperrt');if(m.own_pw)f.push('eigenes Passwort');if(m.no_shared)f.push('Raum-Passwort verboten');
  r.appendChild(el('td',f.join(', ')));r.appendChild(el('td',m.posts+' Posts, zuletzt '+ts(m.last)));
  var c=el('td');
  c.appendChild(act('Alias',function(){var v=prompt('Neuer Alias für '+(m.alias||k.slice(0,8))+' (leer = Alias löschen):',m.alias);if(v===null)return;cli('member.alias '+k+' '+v.trim()).then(loadMembers)}));
  c.appendChild(act('Rolle',function(){var v=prompt('Rolle: 0 = Gast, 1 = nur lesen, 2 = lesen/schreiben, 3 = Admin',({guest:0,ro:1,rw:2,admin:3})[m.role]);if(v===null)return;cli('member.role '+k+' '+v.trim()).then(loadMembers)}));
  c.appendChild(act(m.blocked?'Entsperren':'Sperren',function(){cli('member.'+(m.blocked?'unblock ':'block ')+k).then(loadMembers)}));
  if(m.own_pw)c.appendChild(act('Passwort zurücksetzen',function(){if(confirm('Eigenes Passwort von '+(m.alias||k.slice(0,8))+' löschen? Danach gilt wieder das Raum-Passwort.'))cli('member.passwd '+k).then(loadMembers)}));
  c.appendChild(act('Entfernen',function(){cli('member.remove '+k).then(loadMembers)}));
  r.appendChild(c);tb.appendChild(r)})}).catch(function(e){var r=el('tr');r.appendChild(el('td','Fehler: '+e.message));tb.appendChild(r)})}
$('mf').onsubmit=function(e){e.preventDefault();var k=$('mkey').value.trim(),ro=$('mrole').value;if(!k)return;cli('member.add '+k+' '+ro).then(function(){$('mkey').value='';loadMembers()})};
// ---- settings ----
var SET=[
 ['Roomserver',[['name','Name','text'],['owner.info','Besitzer-Info','text'],['guest.password','Raum-Passwort','secret'],
  ['ro.password','Nur-Lesen-Passwort','secret'],['allow.read.only','Lesen ohne Passwort','sel',['on','off']],
  ['lat','Breitengrad','text'],['lon','Längengrad','text'],['advert.loc','Position im Advert','sel',['none','share','prefs']],
  ['advert.interval','Advert-Intervall Room (Minuten, 0 = aus)','text'],['flood.advert.interval','Flood-Advert-Intervall Room (Stunden, 0 = aus)','text']]],
 ['Synchronisierung (netzschonend)',[['room.store.max','Gespeicherte Nachrichten (1–256)','text'],['room.hist.first','Historie bei Erstanmeldung (0–32)','text'],
  ['room.hist.relogin','Nachlieferung bei Wiederanmeldung (0–32)','text'],['room.hist.path','Pfad für Historie','sel',['direct','flood']]]],
 ['Funk',[['radio','Funkparameter','radio'],['tx','Sendeleistung (dBm)','text'],['af','Airtime-Faktor','text'],['radio.rxgain','Radio RX Gain (Boosted)','sel',['on','off']],['cad','CAD (Kanal frei prüfen)','sel',['on','off']],['int.thresh','Interference Threshold (0 = aus)','text'],['agc.reset.interval','AGC Reset Interval (Sekunden, 0 = aus)','text']]],
 ['Repeater',[['repeat','Weiterleitung','sel',['on','off']],['repeater.name','Repeater-Name','text'],
  ['rpt.advert.interval','Advert-Intervall Repeater (Minuten, 0 = aus, room = wie Room)','text'],['rpt.flood.advert.interval','Flood-Advert-Intervall Repeater (Stunden, 0 = aus, room = wie Room)','text'],['loop.detect','Loop-Erkennung','sel',['off','minimal','moderate','strict']],
  ['flood.max','Max. Hops (Flood)','text'],['flood.max.unscoped','Max. Hops ohne Region','text'],['flood.max.advert','Max. Hops für Adverts','text'],
  ['txdelay','Sendeverzögerung Flood (Faktor)','text'],['direct.txdelay','Sendeverzögerung Direkt (Faktor)','text'],
  ['rxdelay','Empfangsverzögerung (Basis)','text'],['multi.acks','Zusätzliche ACKs','text'],['path.hash.mode','Path-Hash-Modus (0=1 B, 1=2 B, 2=3 B)','text']]]];
// custom.7b: all current values with one request (/api/settings) instead of one connection per field
var SV=null;function gv(k){if(SV&&typeof SV[k]=='string')return Promise.resolve(SV[k]);return cli('get '+k,true)}
function val(t){var l=t.trim().split('\n').pop().replace(/^\s*-> ?/,'');if(/^(ERR|Err|Error|unknown|\?)/i.test(l))return null;return l.replace(/^> ?/,'').replace(/ \(default\)$/,'')}
var BWS=['7.8','10.4','15.6','20.8','31.25','41.7','62.5','125','250','500'];
function radioField(tb){var r=el('tr');r.appendChild(el('td','Frequenz / Bandbreite / SF / CR'));var c=el('td');
 function lab(t,x){var s=el('label',t+' ');s.className='rl';s.appendChild(x);c.appendChild(s);return x}
 var fq=el('input');fq.type='text';fq.inputMode='decimal';fq.maxLength=10;fq.size=9;fq.className='fi';
 var bw=el('select'),sf=el('select'),cr=el('select');
 function opts(s,a){a.forEach(function(o){var op=el('option',String(o));op.value=String(o);s.appendChild(op)})}
 opts(bw,BWS);opts(sf,[5,6,7,8,9,10,11,12]);opts(cr,[5,6,7,8]);
 lab('Frequenz (MHz)',fq);lab('Bandbreite (kHz)',bw);lab('SF',sf);lab('CR 4/',cr);[fq,bw,sf,cr].forEach(function(x){x.disabled=true});
 var sv=act('Speichern',function(){var f=parseFloat(fq.value.replace(',','.'));
  if(!(f>=150&&f<=2500)){msg('Frequenz ungültig (150 bis 2500 MHz).',true);return}
  var v=f.toFixed(3)+','+bw.value+','+sf.value+','+cr.value;
  if(!confirm('Funkparameter auf '+v+' setzen? Aktiv erst nach Neustart. Falsche Werte trennen das Gerät vom Mesh, dann nur per USB oder Ethernet korrigierbar.'))return;
  cli('set radio '+v).then(function(){return load()}).then(function(){setTimeout(loadStatus,300)})});
 c.appendChild(sv);r.appendChild(c);tb.appendChild(r);
 function load(){return gv('radio').then(function(t){var x=val(t);if(x===null){fq.placeholder='nicht verfügbar';sv.disabled=true;return}
  var p=x.split(',');fq.value=parseFloat(p[0]).toFixed(3);var b=parseFloat(p[1]),hit=null;
  BWS.forEach(function(o){if(Math.abs(parseFloat(o)-b)<0.05)hit=o});if(hit===null){hit=String(b);opts(bw,[hit])}bw.value=hit;
  sf.value=String(parseInt(p[2],10));cr.value=String(parseInt(p[3],10));[fq,bw,sf,cr].forEach(function(x){x.disabled=false})})}
 return load}
function field(tb,f){if(f[2]=='radio')return radioField(tb);var r=el('tr'),k=f[0];r.appendChild(el('td',f[1]));var c=el('td'),inp;
 if(f[2]=='sel'){inp=el('select');f[3].forEach(function(o){var op=el('option',o);op.value=o;inp.appendChild(op)})}
 else{inp=el('input');inp.type=f[2]=='secret'?'password':'text';inp.maxLength=f[2]=='secret'?15:60}
 inp.className='fi';inp.disabled=true;c.appendChild(inp);
 if(f[2]=='secret')c.appendChild(act('zeigen',function(){inp.type=inp.type=='password'?'text':'password'}));
 var sv=act('Speichern',function(){var v=inp.value.trim();cli('set '+k+' '+v).then(function(){return cli('get '+k,true)}).then(function(t){var x=val(t);if(x!==null)inp.value=x;setTimeout(loadStatus,300)})});
 c.appendChild(sv);r.appendChild(c);tb.appendChild(r);return function(){return gv(k).then(function(t){var x=val(t);if(x===null){inp.value='';inp.placeholder='nicht verfügbar';sv.disabled=true}else{inp.value=x}inp.disabled=false})}}
function renderSettings(){var b=$('sl');b.textContent='';var loaders=[];
 SET.forEach(function(g){var h=el('tr');var th=el('td',g[0],'gh');th.colSpan=2;h.appendChild(th);b.appendChild(h);g[1].forEach(function(f){loaders.push(field(b,f))})});
 var h=el('tr');var th=el('td','Administration','gh');th.colSpan=2;h.appendChild(th);b.appendChild(h);
 var r=el('tr');r.appendChild(el('td','Admin-Passwort ändern'));var c=el('td');var pw=el('input');pw.type='password';pw.maxLength=15;pw.className='fi';c.appendChild(pw);
 c.appendChild(act('Speichern',function(){var v=pw.value.trim();if(!v)return;if(confirm('Admin-Passwort wirklich ändern? Es gilt sofort für App, Telnet und Web.'))cli('password '+v).then(function(){pw.value=''})}));r.appendChild(c);b.appendChild(r);
 function line(label,state,btns){var r=el('tr');r.appendChild(el('td',label));var c=el('td');c.appendChild(el('span',state+' '));btns.forEach(function(x){c.appendChild(x)});r.appendChild(c);b.appendChild(r)}
 function run(cmd){return function(){cli(cmd).then(function(){setTimeout(loadStatus,300)})}}
 if(st&&st.rpt_name!==undefined)line('Repeater',st.repeat?'an':'aus',[act('Nachbarn suchen',function(){cli('discover.neighbors').then(function(){msg('Suche läuft, Antworten kommen innerhalb von ca. 1 Minute. Danach im Status oder per "neighbors" in der Konsole ansehen.')})}),act('Repeater-Advert senden',run('repeater.advert'))]);
 if(st&&st.batt_warn!==undefined)line('Akkuwarnung',st.batt_warn?'an':'aus',[act(st.batt_warn?'Ausschalten':'Einschalten',run('room.batt warn '+(st.batt_warn?'off':'on'))),act('Testwarnung senden',run('room.batt test'))]);
 if(st&&st.eth){line('NTP',st.eth.ntp,[act('Jetzt abfragen',run('ntp.sync')),act('Server ändern',function(){var v=prompt('NTP-Server (Name oder IP):','pool.ntp.org');if(v)cli('ntp.set '+v.trim())})]);
  line('Netzwerk',st.eth.mode+' '+st.eth.ip,[act('Statische IP',function(){var v=prompt('IP Maske Gateway [DNS], mit Leerzeichen getrennt:',st.eth.ip+' 255.255.255.0 '+st.eth.gw+' '+st.eth.gw);if(v)cli('eth.ip '+v.trim())}),
   act('DHCP',function(){if(confirm('Auf DHCP umstellen? Wird nach Neustart aktiv, die IP kann sich dann ändern.'))cli('eth.dhcp')})])}
 line('Konfiguration','Sicherung ohne Schlüssel und ohne Passwörter',[act('Backup herunterladen',function(){location.href='/backup'}),act('Wiederherstellen…',function(){$('rf').click()})]);
 line('Gerät','Funk- und Netzwerkänderungen werden teils erst nach einem Neustart aktiv.',[act('Neustart',function(){if(confirm('Gerät jetzt neu starten?'))cli('reboot',true).then(function(){msg('Neustart läuft, Seite in ca. 30 s neu laden.')}).catch(function(){msg('Neustart läuft, Seite in ca. 30 s neu laden.')})})]);
 var bad=0;SV=null;get('/api/settings').then(function(j){SV=j},function(){SV=null}).then(function(){
  return loaders.reduce(function(p,f){return p.then(function(){return f().catch(function(){bad++})})},Promise.resolve())}).then(function(){SV=null;
  if(bad)msg(bad+' Einstellungen konnten nicht gelesen werden. Seite neu laden oder Tab erneut öffnen.',true)})}
// ---- restore (custom.7): whitelisted lines, one request each; confirmation prompts like cli() ----
function rline(l){return fetch('/api/restore',{method:'POST',credentials:'same-origin',headers:{'X-CSRF':csrf,'Content-Type':'application/x-www-form-urlencoded'},
 body:'line='+encodeURIComponent(l)}).then(function(r){if(r.status==401){location.href='/';throw new Error('Sitzung abgelaufen')}return r.text()}).then(function(t){
 var last=t.trim().split('\n').pop(),m=last.match(/WARN: (.*)\. Confirm in 60s: (.*)$/);
 if(m){if(confirm('Achtung: '+m[1]+'\n\nWirklich ausführen?'))return rline(m[2]);return '  -> übersprungen'}return t})}
$('rf').onchange=function(){var f=this.files[0];this.value='';if(!f)return;var rd=new FileReader();rd.onload=function(){
 var L=String(rd.result).split(/\r?\n/).map(function(x){return x.trim()}).filter(function(x){return x&&x[0]!='#'});
 if(!L.length){msg('Keine Einstellungen in der Datei.',true);return}
 if(!confirm(L.length+' Einstellungen aus '+f.name+' einspielen?\nSchlüssel und Passwörter sind nicht enthalten. Funkparameter gelten erst nach einem Neustart.'))return;
 show('Konsole');var o=$('cout'),ok=0,bad=0;o.textContent+='# Wiederherstellen aus '+f.name+'\n';
 L.reduce(function(p,l){return p.then(function(){return rline(l).then(function(t){o.textContent+='> '+l+'\n'+t+(t.slice(-1)=='\n'?'':'\n');o.scrollTop=o.scrollHeight;
  if(/ERR|Err|Error|übersprungen/.test(t))bad++;else ok++})})},Promise.resolve()).then(function(){msg('Wiederherstellung: '+ok+' übernommen, '+bad+' Fehler oder übersprungen. Details in der Konsole.',bad>0)})
 .catch(function(e){msg('Fehler: '+e.message,true)})};rd.readAsText(f)};
// ---- console ----
$('cf').onsubmit=function(e){e.preventDefault();var c=$('cin').value.trim();if(!c)return;var o=$('cout');o.textContent+='> '+c+'\n';
 cli(c,true).then(function(t){o.textContent+=t+(t.slice(-1)=='\n'?'':'\n');o.scrollTop=o.scrollHeight}).catch(function(e){o.textContent+='Fehler: '+e.message+'\n'});$('cin').value=''};
$('lo').onclick=function(){fetch('/logout',{method:'POST',credentials:'same-origin',headers:{'X-CSRF':csrf}}).then(function(){location.href='/'})};
show('Status');loadStatus()})();
)JS" "</script>";

static void web_app_page(EthernetClient& c, WebSession* s) {
  web_head(c, 200, "OK", "text/html; charset=utf-8");
  char name[100];
  webEscape(name, sizeof(name), the_mesh.getNodeName(), 'h');
  web_print(c, "<!doctype html><html lang=de><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
          "<link rel=icon href='data:,'>");
  web_printf(c, "<meta name=csrf content='%s'><title>%s</title>", s->csrf, name);
  web_print(c, WEB_STYLE);
  web_printf(c, "</head><body><header><h1>%s</h1><button id=lo>Abmelden</button></header><nav id=nav></nav><p id=msg></p><main>", name);
  web_print(c, "<section id=t_Status><h2>Status</h2><table id=st><tbody><tr><td>Lade&hellip;</td></tr></tbody></table><p class=muted id=upd></p></section>"
          "<section id=t_Posts><h2>Posts</h2><form id=pf class=row><input id=ptext maxlength=140 placeholder='Nachricht des Servers an alle'><button>Senden</button></form>"
          "<p><a class='b sm' href='/export?f=csv'>Export CSV</a><a class='b sm' href='/export?f=json'>JSON</a><a class='b sm' href='/export?f=txt'>Text</a></p><div id=pl></div></section>"
          "<section id=t_Mitglieder><h2>Mitglieder</h2><table><tbody id=ml></tbody></table>"
          "<form id=mf class=row><input id=mkey placeholder='Public Key (64 Hex-Zeichen)'><select id=mrole style='width:auto'>"
          "<option value=2>lesen/schreiben</option><option value=1>nur lesen</option><option value=3>Admin</option></select><button>Hinzuf&uuml;gen</button></form></section>"
          "<section id=t_Einstellungen><h2>Einstellungen</h2><table><tbody id=sl></tbody></table></section>"
          "<section id=t_Konsole><h2>Konsole</h2><pre id=cout></pre><form id=cf class=row><input id=cin placeholder='Befehl, z. B. get radio' autocomplete=off><button>Ausf&uuml;hren</button></form>"
          "<p class=muted>Wie Telnet. prv.key ist gesperrt.</p></section>"
          "<input type=file id=rf accept='.txt,text/plain' style='display:none'>"
          "<p class=muted>Sitzung endet nach 10 Minuten ohne Aktion. HTTP ohne Verschl&uuml;sselung, nur im Heimnetz verwenden.</p></main>");
  web_print(c, WEB_APP_JS);
  web_print(c, "</body></html>");
}

// runs one CLI line exactly like the telnet CLI does; multi-line output and the reply go to 'c'
static void web_run_cli(EthernetClient& c, char* cmd) {
  char reply[160];
  reply[0] = 0;
  if (strstr(cmd, "prv.key") != NULL) {
    strcpy(reply, "ERR - private key only via USB serial");
  } else if (!ethernet_handle_command(cmd, reply)) {
    the_mesh.setCliOutput(&c);
    the_mesh.handleCommand(0, cmd, reply);
    the_mesh.setCliOutput(NULL);
  }
  if (reply[0]) web_printf(c, "  -> %s\r\n", reply);
}

static void web_handle(WebRequest& r, EthernetClient& c) {
  unsigned long now = millis();
  bool is_get = strcmp(r.method, "GET") == 0, is_post = strcmp(r.method, "POST") == 0;
  bool poll = false;   // set below for background status polling
  WebSession* s = NULL;

  if (is_get && strcmp(r.path, "/api/status") == 0) poll = true;
  if (r.sid[0]) s = webSessionFind(&web_sessions, r.sid, now, !poll);

  if (is_get && strcmp(r.path, "/") == 0) {
    if (s) web_app_page(c, s); else web_login_page(c, NULL);
    return;
  }
  if (is_post && strcmp(r.path, "/login") == 0) {
    char pw[32], msg[96];
    if (!webFormGet(r.body, "pw", pw, sizeof(pw))) { web_login_page(c, "Bitte Passwort eingeben."); return; }
    int res = ethernet_login_attempt(pw, msg);
    memset(pw, 0, sizeof(pw));
    if (res > 0) {
      uint8_t rnd[32];
      web_random(rnd, sizeof(rnd));
      WebSession* ns = webSessionCreate(&web_sessions, rnd, now);
      memset(rnd, 0, sizeof(rnd));
      char cookie[100];
      snprintf(cookie, sizeof(cookie), "Set-Cookie: sid=%s; Path=/; HttpOnly; SameSite=Strict\r\n", ns->sid);
      web_redirect(c, cookie);
    } else if (res < 0) {
      web_login_page(c, "Zu viele Fehlversuche. Anmeldung vor\xc3\xbc" "bergehend gesperrt.");
    } else {
      web_login_page(c, "Falsches Passwort.");
    }
    return;
  }
  if (is_post && strcmp(r.path, "/logout") == 0) {
    char tok[WEB_TOKEN_HEX + 1];
    const char* t = r.csrf;
    if (!t[0] && webFormGet(r.body, "csrf", tok, sizeof(tok))) t = tok;
    if (s && webCsrfOk(s, t)) webSessionEnd(s);
    web_redirect(c, "Set-Cookie: sid=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0\r\n");
    return;
  }
  if (!s) {
    if (strncmp(r.path, "/api/", 5) == 0 || strcmp(r.path, "/export") == 0 || strcmp(r.path, "/backup") == 0) {
      web_head(c, 401, "Unauthorized", "application/json");
      web_print(c, "{\"error\":\"login required\"}");
    } else {
      web_head(c, 404, "Not Found", "text/plain; charset=utf-8");
      web_print(c, "404 Not Found\r\n");
    }
    return;
  }
  if (is_get && strcmp(r.path, "/api/status") == 0) {
    web_head(c, 200, "OK", "application/json");
    web_print(c, "{\"room\":");
    the_mesh.writeStatusJson(c);
    // Ethernet / NTP part
    uint8_t mac[6];
    generateEthernetMac(mac);
    IPAddress ip = Ethernet.localIP(), g = Ethernet.gatewayIP();
    char ntp[100];
    if (!ethernet_cfg.ntp_on) snprintf(ntp, sizeof(ntp), "aus");
    else if (ethernet_ntp_last_ok) snprintf(ntp, sizeof(ntp), "%s, zuletzt vor %lu s (%s)", ethernet_cfg.ntp_host,
                                           (unsigned long)((millis() - ethernet_ntp_last_ok_ms) / 1000), ethernet_ntp_last_err);
    else snprintf(ntp, sizeof(ntp), "%s, noch keine Antwort (%s)", ethernet_cfg.ntp_host, ethernet_ntp_last_err);
    char ntp_e[160];
    webEscape(ntp_e, sizeof(ntp_e), ntp, 'j');
    web_printf(c, ",\"eth\":{\"mode\":\"%s\",\"ip\":\"%u.%u.%u.%u\",\"gw\":\"%u.%u.%u.%u\",\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"ntp\":\"%s\"}}",
             ethernet_cfg.mode == ETH_MODE_STATIC ? "statisch" : "DHCP", ip[0], ip[1], ip[2], ip[3], g[0], g[1], g[2], g[3],
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ntp_e);
    return;
  }
  if (is_get && strcmp(r.path, "/api/posts") == 0) {
    web_head(c, 200, "OK", "application/json");
    the_mesh.exportPostsTo(c, 'j');
    return;
  }
  if (is_get && strcmp(r.path, "/api/members") == 0) {
    web_head(c, 200, "OK", "application/json");
    the_mesh.writeMembersJson(c);
    return;
  }
  if (is_post && strcmp(r.path, "/api/cli") == 0) {
    if (!webCsrfOk(s, r.csrf)) { web_head(c, 403, "Forbidden", "text/plain; charset=utf-8"); web_print(c, "  -> ERR - invalid CSRF token\r\n"); return; }
    char cmd[MAX_POST_TEXT_LEN + 1];
    if (!webFormGet(r.body, "cmd", cmd, sizeof(cmd)) || cmd[0] == 0) {
      web_head(c, 400, "Bad Request", "text/plain; charset=utf-8"); web_print(c, "  -> ERR - empty or too long command\r\n"); return;
    }
    web_head(c, 200, "OK", "text/plain; charset=utf-8");
    web_run_cli(c, cmd);
    memset(cmd, 0, sizeof(cmd));   // may contain a password
    return;
  }
  if (is_get && strcmp(r.path, "/api/settings") == 0) {   // custom.7b: all settings of the web form in one response
    static const char* const KEYS[] = { "name", "owner.info", "guest.password", "ro.password", "allow.read.only", "lat", "lon",
      "advert.loc", "advert.interval", "flood.advert.interval", "room.store.max", "room.hist.first", "room.hist.relogin",
      "room.hist.path", "radio", "tx", "af", "radio.rxgain", "cad", "int.thresh", "agc.reset.interval", "repeat",
      "repeater.name", "rpt.advert.interval", "rpt.flood.advert.interval", "loop.detect", "flood.max", "flood.max.unscoped",
      "flood.max.advert", "txdelay", "direct.txdelay", "rxdelay", "multi.acks", "path.hash.mode" };
    web_head(c, 200, "OK", "application/json");
    web_print(c, "{");
    char cmd[40], reply[170], esc[340];
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++) {
      snprintf(cmd, sizeof(cmd), "get %s", KEYS[i]);
      reply[0] = 0;
      the_mesh.handleCommand(0, cmd, reply);
      webEscape(esc, sizeof(esc), reply, 'j');
      web_printf(c, "%s\"%s\":\"%s\"", i ? "," : "", KEYS[i], esc);
    }
    web_print(c, "}");
    return;
  }
  if (is_get && strcmp(r.path, "/backup") == 0) {   // custom.7: configuration backup (no keys, no passwords)
    web_head(c, 200, "OK", "text/plain; charset=utf-8", "Content-Disposition: attachment; filename=\"room-config.txt\"\r\n");
    the_mesh.writeConfigBackup(c);
    return;
  }
  if (is_post && strcmp(r.path, "/api/restore") == 0) {   // custom.7: one whitelisted backup line
    if (!webCsrfOk(s, r.csrf)) { web_head(c, 403, "Forbidden", "text/plain; charset=utf-8"); web_print(c, "  -> ERR - invalid CSRF token\r\n"); return; }
    char line[MAX_POST_TEXT_LEN + 1], reply[160];
    if (!webFormGet(r.body, "line", line, sizeof(line)) || line[0] == 0) {
      web_head(c, 400, "Bad Request", "text/plain; charset=utf-8"); web_print(c, "  -> ERR - empty or too long line\r\n"); return;
    }
    web_head(c, 200, "OK", "text/plain; charset=utf-8");
    reply[0] = 0;
    the_mesh.restoreConfigLine(line, reply);
    if (reply[0]) web_printf(c, "  -> %s\r\n", reply);
    return;
  }
  if (is_get && strcmp(r.path, "/export") == 0) {
    char f[8];
    char fmt = 0;
    const char* ext = "";
    const char* ctype = "";
    if (webFormGet(r.query, "f", f, sizeof(f))) {
      if (strcmp(f, "csv") == 0) { fmt = 'c'; ext = "csv"; ctype = "text/csv; charset=utf-8"; }
      else if (strcmp(f, "json") == 0) { fmt = 'j'; ext = "json"; ctype = "application/json"; }
      else if (strcmp(f, "txt") == 0) { fmt = 't'; ext = "txt"; ctype = "text/plain; charset=utf-8"; }
    }
    if (!fmt) { web_head(c, 400, "Bad Request", "text/plain; charset=utf-8"); web_print(c, "format: csv, json or txt\r\n"); return; }
    char disp[96];
    snprintf(disp, sizeof(disp), "Content-Disposition: attachment; filename=\"room-posts.%s\"\r\n", ext);
    web_head(c, 200, "OK", ctype, disp);
    the_mesh.exportPostsTo(c, fmt);
    return;
  }
  web_head(c, 404, "Not Found", "text/plain; charset=utf-8");
  web_print(c, "404 Not Found\r\n");
}

static void web_ui_begin() {
  webSessionsInit(&web_sessions, WEB_IDLE_MS);
  web_handler = web_handle;
}

#endif
