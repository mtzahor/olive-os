#pragma once

#include <olive/types.h>

/* Freestanding Browser Security Engine for Olive Browser.
 * Pure integer C11, zero libc, zero floating-point, VMO-allocatable.
 * Enforces Origin/SOP, CORS, CSP Level 2/3, HSTS, HTTPS-Only, Mixed-Content
 * blocking, Referrer-Policy, Cookie HttpOnly/Secure/SameSite, origin-partitioned
 * Web Storage, Tracker Shield, and DevTools Console/Network logs. */

#define WEB_SEC_MAX_CSP_DIRS    8U
#define WEB_SEC_MAX_CSP_SRCS    12U
#define WEB_SEC_MAX_HSTS        64U
#define WEB_SEC_MAX_COOKIES     64U
#define WEB_SEC_MAX_STORAGE     128U
#define WEB_SEC_MAX_NETLOG      64U
#define WEB_SEC_MAX_CONSOLE     128U

/* CSP directive ids */
enum {
    WEB_CSP_DEFAULT = 0,
    WEB_CSP_SCRIPT,
    WEB_CSP_STYLE,
    WEB_CSP_IMG,
    WEB_CSP_CONNECT,
    WEB_CSP_BASE_URI,
    WEB_CSP_FRAME_ANC,
    WEB_CSP_COUNT
};

/* Cookie SameSite values */
enum {
    WEB_SAMESITE_NONE   = 0,
    WEB_SAMESITE_LAX    = 1,
    WEB_SAMESITE_STRICT = 2
};

/* Console message levels */
enum {
    WEB_CON_LOG   = 0,
    WEB_CON_INFO  = 1,
    WEB_CON_WARN  = 2,
    WEB_CON_ERROR = 3,
    WEB_CON_CSP   = 4,
    WEB_CON_RET   = 5
};

typedef struct {
    char scheme[12];
    char host[128];
    u16  port;
    u8   valid;
    u8   pad;
} WebOrigin;

typedef struct {
    u8   present;
    u8   allow_none;
    u8   allow_self;
    u8   allow_unsafe_inline;
    u8   allow_unsafe_eval;
    u8   allow_wildcard;
    u8   allow_https;
    u8   allow_http;
    u8   allow_data;
    u8   src_cnt;
    char srcs[WEB_SEC_MAX_CSP_SRCS][64];
} WebCspDir;

typedef struct {
    u8        has_policy;
    u8        upgrade_insecure;
    u8        strict_mode;
    u8        pad;
    u32       violation_cnt;
    WebCspDir dirs[WEB_CSP_COUNT];
} WebCsp;

typedef struct {
    char host[96];
    u8   include_subdomains;
    u8   valid;
    u16  pad;
} WebHstsEntry;

typedef struct {
    char name[48];
    char value[128];
    char domain[96];
    char path[64];
    u8   secure;
    u8   http_only;
    u8   same_site;
    u8   valid;
} WebCookie;

typedef struct {
    char origin[96];
    char key[64];
    char val[192];
    u8   is_session;
    u8   valid;
    u16  pad;
} WebStorageItem;

typedef struct {
    char method[8];
    char type[8];
    char url[192];
    i32  status;
    u32  raw_bytes;
    u32  decoded_bytes;
    u32  rtt_ms;
    u32  tls_cipher;
    u32  resp_flags;
    u8   blocked;
    u8   is_https;
    u16  pad;
    char reason[64];
    char content_type[48];
    char cert_cn[48];
} WebNetLogEntry;

typedef struct {
    u8   level;
    u8   pad[3];
    char text[256];
} WebConsoleMsg;

typedef struct {
    /* User-controllable security toggles */
    bool https_only;
    bool js_enabled;
    bool tracker_shield;
    bool strict_csp;

    /* Per-page counters */
    u32  blocked_trackers;
    u32  blocked_mixed;
    u32  blocked_csp;

    /* Active document security context */
    WebOrigin current_origin;
    WebCsp    active_csp;
    char      current_xfo[64];
    char      current_ref_policy[64];
    bool      current_nosniff;
    u32       current_tls_cipher;
    char      current_cert_cn[64];

    /* Persistent browser state */
    WebHstsEntry   hsts[WEB_SEC_MAX_HSTS];
    u32            hsts_cnt;
    WebCookie      cookies[WEB_SEC_MAX_COOKIES];
    u32            cookie_cnt;
    WebStorageItem storage[WEB_SEC_MAX_STORAGE];
    u32            storage_cnt;

    /* DevTools ring logs */
    WebNetLogEntry netlog[WEB_SEC_MAX_NETLOG];
    u32            netlog_cnt;
    WebConsoleMsg  console[WEB_SEC_MAX_CONSOLE];
    u32            console_cnt;
} WebSecurity;

/* Lifecycle */
void web_sec_init(WebSecurity *sec);
void web_sec_reset_page(WebSecurity *sec, const char *page_url);
void web_sec_clear_site_data(WebSecurity *sec);

/* Origin & SOP */
bool web_sec_parse_origin(const char *url, WebOrigin *out);
bool web_sec_same_origin(const WebOrigin *a, const WebOrigin *b);
void web_sec_origin_str(const WebOrigin *o, char *out, usize cap);

/* CSP Level 2/3 */
void web_csp_reset(WebCsp *csp);
void web_csp_parse(WebCsp *csp, const char *header);
bool web_csp_allow(WebSecurity *sec, u8 dir, const char *url, bool is_inline, bool is_eval);

/* HSTS, HTTPS-Only, Mixed-Content, Navigation Safety, CORS, Referrer */
void web_sec_hsts_record(WebSecurity *sec, const char *host, const char *header);
bool web_sec_hsts_matches(const WebSecurity *sec, const char *host);
bool web_sec_upgrade_url(WebSecurity *sec, const char *in_url, char *out_url, usize cap);
bool web_sec_check_mixed_content(WebSecurity *sec, const char *sub_url, bool active);
bool web_sec_url_safe_nav(const char *url);
bool web_sec_check_cors(const WebSecurity *sec, const char *req_url, const char *acao_hdr);
void web_sec_compute_referer(const WebSecurity *sec, const char *from_url, const char *to_url,
                             char *out_ref, usize cap);

/* Cookies (HttpOnly / Secure / SameSite / Domain / Path) */
bool web_sec_cookie_set(WebSecurity *sec, const char *page_url, const char *set_cookie_hdr, bool from_js);
void web_sec_cookie_header(const WebSecurity *sec, const char *req_url, bool is_same_site,
                           char *out, usize cap);
void web_sec_cookie_js_get(const WebSecurity *sec, const char *page_url, char *out, usize cap);
void web_sec_cookie_apply_multi(WebSecurity *sec, const char *page_url, const char *lines);

/* Origin-partitioned Web Storage */
bool web_sec_storage_set(WebSecurity *sec, const char *origin, bool is_session,
                         const char *key, const char *val);
const char *web_sec_storage_get(const WebSecurity *sec, const char *origin, bool is_session,
                                const char *key);
bool web_sec_storage_remove(WebSecurity *sec, const char *origin, bool is_session, const char *key);
void web_sec_storage_clear(WebSecurity *sec, const char *origin, bool is_session);
u32  web_sec_storage_count(const WebSecurity *sec, const char *origin, bool is_session);
const char *web_sec_storage_key(const WebSecurity *sec, const char *origin, bool is_session, u32 idx);

/* Tracker Shield */
bool web_sec_is_tracker(const WebSecurity *sec, const char *url);

/* DevTools Console & Network Logging */
void web_sec_console_add(WebSecurity *sec, u8 level, const char *text);
void web_sec_console_clear(WebSecurity *sec);
void web_sec_netlog_add(WebSecurity *sec, const char *method, const char *type, const char *url,
                        i32 status, u32 raw_bytes, u32 decoded_bytes, u32 rtt_ms,
                        u32 tls_cipher, u32 resp_flags, bool blocked, bool is_https,
                        const char *reason, const char *content_type, const char *cert_cn);
void web_sec_netlog_clear(WebSecurity *sec);
