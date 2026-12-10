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
  "input{padding:7px;border:1px solid #bbb;border-radius:6px;width:100%;box-sizing:border-box}.err{color:#b00020}.muted{color:#5a6372;font-size:13px}"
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

static const char WEB_APP_JS[] =
  "<script>(function(){var csrf=document.querySelector('meta[name=csrf]').content;"
  "function el(t,x){var e=document.createElement(t);if(x!=null)e.textContent=x;return e}"
  "function row(tb,k,v){var r=el('tr');r.appendChild(el('td',k));r.appendChild(el('td',v));tb.appendChild(r)}"
  "function dur(s){var d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return (d?d+' d ':'')+h+' h '+m+' min'}"
  "function show(j){var t=document.getElementById('st');t.textContent='';var tb=el('tbody');"
  "row(tb,'Name',j.name);row(tb,'Firmware',j.ver+' ('+j.build+')');row(tb,'Laufzeit',dur(j.uptime));"
  "row(tb,'Uhr (Ger\\u00e4t)',new Date(j.clock*1000).toLocaleString('de-DE'));"
  "row(tb,'Akku',(j.batt_mv/1000).toFixed(2)+' V'+(j.batt_pct>=0?' (ca. '+j.batt_pct+' %)':''));"
  "row(tb,'Funk',(j.freq_khz/1000).toFixed(3)+' MHz, BW '+(j.bw_hz/1000)+' kHz, SF'+j.sf+', CR'+j.cr+', '+j.tx+' dBm');"
  "row(tb,'Empfang','Rauschen '+j.noise+' dBm, letztes RSSI '+j.rssi+' dBm, SNR '+(j.snr_x4/4).toFixed(2)+' dB');"
  "row(tb,'Pakete','empfangen '+j.recv+', gesendet '+j.sent+', Sendezeit '+j.airtime+' s, Warteschlange '+j.queue);"
  "row(tb,'Posts',j.posts+' / '+j.posts_max+' gespeichert, '+j.posted+' neu seit Start, '+j.pushes+' zugestellt');"
  "if(j.store!==undefined)row(tb,'Speicher',j.store+', '+j.fs_used+' / '+j.fs_total+' B, letzte Schreibdauer '+j.wms+' ms');"
  "if(j.members!==undefined)row(tb,'Mitglieder',j.members+' bekannt, '+j.clients+' verbunden');"
  "if(j.repeat!==undefined)row(tb,'Repeater',(j.repeat?'an':'aus')+', weitergeleitet '+j.fwd+', verworfen: Hops '+j.drop_hops+', Region '+j.drop_region+', Schleife '+j.drop_loop+', Nachbarn '+j.neighbours);"
  "if(j.batt_warn!==undefined)row(tb,'Akkuwarnung',(j.batt_warn?'an':'aus')+', gesendet: '+(['keine','50 %','30 %'][j.batt_warned]||'?'));"
  "row(tb,'Uhrkorrektur','Admin-Login +'+j.clock_admin_fwd+' s, NTP '+j.clock_ntp_delta+' s');"
  "if(j.eth){row(tb,'Ethernet',j.eth.mode+' '+j.eth.ip+', Gateway '+j.eth.gw+', MAC '+j.eth.mac);row(tb,'NTP',j.eth.ntp)}"
  "t.appendChild(tb);document.getElementById('upd').textContent='Stand: '+new Date().toLocaleTimeString('de-DE')}"
  "var tm=null;function later(ms){if(tm)clearTimeout(tm);tm=setTimeout(load,ms)}"
  "function fail(m){document.getElementById('upd').textContent='Fehler beim Laden: '+m+' \u2013 neuer Versuch in 5 s';later(5000)}"
  "function load(){fetch('/api/status',{credentials:'same-origin',headers:{'X-Poll':'1'}}).then(function(r){"
  "if(r.status==401){document.getElementById('upd').textContent='Sitzung abgelaufen, bitte neu anmelden.';setTimeout(function(){location.href='/'},2000);return null}"
  "if(!r.ok)throw new Error('HTTP '+r.status);return r.text()}).then(function(t){if(t===null)return;var x;"
  "try{x=JSON.parse(t)}catch(e){throw new Error('ung\u00fcltige Daten ('+t.length+' Zeichen): '+t.slice(0,80))}"
  "var j=x.room;j.eth=x.eth;show(j);later(15000)}).catch(function(e){fail(e&&e.message?e.message:String(e))})}"
  "document.getElementById('lo').onclick=function(){fetch('/logout',{method:'POST',credentials:'same-origin',headers:{'X-CSRF':csrf}})"
  ".then(function(){location.href='/'})};load()})()</script>";

static void web_app_page(EthernetClient& c, WebSession* s) {
  web_head(c, 200, "OK", "text/html; charset=utf-8");
  char name[100];
  webEscape(name, sizeof(name), the_mesh.getNodeName(), 'h');
  web_print(c, "<!doctype html><html lang=de><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
          "<link rel=icon href='data:,'>");
  web_printf(c, "<meta name=csrf content='%s'><title>%s</title>", s->csrf, name);
  web_print(c, WEB_STYLE);
  web_printf(c, "</head><body><header><h1>%s</h1><button id=lo>Abmelden</button></header><main>", name);
  web_print(c, "<section><h2>Status</h2><table id=st><tbody><tr><td>Lade&hellip;</td></tr></tbody></table><p class=muted id=upd></p></section>"
          "<section><h2>Export der Posts</h2><a class=b href='/export?f=csv'>CSV</a><a class=b href='/export?f=json'>JSON</a>"
          "<a class=b href='/export?f=txt'>Text</a></section>"
          "<p class=muted>Sitzung endet nach 10 Minuten ohne Aktion. HTTP ohne Verschl&uuml;sselung, nur im Heimnetz verwenden.</p></main>");
  web_print(c, WEB_APP_JS);
  web_print(c, "</body></html>");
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
    if (strncmp(r.path, "/api/", 5) == 0 || strcmp(r.path, "/export") == 0) {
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
