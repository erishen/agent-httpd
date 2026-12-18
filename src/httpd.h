#ifndef HTTPD_H
#define HTTPD_H

#include <sys/types.h> /* off_t */
#include <netinet/in.h> /* struct sockaddr_in in shared prototypes */
#include <sys/socket.h> /* socklen_t + struct sockaddr */

#define MAX_REQUEST_SIZE 65536
#define MAX_RESPONSE_SIZE 262144
#define MAX_PATH_SIZE 1024
/* 目录列表缓冲用独立上限,不跟着 MAX_RESPONSE_SIZE 走:列表长度是「目录里
 * 有多少条目」的函数,与单次响应的上限没有因果关系。两者耦合时,只要有人
 * 为了别的目的调大响应上限(曾为容纳更长的 session token 从 64KB 调到
 * 256KB),列表的条目上限就被动跟着涨,既放过了超大列表,也让依赖旧数值的
 * 回归断言悄悄失效。列表保持 64KB,语义与测试断言都稳定。 */
#define MAX_LISTING_SIZE 65536
/* Product name only - no version. Used for the Server: header, error pages,
 * directory-listing footers and CGI SERVER_SOFTWARE, so the fingerprint is
 * consistent and reveals no release details (L1 hardening). */
#define SERVER_VERSION "AgentHTTPD"
#define DEFAULT_PORT 18080
#define CGI_BODY_TMP_THRESHOLD_DEFAULT 524288
#define CGI_TIMEOUT_SECONDS_DEFAULT 30
#define REQUEST_TIMEOUT_SECONDS_DEFAULT 30
#define CGI_TMP_DIR "/tmp"

/* Request-body spooling: a Content-Length body larger than the single
 * 64 KiB read buffer (MAX_REQUEST_SIZE) but no larger than this cap is
 * streamed to a temp file and exposed as req->body_temp_path instead of
 * being rejected; Content-Length above the cap keeps the old 413 +
 * forced-close behaviour. The chunked path keeps its own 64 KiB ceiling:
 * the pure decoder (http_chunk.c) returns -2 when the decoded body would
 * exceed cap and cannot resume mid-chunk, so streaming chunked bodies
 * would need a decoder change of its own. */
#define MAX_BODY_SPOOL_BYTES_DEFAULT 8388608
#define BODY_TMP_DIR "/tmp"

/* Keep-alive limits (RFC 7230 section 6.3): max requests on one connection
 * and idle time waiting for the next pipelined request. */
#define MAX_KEEPALIVE_REQUESTS 100
#define KEEPALIVE_TIMEOUT_SECONDS 5

/* Basic Auth (-a htpasswd): default challenge realm when -r is not given. */
#define DEFAULT_AUTH_REALM "agent-httpd"

/* Prefork worker pool (-w N): N children are pre-spawned and serve
 * connections handed over by the parent over a UNIX socketpair
 * (SCM_RIGHTS); the parent keeps accept() duty exclusively. The
 * concurrency cap is a pipe used as a counting semaphore: it starts with
 * N token bytes (N = free workers) - the parent blocks on a token before
 * dispatching, and each worker writes its token back when done. Portable
 * everywhere (unnamed POSIX sems are unimplemented on macOS), no shm.
 * 0 workers = classic fork-per-connection (default). */
#define DEFAULT_WORKERS 8

/* Spawn n workers serving connections handed over by the parent.
 * Returns 0 on success, -1 on failure (nothing is left running). */
int start_worker_pool(int n, int server_fd);

/* Parent-side dispatch API for the accept loop:
 * pool_claim_slot blocks until a worker frees up (returns 0 when shutdown
 * interrupts the wait); pool_dispatch_fd hands the accepted fd to that
 * worker; on send failure pool_return_token releases the slot again. */
int pool_claim_slot(char *tok_out);
int pool_claim_slot_nb(char *tok_out);
int pool_token_fd(void);
int pool_dispatch_fd(int client_fd);
void pool_return_token(char tok);
/* Event-loop tick hook: refill any base slot whose child has vanished (OOM
 * kill or WORKER_MAX_REQUESTS retirement) and re-issue its token, so a dead
 * worker cannot shrink the pool permanently. No-op when the pool never
 * started. */
void pool_reap(void);
/* Reap the pool's workers and release its fds at shutdown; no-op when the
 * pool never started. */
void pool_shutdown(void);

/* Guard rails (overridable at runtime for tests):
 * - CGI_BODY_TMP_THRESHOLD: CGI response bodies larger than this are spooled
 *   to a temp file and streamed (same mechanism as big static files).
 * - CGI_TIMEOUT_SECONDS / REQUEST_TIMEOUT_SECONDS: after this much silence a
 *   CGI child is killed (504) / a half-sent request is dropped (408), so a
 *   stuck client or script cannot pin a forked handler forever.
 * - POST body reads and the resident-backend relay reuse the request timeout. */
extern int g_cgi_body_tmp_threshold;
extern int g_cgi_timeout_seconds;
extern int g_request_timeout_seconds;
/* Request-body spool: bodies above MAX_REQUEST_SIZE are written to
 * g_body_tmp_dir up to g_body_spool_bytes, then exposed as
 * req->body_temp_path. Overridable via MAX_BODY_SPOOL_BYTES /
 * BODY_SPOOL_DIR (tests set a small cap to exercise the 413 side). */
extern int g_body_spool_bytes;
extern char g_body_tmp_dir[128];

/* Dynamic route captures (":name" path segments). Populated by the
 * framework route matcher (framework.c); route handlers read them (lume
 * exposes them as req.params). Zeroed/unused for literal routes. */
#define HTTP_PATH_PARAMS_MAX 8
#define HTTP_PATH_PARAM_NAME_MAX 64
#define HTTP_PATH_PARAM_VALUE_MAX 128

/* Bounded raw capture of headers the parser does not map to a dedicated
 * HttpRequest field. Stored verbatim as "Name: value\r\n" lines (the same
 * framing http_resp.c re-emits on the response side), so embedders can
 * surface generic req.headers without the parser growing a field per
 * header. Requests rarely carry more than a dozen unknown headers; the
 * cap discards the overflow (lenient, like the pre-capture behavior). */
#define HTTP_EXTRA_HEADERS_MAX 4096
/* Response-side counterpart: extra header lines a handler (or the lume
 * DSL envelope `headers` map) wants appended verbatim. Names whose
 * default security header the framework would also emit suppress that
 * default, so X-Frame-Options / CSP are genuinely overridable. */
#define HTTP_EXTRA_RESP_HEADERS_MAX 1024

typedef struct {
    char method[16];
    char path[MAX_PATH_SIZE];
    char protocol[16];
    char host[256];
    char user_agent[512];
    char referer[512];
    char origin[256]; /* browser Origin header (CSRF / cross-origin guard) */
    char sec_fetch_site[16]; /* Sec-Fetch-Site: none/same-site/same-origin/
                                cross-site (browser's own cross-site verdict;
                                "" = absent) */
    char accept[512];
    char accept_encoding[256];
    char connection[32];
    char content_type[128];
    char authorization[512];
    char cookie[1024]; /* raw Cookie: header value, unsplit */
    char if_none_match[256];
    char if_modified_since[64];
    char expect[32];
    char range[64]; /* raw Range: header value (bytes=N-M single range) */
    char remote_addr[64]; /* client IP, dotted quad (CGI REMOTE_ADDR) */
    char x_forwarded_for[256]; /* raw X-Forwarded-For value, when present */
    int content_length;
    int chunked;       /* Transfer-Encoding: chunked framing (RFC 9110 8.7) */
    int te_unsupported; /* a request transfer coding we cannot frame */
    int body_too_large; /* Content-Length exceeded the body spool cap (413) */
    char *body;
    /* When the body was spooled to a temp file (Content-Length above
     * MAX_REQUEST_SIZE but within the spool cap): non-NULL path, body stays
     * NULL and content_length is the declared byte count. The temp file is
     * removed after the request completes (handle_client). Consumers that
     * need the bytes (CGI stdin, FastCGI STDIN, lume read_file on the
     * exposed req.body_temp_path) read from the file. */
    char *body_temp_path;
    char extra_headers[HTTP_EXTRA_HEADERS_MAX]; /* unknown headers, "Name: value\r\n" lines */
    char path_param_names[HTTP_PATH_PARAMS_MAX][HTTP_PATH_PARAM_NAME_MAX];
    char path_param_values[HTTP_PATH_PARAMS_MAX][HTTP_PATH_PARAM_VALUE_MAX];
    int path_param_count; /* captures stored in the arrays above */
} HttpRequest;

/* Chunked transfer-coding decoder (http_chunk.c): pure state machine over
 * wire bytes, no I/O or allocation. Feed monotonically growing data with
 * http_dechunk_feed(); returns 1 = need more, 0 = done, -1 = malformed,
 * -2 = decoded body exceeds cap. http_dechunk() is the fully-buffered
 * one-shot form. */
typedef struct {
    long p;         /* decode cursor into wire */
    int phase;      /* 0 = chunk-size line, 1 = payload, 2 = trailer, 3 = done */
    long pending;   /* payload bytes still to copy from the current chunk */
    long written;   /* bytes written to out so far */
} HttpChunkState;

int http_dechunk_feed(const char *wire, long wire_len, void *state,
                      char *out, long cap, long *out_len);
int http_dechunk(const char *wire, long wire_len, char *out, long cap,
                 long *out_len);

typedef struct {
    int status_code;
    char status_text[64];
    char content_type[128];
    char content_encoding[64];
    char location[512];
    int retry_after;
    char *body;
    int body_length;
    /* Bodies larger than MAX_STREAMED_SIZE are streamed from `stream_path`
     * after the headers (static: real disk file; CGI: temp file owned by the
     * response, removed after send). */
    char *stream_path;
    int stream_is_temp;
    /* Byte offset where the streamed body starts (0 = whole file; a
     * 206 partial response streams only body_length bytes from here). */
    off_t stream_offset;
    /* 401 only: realm echoed in the WWW-Authenticate challenge. */
    const char *auth_realm;
    /* 401 only: "1" when a session form is available, emitted as
     * X-Auth-Login so scripted clients can follow Location: /login. */
    char auth_login_hint[32];
    /* Built-in /login (and any handler that needs it): one Set-Cookie value,
     * already fully formatted including Path/HttpOnly/SameSite/Max-Age. Empty
     * means no Set-Cookie header is emitted. The /login handler owns the whole
     * line, so it can also express cookie deletion ("name=; Max-Age=0"). */
    char set_cookie[256];
    /* 200 static-file responses: strong (size, mtime) validator echoed by
     * If-None-Match on the next request (304 body-less revalidation). */
    char etag[80];
    /* 200 static-file responses: Last-Modified (IMF-fixdate) for clients
     * that only speak If-Modified-Since. */
    char last_modified[40];
    /* Static-file responses: explicit cache policy. The docroot URLs are not
     * content-addressed ("/js/react-ssr.js" is the same URL across rebuilds),
     * so a copy may be stored but must be revalidated before every reuse.
     * Omitting this header is not neutral: with only Last-Modified present a
     * browser may apply heuristic freshness (10% of the age since the file's
     * mtime) and serve a stale bundle for hours without ever asking the
     * server. Revalidation stays cheap - a matching validator answers 304. */
    char cache_control[64];
    /* 206/416 only: Content-Range header value, e.g. "bytes 0-99/1234". */
    char content_range[80];
    /* 405/OPTIONS only: methods the resource understands, echoed as the
     * Allow header (RFC 9110 15.5.1 makes Allow mandatory on 405). */
    char allow[96];
    /* Extra response headers, verbatim "Name: value\r\n" lines. The lume
     * bridge fills this from the DSL envelope `headers` map (validated:
     * token names, CR/LF-free values). A line naming a header the
     * framework emits by default (X-Frame-Options, X-Content-Type-Options,
     * Referrer-Policy, Content-Security-Policy) suppresses that default
     * for this response, making the security set overridable per route. */
    char extra_headers[HTTP_EXTRA_RESP_HEADERS_MAX];
    /* Streaming dispatchers (SSE chat) write head + body to client_fd
     * themselves; handle_client then only logs (body_length = bytes sent)
     * and closes — no response serialization, no keep-alive. */
    int handled;
    /* Generic streaming hook. When non-NULL, http.c hands client_fd to it
     * *before* the normal serializer runs, and the callee owns the whole
     * response (write headers, write body, close). This is what lets an
     * ordinary route (not just the hard-wired chat endpoint) emit SSE.
     *
     * Contract for the callee:
     *   - writes the complete HTTP response head + body to `fd`
     *   - MUST set *handled to 1 (the http.c path checks it after return)
     *   - returns the number of body bytes written (for the access log)
     * The normal serializer is skipped entirely, so the callee is
     * responsible for Content-Type / security headers itself.
     *
     * Kept as a plain function pointer + opaque data so httpd.h needs no
     * knowledge of the DSL layer that installs it. */
    long (*stream_fn)(void *data, int fd, const HttpRequest *req, int *handled);
    void *stream_data;
} HttpResponse;

/* Basic Auth (-a <htpasswd-file>, -r <realm>). Empty g_auth_file disables
 * auth entirely. Entries are "user:secret" where secret is either plaintext
 * or a crypt(3) hash (DES/MD5/SHA family, auto-detected); mismatching lines
 * are skipped so a malformed file can never turn into "allow all". */
extern char g_auth_file[MAX_PATH_SIZE];
extern char g_auth_realm[128];
int load_htpasswd(const char *path);
/* Verify one Authorization: header value. Returns 1 when valid. */
int check_basic_auth(const char *header_value);
/* Same check without a header: for callers that already hold the decoded pair. */
int auth_check_credentials(const char *user, const char *pass);
/* /logout exemption: true when this request path is the logout endpoint
 * (which must stay reachable without/with stale credentials so a client
 * can actually log out and switch users). */
int is_logout_path(const char *path);
int is_login_path(const char *path);
/* AUTH_PUBLIC_PATHS env (";" 分隔前缀列表) 公共路径豁免: 命中的请求路径在
 * Basic-Auth 门前放行（如 /accounts 切账号页等无敏感数据前端资源, 登出后
 * 必须无认证可达, 否则切账号页自身弹框形成死锁）。与 is_logout_path 同构,
 * 由 event.c / http.c 的 auth 门并列调用。 */
int is_public_path(const char *path);
/* 401 挑战 realm 轮换（登出/切账号）: AUTH_REALM_FILE env 指向计数文件。
 * auth_realm_current() 返回当前应用于 WWW-Authenticate 的 realm 值
 * （计数 N>0 时 "<realm>#N"，否则原 g_auth_realm）；
 * auth_logout_realm_bump(user) 计数 +1 落盘，user 非空时同时写第 2 行
 * 「user|epoch」登出记录（该用户 30s 内的请求被 check_basic_auth 拒一次，
 * 浏览器缓存凭据被 401 打穿 → 重新弹登录框，可切账号）。未配置 env 或不可写
 * 返回 -1。 */
const char *auth_realm_current(void);
int auth_logout_realm_bump(const char *user);

/* Session-cookie auth, an alternative to (not a replacement for) Basic Auth.
 * Enabled by AUTH_SESSION_FILE; with it unset every function below is a no-op
 * that answers "not authenticated", so a deployment that never sets the env
 * keeps exactly the old behaviour.
 *
 * Sessions are opaque server-side tokens mapped to a username:
 *
 *   <token> <user> <expiry_epoch>      one per line, 0600
 *
 * Line-based on purpose: auth.c has no JSON dependency and the file is only
 * ever touched from C. The token is 128 bits of OS entropy in hex (32 chars),
 * minted read-from-/dev/urandom with a fail-closed path (see random_token_hex);
 * the value is a bearer -- possession of the cookie is sufficient, so it is
 * HttpOnly (never visible to JS) and SameSite=Lax (never sent cross-origin).
 * The password is never stored: verification happens against the htpasswd
 * table at POST /login time and is then thrown away. */
extern char g_session_cookie[64]; /* cookie name, default "lume_session" */
/* AUTH_SESSION_FILE env. Empty disables the whole feature. */
int auth_session_enabled(void);
/* Resolve a raw Cookie: header value to a username. 1 on a valid,
 * unexpired token (user_out filled, nulsafe); 0 otherwise. Expired entries
 * are reaped lazily on the way through. */
int auth_session_verify(const char *cookie_header, char *user_out, size_t out_size);
/* Roles for a known user: optional 3rd column of the htpasswd line
 * ("user:hash:g1,g2") as a comma-separated string, "" when unset. Returns 1
 * if the user exists, 0 otherwise. Exposed to the DSL as req.roles. */
int auth_user_roles(const char *user, char *out, size_t out_size);
/* ---- login failure limiter (loginlimit.c) ----
 * Per-(user, ip) consecutive-failure counter with exponential backoff, shared
 * across fork workers via mmap. Guards the /login form against brute force
 * and password spraying; the per-IP token bucket (ratelimit.c) only throttles
 * request volume and cannot see success vs failure. */
void login_limiter_init(void);
/* Seconds until the (user, ip) lockout expires; 0 = not locked. */
long login_limiter_blocked_for(const char *user, const char *ip);
/* Record one failed login for (user, ip). */
void login_limiter_fail(const char *user, const char *ip);
/* A successful login clears the (user, ip) counter and lockout. */
void login_limiter_success(const char *user, const char *ip);
/* Gate-only convenience: true when this Cookie: value carries a valid
 * unexpired session. Ignores the username. */
int auth_session_valid(const char *cookie_header);
/* Mint a token for an already-verified user and write it. 1 on success. */
int auth_session_create(const char *user, char *token_out, size_t out_size);
/* Delete the token carried by this Cookie: header, if any. 0 otherwise. */
int auth_session_delete(const char *cookie_header);
/* Fully formatted Set-Cookie line for the given token (or empty string to
 * clear it). Returns the Max-Age in seconds for callers that need it. */
int auth_session_cookie_line(const char *token, char *out, size_t out_size);
/* Turn the 401 HTML body into a parseable JSON body for machine routes.
 * set_error_response() always answers with an HTML error page; an SPA doing
 * fetch().json() on that body dies with 'Unexpected token "<", "<!DOCTYPE "
 * ... is not valid JSON' and cannot recover. For /api/ the machine-readable
 * body wins over the human page -- Location: /login plus X-Auth-Login: 1
 * (already set by the caller) are how the client learns to redirect. Other
 * paths keep the HTML page: a browser navigating there should see something
 * readable. No-op when sessions are off, so Basic-only deployments are
 * untouched. */
void auth_401_as_json(HttpResponse *response, const char *path);

/* Per-IP rate limiting (token bucket, shared memory across workers).
 * g_rate_limit_rps == 0 disables. rate_limit_init() must run once in the
 * PARENT before workers are forked; rate_limit_allow(ip) is process-safe.
 *
 * The limiter key is a 32-bit value: the IPv4 address in NETWORK byte order
 * (struct sockaddr_in.sin_addr.s_addr) for v4 peers, or a stable FNV-1a hash
 * of the 128-bit address for IPv6 peers, so a direct connection and an
 * X-Forwarded-For hop compare identically and IPv6 clients land in consistent
 * buckets instead of all in bucket 0.
 *
 * Behind a trusted reverse proxy the real client IP lives in the
 * X-Forwarded-For header. rate_limit_key_from_peer() resolves it only when the
 * direct peer is in the trusted set configured via
 * rate_limit_set_trusted_proxies(); otherwise it falls back to the peer key.
 * This keeps a spoofed X-Forwarded-For from an untrusted source powerless.
 * Trust is matched against the peer ADDRESS, so proxies reached over IPv4 or
 * IPv6 are both supported. */
extern int g_rate_limit_rps;
void rate_limit_init(void);
/* Configure the trusted-proxy CIDR/IP list. Comma-separated; each entry is
 * IPv4 or IPv6, with an optional prefix, e.g.
 * "127.0.0.1,10.0.0.0/8,172.16.0.0/12,::1,2001:db8::/32,[fe80::1]". Call once
 * before fork. Entries are trimmed of surrounding blanks; a bracketed IPv6
 * literal and a "/nnn" prefix are both accepted. A malformed entry (bad
 * address or non-numeric/out-of-range prefix) is dropped — it never widens
 * the trusted set. Empty/unset means "trust nobody" -> X-Forwarded-For is
 * never used. */
void rate_limit_set_trusted_proxies(const char *csv);
/* True when the peer address sits inside a trusted proxy subnet. Matched by
 * family + masked prefix; an unknown address family is never trusted. */
int rate_limit_is_trusted(const struct sockaddr *sa, socklen_t len);
/* First (leftmost, original-client) address in an X-Forwarded-For value, as a
 * bucket key: IPv4 in network order or an FNV-1a hash of an IPv6 literal.
 * Accepts "1.2.3.4", "1.2.3.4:port", "2001:db8::1" and "[2001:db8::1]:port".
 * 0 if nothing parseable. */
unsigned int rate_limit_parse_xff(const char *xff);
/* Resolve the IP to limit on: X-Forwarded-For's first hop when the peer is
 * trusted, else the peer itself. Always network order. */
unsigned int rate_limit_key_from_peer(const struct sockaddr *sa, socklen_t len,
                                      const HttpRequest *req);
int rate_limit_allow(unsigned int ip);

/* Shared request pipeline: method check + CGI/static dispatch.
 * Fills `response`; response->body is heap-owned by caller.
 * `client_fd` is polled for early-close while a CGI runs (pass -1 when the
 * client is not on the line, e.g. the FastCGI server path). */
int process_request(HttpRequest *request, HttpResponse *response, int client_fd);

/* Fast-path predicate for the master event loop: true only for requests the
 * loop can serve without ever blocking (GET/HEAD, no body, not a CGI path,
 * not the native chat route, not the /react FastCGI relay). Everything else
 * is handed off to a blocking pool worker. */
int is_fast_request(const HttpRequest *request);

/* Dev mode (-v <port>): true when the request must be proxied to the Vite
 * development server (client module transforms under /@ and /src/, the dev
 * SSR pages under /react/ except the native chat route). These are served by
 * the blocking worker pool via a plain HTTP forward. */
int is_vite_proxy_route(const HttpRequest *request);

/* True when the raw header block asks for a WebSocket upgrade (HMR tunnel). */
int is_websocket_upgrade(const char *raw, size_t len);

/* True when `path` falls under the configurable React SSR relay prefix
 * (server{ react_prefix = "..." }, default "/react"). "/" matches everything. */
int is_react_prefix_path(const char *path);

/* True for paths the React relay must never swallow (API/built-ins/static
 * roots) even when its prefix is "/". */
int is_react_reserved_path(const char *path);

/* Serialize an HttpResponse into a raw HTTP/1.1 message. Returns bytes sent.
 * keep_alive selects the Connection header value (1 = keep-alive). */
int build_response(const HttpResponse *response, int head_only, int keep_alive, char *raw_response, int *response_len);

/* Send the part of a dynamic body that build_response() could not copy into
 * the caller's MAX_RESPONSE_SIZE buffer, starting at `from`. Content-Length
 * already promised the whole body, so a short return means the peer stalled
 * and the caller must close the connection rather than keep it alive.
 * wait_ms <= 0: blocking socket (worker thread); wait_ms > 0: non-blocking
 * socket, wait up to wait_ms for room on EAGAIN (event loop). */
size_t stream_body_tail(int client_fd, const char *body, size_t body_length,
                        size_t from, int wait_ms);

/* Serve one accepted client connection to completion (keep-alive loop).
 * Closes client_fd before returning. */
void handle_client(int client_fd, const struct sockaddr *client_addr,
                   socklen_t client_addr_len);

void set_error_response(HttpResponse *response, int status_code, const char *status_text);

void log_request(const char *client_ip, const HttpRequest *request, int status_code, int bytes);

/* FCGI client: relay one request to a resident FastCGI backend and stream
 * its raw HTTP/1.1 response straight to client_fd (no fixed-size cap, so
 * large SSR pages no longer 502). Returns the backend status code (>=100)
 * on success, or -1 if the exchange could not even be attempted (nothing
 * was streamed yet — the caller should render its own 502).
 * `body_bytes` (may be NULL) receives the response BODY bytes forwarded,
 * for the access log's %b field: the head is located inside the first
 * STDOUT frame, since the relay itself only ever sees whole messages. */
int forward_to_fcgi(const char *sock_path, const HttpRequest *request,
                    const char *remote_addr, int client_fd, int *body_bytes);

/* Dev-proxy (-v) header construction, extracted to src/cgi/vite.c for unit tests.
 * line_has_embedded_crlf is also used by proxy_to_vite for request-line checks. */
int line_has_embedded_crlf(const char *line, size_t ll);
size_t vite_build_headers(char *buf, size_t bufsz, const char *raw,
                           size_t hdr_len, int port);

#endif