#pragma once
// custom.4b: minimal HTTP/1.x request parsing, form decoding, escaping and sessions.
// No Arduino/Ethernet dependency (host-testable). Single request per connection, "Connection: close".

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

#ifndef WEB_REQ_MAX
  #define WEB_REQ_MAX      2560    // request line + headers + body
#endif
#define WEB_BODY_MAX       1024
#define WEB_TOKEN_HEX      32      // 16 random bytes as hex

enum WebReqState : uint8_t { WEB_REQ_MORE = 0, WEB_REQ_DONE, WEB_REQ_BAD, WEB_REQ_TOO_BIG };

struct WebRequest {
  char buf[WEB_REQ_MAX + 1];
  size_t len;
  size_t head_len;        // bytes up to and including the blank line, 0 = not yet seen
  int content_length;
  // parsed
  char method[8];
  char path[64];
  char query[96];
  char sid[WEB_TOKEN_HEX + 1];    // cookie "sid"
  char csrf[WEB_TOKEN_HEX + 1];   // header "X-CSRF"
  const char* body;               // points into buf (NUL-terminated), "" if none
};

static inline void webReqReset(WebRequest* r) {
  r->len = 0; r->head_len = 0; r->content_length = 0;
  r->method[0] = r->path[0] = r->query[0] = r->sid[0] = r->csrf[0] = 0;
  r->buf[0] = 0;
  r->body = "";
}

static inline bool webIsHex(const char* s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

// case-insensitive prefix match of a header line
static inline bool webHdrIs(const char* line, const char* name) {
  size_t n = strlen(name);
  for (size_t i = 0; i < n; i++) {
    char a = line[i], b = name[i];
    if (a >= 'A' && a <= 'Z') a += 32;
    if (b >= 'A' && b <= 'Z') b += 32;
    if (a != b) return false;
  }
  return line[n] == ':';
}

static inline const char* webHdrValue(const char* line, const char* name) {
  const char* v = line + strlen(name) + 1;
  while (*v == ' ' || *v == '\t') v++;
  return v;
}

// copy a token of hex chars (exactly WEB_TOKEN_HEX) into dst, else leave empty
static inline void webCopyToken(char* dst, const char* src) {
  dst[0] = 0;
  size_t n = 0;
  while (src[n] && src[n] != ';' && src[n] != ' ' && src[n] != '\r' && src[n] != '\n') n++;
  if (n == WEB_TOKEN_HEX && webIsHex(src, n)) { memcpy(dst, src, n); dst[n] = 0; }
}

static inline bool webParseHead(WebRequest* r) {
  // request line: METHOD SP target SP HTTP/1.x CRLF
  char* p = r->buf;
  char* sp = strchr(p, ' ');
  if (!sp || sp - p >= (int)sizeof(r->method) || sp == p) return false;
  memcpy(r->method, p, sp - p); r->method[sp - p] = 0;
  p = sp + 1;
  if (*p != '/') return false;
  char* end = strchr(p, ' ');
  if (!end) return false;
  char* eol = strstr(p, "\r\n");
  if (!eol || end > eol || strncmp(end + 1, "HTTP/1.", 7) != 0) return false;
  char* q = (char*)memchr(p, '?', end - p);
  size_t plen = (q ? q : end) - p;
  if (plen >= sizeof(r->path)) return false;
  memcpy(r->path, p, plen); r->path[plen] = 0;
  if (q) {
    size_t qlen = end - q - 1;
    if (qlen >= sizeof(r->query)) return false;
    memcpy(r->query, q + 1, qlen); r->query[qlen] = 0;
  }
  // headers
  char* line = eol + 2;
  while (line < r->buf + r->head_len - 2) {
    char* le = strstr(line, "\r\n");
    if (!le) break;
    *le = 0;
    if (webHdrIs(line, "Content-Length")) {
      const char* v = webHdrValue(line, "Content-Length");
      int n = 0, d = 0;
      while (*v >= '0' && *v <= '9') { n = n * 10 + (*v - '0'); v++; if (++d > 6) return false; }
      if (d == 0 || *v) return false;
      r->content_length = n;
    } else if (webHdrIs(line, "Cookie")) {
      const char* v = webHdrValue(line, "Cookie");
      while (*v) {   // look for sid=...
        while (*v == ' ' || *v == ';') v++;
        if (strncmp(v, "sid=", 4) == 0) { webCopyToken(r->sid, v + 4); break; }
        while (*v && *v != ';') v++;
      }
    } else if (webHdrIs(line, "X-CSRF")) {
      webCopyToken(r->csrf, webHdrValue(line, "X-CSRF"));
    } else if (webHdrIs(line, "Transfer-Encoding")) {
      return false;   // chunked uploads not supported
    }
    line = le + 2;
  }
  return true;
}

// feed received bytes; returns the new state
static inline WebReqState webFeed(WebRequest* r, const uint8_t* data, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (r->len >= WEB_REQ_MAX) return WEB_REQ_TOO_BIG;
    uint8_t c = data[i];
    if (c == 0) return WEB_REQ_BAD;
    r->buf[r->len++] = (char)c;
    r->buf[r->len] = 0;
    if (r->head_len == 0 && r->len >= 4 && memcmp(&r->buf[r->len - 4], "\r\n\r\n", 4) == 0) {
      r->head_len = r->len;
      if (!webParseHead(r)) return WEB_REQ_BAD;
      if (r->content_length > WEB_BODY_MAX) return WEB_REQ_TOO_BIG;
      if (r->head_len + r->content_length > WEB_REQ_MAX) return WEB_REQ_TOO_BIG;
    }
  }
  if (r->head_len && r->len >= r->head_len + (size_t)r->content_length) {
    if (r->len > r->head_len + (size_t)r->content_length) return WEB_REQ_BAD;   // no pipelining
    r->body = &r->buf[r->head_len];
    return WEB_REQ_DONE;
  }
  return WEB_REQ_MORE;
}

static inline int webHexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// application/x-www-form-urlencoded (also query strings). Returns false if key missing,
// value too long, or it contains a bad escape / control character.
static inline bool webFormGet(const char* form, const char* key, char* out, size_t out_size) {
  size_t klen = strlen(key);
  const char* p = form;
  while (p && *p) {
    if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
      p += klen + 1;
      size_t n = 0;
      while (*p && *p != '&') {
        char c = *p++;
        if (c == '+') c = ' ';
        else if (c == '%') {
          int h = webHexVal(p[0]), l = h >= 0 ? webHexVal(p[1]) : -1;
          if (h < 0 || l < 0) return false;
          c = (char)(h * 16 + l); p += 2;
        }
        if ((uint8_t)c < 0x20 || c == 0x7f) return false;
        if (n + 1 >= out_size) return false;
        out[n++] = c;
      }
      out[n] = 0;
      return true;
    }
    p = strchr(p, '&');
    if (p) p++;
  }
  return false;
}

// HTML (mode 'h') or JSON string (mode 'j') escaping into dst; always NUL-terminated, truncates safely
static inline size_t webEscape(char* dst, size_t dst_size, const char* src, char mode) {
  size_t n = 0;
  if (dst_size == 0) return 0;
  for (; *src; src++) {
    char tmp[8];
    const char* rep = NULL;
    uint8_t c = (uint8_t)*src;
    if (mode == 'h') {
      if (c == '<') rep = "&lt;"; else if (c == '>') rep = "&gt;"; else if (c == '&') rep = "&amp;";
      else if (c == '"') rep = "&quot;"; else if (c == '\'') rep = "&#39;";
      else if (c < 0x20) rep = " ";
    } else {
      if (c == '"') rep = "\\\""; else if (c == '\\') rep = "\\\\";
      else if (c == '<') rep = "\\u003c"; else if (c == '>') rep = "\\u003e"; else if (c == '&') rep = "\\u0026";
      else if (c < 0x20) { snprintf(tmp, sizeof(tmp), "\\u%04x", c); rep = tmp; }
    }
    size_t l = rep ? strlen(rep) : 1;
    if (n + l >= dst_size) break;
    if (rep) memcpy(&dst[n], rep, l); else dst[n] = (char)c;
    n += l;
  }
  dst[n] = 0;
  return n;
}

// ---- sessions ----
#ifndef WEB_MAX_SESSIONS
  #define WEB_MAX_SESSIONS  3
#endif
struct WebSession {
  char sid[WEB_TOKEN_HEX + 1];
  char csrf[WEB_TOKEN_HEX + 1];
  unsigned long last_ms;
};

struct WebSessions {
  WebSession s[WEB_MAX_SESSIONS];
  unsigned long idle_ms;
};

static inline void webSessionsInit(WebSessions* w, unsigned long idle_ms) {
  memset(w, 0, sizeof(*w));
  w->idle_ms = idle_ms;
}

static inline bool webTokEq(const char* a, const char* b) {   // constant time, both WEB_TOKEN_HEX long
  uint8_t d = 0;
  for (int i = 0; i < WEB_TOKEN_HEX; i++) d |= (uint8_t)(a[i] ^ b[i]);
  return d == 0;
}

static inline void webToHex(char* dst, const uint8_t* src, size_t n) {
  static const char* hx = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) { dst[i * 2] = hx[src[i] >> 4]; dst[i * 2 + 1] = hx[src[i] & 15]; }
  dst[n * 2] = 0;
}

// rnd: 32 random bytes (16 for sid, 16 for csrf)
static inline WebSession* webSessionCreate(WebSessions* w, const uint8_t rnd[32], unsigned long now) {
  WebSession* slot = &w->s[0];
  for (int i = 0; i < WEB_MAX_SESSIONS; i++) {
    if (w->s[i].sid[0] == 0) { slot = &w->s[i]; break; }
    if ((long)(w->s[i].last_ms - slot->last_ms) < 0) slot = &w->s[i];   // evict least recently used
  }
  webToHex(slot->sid, rnd, 16);
  webToHex(slot->csrf, rnd + 16, 16);
  slot->last_ms = now;
  return slot;
}

// touch=false: lookup without extending the idle timeout (background polling)
static inline WebSession* webSessionFind(WebSessions* w, const char* sid, unsigned long now, bool touch = true) {
  if (strlen(sid) != WEB_TOKEN_HEX) return NULL;
  for (int i = 0; i < WEB_MAX_SESSIONS; i++) {
    WebSession* s = &w->s[i];
    if (s->sid[0] == 0) continue;
    if (now - s->last_ms > w->idle_ms) { memset(s, 0, sizeof(*s)); continue; }   // expired
    if (webTokEq(s->sid, sid)) { if (touch) s->last_ms = now; return s; }
  }
  return NULL;
}

static inline void webSessionEnd(WebSession* s) {
  if (s) memset(s, 0, sizeof(*s));
}

static inline bool webCsrfOk(const WebSession* s, const char* token) {
  return s && strlen(token) == WEB_TOKEN_HEX && webTokEq(s->csrf, token);
}
