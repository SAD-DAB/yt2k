/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Single-threaded non-blocking HTTPS/1.1 + RFC 6455 WebSocket server for yt2k.
 * Runs exclusively inside ytm-stream.elf (never inside SceShellUI).
 *
 * Security:
 *   - Cookie session (yt2k_sid, HttpOnly; Secure; SameSite=Strict) from PIN login
 *     OR Authorization: Bearer <auth_token>.
 *   - Login rate-limit: 5 failures -> 30 s cooldown (HTTP 429).
 *   - Origin vs Host check on every POST and /ws/audio upgrade (CSRF defense).
 *   - Strict frame bounds (HTTP body <= 4 KB, WS payload <= 16 KB, masked only).
 *   - Fixed security headers on all HTTP responses.
 */
#pragma once

#include "../protocol/ytm_proto.h"
#include "ytm_tls.h"
#include "../daemon/ytm_config.h"

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include "yt2k_web_blob.h"
void arc4random_buf(void *buf, std::size_t nbytes);
}

#define YTM_WEB_MAX_CLIENTS   4
#define YTM_WEB_MAX_SESSIONS  8
#define YTM_WEB_RX_CAP        20480u
#define YTM_WEB_TX_CAP        65536u

struct YtmWebSession {
    bool active = false;
    char sid[65]{};
    std::uint64_t created_ms = 0;
};

struct YtmWebCallbacks {
    void *ctx = nullptr;
    void (*fill_status_json)(void *ctx, char *out, std::size_t cap, bool authed) = nullptr;
    bool (*set_audio)(void *ctx, int has_vol, int vol, int has_mute, int mute,
                      int has_eq, const float eq[YTM_EQ_BANDS]) = nullptr;
    void (*fill_profiles_json)(void *ctx, char *out, std::size_t cap) = nullptr;
    bool (*update_eq_profile)(void *ctx, const char *action, const char *name,
                              const float eq[YTM_EQ_BANDS], char *resp, std::size_t cap) = nullptr;
    bool (*set_latency)(void *ctx, const char *preset, long target_ms, long prime_ms) = nullptr;
    bool (*control)(void *ctx, const char *action) = nullptr;
    bool (*update_settings)(void *ctx, const char *new_pin, int has_ip, const char *ip,
                            bool regen_token, bool regen_cert, int disable_auth,
                            int has_tcp_auth, int tcp_auth,
                            char *resp_json, std::size_t resp_cap) = nullptr;
    bool (*ws_claim)(void *ctx, int slot, const char *ip, const char *kind, bool takeover) = nullptr;
    void (*ws_release)(void *ctx, int slot) = nullptr;
    void (*ws_pcm)(void *ctx, int slot, const std::uint8_t *pcm, std::uint32_t len) = nullptr;
    void (*ws_control)(void *ctx, int slot, const char *cmd) = nullptr;
    bool (*auth_required)(void *ctx) = nullptr;
    bool (*verify_pin)(void *ctx, const char *pin) = nullptr;
    bool (*verify_bearer)(void *ctx, const char *token_hex) = nullptr;
    void (*on_pin_login_success)(void *ctx) = nullptr;
    void (*log)(void *ctx, const char *msg) = nullptr;
};

struct YtmWebConn {
    int fd = -1;
    char peer_ip[40]{};
    mbedtls_ssl_context ssl{};
    bool ssl_init = false;
    bool sniffed = false;
    bool is_plain_http = false;
    bool handshake_done = false;
    bool is_ws = false;
    bool close_after_tx = false;
    int  slot_idx = 0;
    std::uint64_t last_ms = 0;

    std::uint8_t rx[YTM_WEB_RX_CAP + 1u]{};
    std::size_t  rx_len = 0;
    std::uint8_t tx[YTM_WEB_TX_CAP]{};
    std::size_t  tx_len = 0;
    std::size_t  tx_off = 0;

    void reset_conn(int idx) {
        if (ssl_init) {
            mbedtls_ssl_free(&ssl);
            ssl_init = false;
        }
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
        peer_ip[0] = '\0';
        sniffed = false;
        is_plain_http = false;
        handshake_done = false;
        is_ws = false;
        close_after_tx = false;
        slot_idx = idx;
        last_ms = 0;
        rx_len = 0;
        tx_len = 0;
        tx_off = 0;
    }
};

struct YtmWebServer {
    int listen_fd = -1;
    ytm_tls::ServerContext *tls = nullptr;
    YtmWebCallbacks cb{};
    YtmWebConn conns[YTM_WEB_MAX_CLIENTS]{};
    YtmWebSession sessions[YTM_WEB_MAX_SESSIONS]{};
    unsigned login_fails = 0;
    std::uint64_t login_lock_until = 0;

    void init(int lfd, ytm_tls::ServerContext *tctx, const YtmWebCallbacks &callbacks) {
        listen_fd = lfd;
        tls = tctx;
        cb = callbacks;
        for (int i = 0; i < YTM_WEB_MAX_CLIENTS; ++i) {
            conns[i].slot_idx = i;
        }
    }

    void close_slot(int i) {
        if (i < 0 || i >= YTM_WEB_MAX_CLIENTS) return;
        if (conns[i].is_ws && cb.ws_release) {
            cb.ws_release(cb.ctx, i);
        }
        conns[i].reset_conn(i);
    }

    void close_slot_with_ws_code(int i, std::uint16_t code, const char *reason) {
        if (i < 0 || i >= YTM_WEB_MAX_CLIENTS) return;
        YtmWebConn &c = conns[i];
        if (c.fd >= 0 && c.is_ws) {
            std::uint8_t pl[64];
            pl[0] = static_cast<std::uint8_t>((code >> 8) & 0xffu);
            pl[1] = static_cast<std::uint8_t>(code & 0xffu);
            std::size_t rlen = reason ? std::strlen(reason) : 0u;
            if (rlen > sizeof(pl) - 2u) rlen = sizeof(pl) - 2u;
            if (rlen > 0u) std::memcpy(pl + 2u, reason, rlen);
            (void)send_ws_frame(c, 0x8u, pl, 2u + rlen);
        }
        close_slot(i);
    }

    void shutdown_all() {
        for (int i = 0; i < YTM_WEB_MAX_CLIENTS; ++i) close_slot(i);
        if (listen_fd >= 0) {
            close(listen_fd);
            listen_fd = -1;
        }
    }

    void drop_other_sessions(const char *keep_sid) {
        for (auto &s : sessions) {
            if (s.active && (!keep_sid || std::strcmp(s.sid, keep_sid) != 0)) {
                s.active = false;
                s.sid[0] = '\0';
            }
        }
    }

    static void trim_ws(char *s) {
        while (*s == ' ' || *s == '\t') std::memmove(s, s + 1, std::strlen(s));
        std::size_t n = std::strlen(s);
        while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
            s[--n] = '\0';
        }
    }

    static bool get_header(const char *hdrs, const char *name, char *out, std::size_t cap) {
        std::size_t nlen = std::strlen(name);
        const char *p = hdrs;
        while (p && *p) {
            const char *eol = std::strstr(p, "\r\n");
            std::size_t llen = eol ? static_cast<std::size_t>(eol - p) : std::strlen(p);
            if (llen == 0) break;
            if (llen > nlen && p[nlen] == ':' && strncasecmp(p, name, nlen) == 0) {
                const char *v = p + nlen + 1;
                std::size_t vlen = llen - (nlen + 1);
                while (vlen > 0 && (*v == ' ' || *v == '\t')) { ++v; --vlen; }
                while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) --vlen;
                if (vlen >= cap) vlen = cap - 1;
                std::memcpy(out, v, vlen);
                out[vlen] = '\0';
                return true;
            }
            if (!eol) break;
            p = eol + 2;
        }
        return false;
    }

    bool origin_ok(const char *hdrs) const {
        char origin[256]{}, host[128]{};
        if (!get_header(hdrs, "Origin", origin, sizeof(origin))) {
            return true; /* non-browser CLI clients omit Origin */
        }
        if (!get_header(hdrs, "Host", host, sizeof(host))) return false;
        const char *scheme_end = std::strstr(origin, "://");
        const char *ohost = scheme_end ? (scheme_end + 3) : origin;
        const char *slash = std::strchr(ohost, '/');
        std::size_t olen = slash ? static_cast<std::size_t>(slash - ohost) : std::strlen(ohost);
        return olen == std::strlen(host) && strncasecmp(ohost, host, olen) == 0;
    }

    bool extract_sid(const char *hdrs, char sid_out[65]) const {
        char cookie[512]{};
        if (!get_header(hdrs, "Cookie", cookie, sizeof(cookie))) return false;
        const char *p = std::strstr(cookie, "yt2k_sid=");
        if (!p) return false;
        p += 9;
        std::size_t n = 0;
        while (p[n] && p[n] != ';' && p[n] != ' ' && n < 64) {
            sid_out[n] = p[n];
            ++n;
        }
        sid_out[n] = '\0';
        return n == 64;
    }

    bool is_authed(const char *hdrs, char *sid_out = nullptr) const {
        char sid[65]{};
        if (extract_sid(hdrs, sid)) {
            for (const auto &s : sessions) {
                if (s.active && ytm_const_eq(
                        reinterpret_cast<const std::uint8_t *>(s.sid),
                        reinterpret_cast<const std::uint8_t *>(sid), 64)) {
                    if (sid_out) std::memcpy(sid_out, sid, 65);
                    return true;
                }
            }
        }
        char auth[160]{};
        if (get_header(hdrs, "Authorization", auth, sizeof(auth))) {
            if (strncasecmp(auth, "Bearer ", 7) == 0 && cb.verify_bearer &&
                cb.verify_bearer(cb.ctx, auth + 7)) {
                return true;
            }
        }
        return false;
    }

    void create_session(std::uint64_t tnow, char sid_out[65]) {
        std::uint8_t rnd[32];
        arc4random_buf(rnd, sizeof(rnd));
        ytm_cfg::bytes_to_hex(rnd, sizeof(rnd), sid_out);
        int pick = 0;
        std::uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < YTM_WEB_MAX_SESSIONS; ++i) {
            if (!sessions[i].active) { pick = i; break; }
            if (sessions[i].created_ms < oldest) { oldest = sessions[i].created_ms; pick = i; }
        }
        sessions[pick].active = true;
        std::memcpy(sessions[pick].sid, sid_out, 65);
        sessions[pick].created_ms = tnow;
    }

    bool queue_tx(YtmWebConn &c, const void *data, std::size_t len) {
        if (c.tx_len - c.tx_off + len > sizeof(c.tx)) return false;
        if (c.tx_off > 0) {
            std::memmove(c.tx, c.tx + c.tx_off, c.tx_len - c.tx_off);
            c.tx_len -= c.tx_off;
            c.tx_off = 0;
        }
        std::memcpy(c.tx + c.tx_len, data, len);
        c.tx_len += len;
        return flush_tx(c);
    }

    bool flush_tx(YtmWebConn &c) {
        while (c.tx_off < c.tx_len) {
            int n = mbedtls_ssl_write(&c.ssl, c.tx + c.tx_off, c.tx_len - c.tx_off);
            if (n > 0) {
                c.tx_off += static_cast<std::size_t>(n);
                continue;
            }
            if (n == MBEDTLS_ERR_SSL_WANT_WRITE || n == MBEDTLS_ERR_SSL_WANT_READ) return true;
            return false;
        }
        c.tx_off = 0;
        c.tx_len = 0;
        return true;
    }

    bool send_http(YtmWebConn &c, int code, const char *status, const char *ctype,
                   const char *body, std::size_t body_len, const char *extra_hdr = nullptr) {
        char hdr[1024];
        int hn = std::snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 %d %s\r\n"
            "Content-Type: %s\r\n"
            "Content-Length: %zu\r\n"
            "X-Content-Type-Options: nosniff\r\n"
            "X-Frame-Options: DENY\r\n"
            "Referrer-Policy: no-referrer\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n"
            "%s\r\n",
            code, status, ctype, body_len, extra_hdr ? extra_hdr : "");
        if (hn <= 0 || static_cast<std::size_t>(hn) >= sizeof(hdr)) return false;
        c.close_after_tx = true;
        if (!queue_tx(c, hdr, static_cast<std::size_t>(hn))) return false;
        if (body_len > 0 && !queue_tx(c, body, body_len)) return false;
        return true;
    }

    bool send_json(YtmWebConn &c, int code, const char *status, const char *json, const char *extra_hdr = nullptr) {
        return send_http(c, code, status, "application/json; charset=utf-8", json, std::strlen(json), extra_hdr);
    }

    bool send_ws_frame(YtmWebConn &c, std::uint8_t opcode, const void *payload, std::size_t len) {
        if (len > 125u) return false;
        std::uint8_t frame[2 + 125];
        frame[0] = static_cast<std::uint8_t>(0x80u | opcode);
        frame[1] = static_cast<std::uint8_t>(len);
        if (len > 0 && payload) std::memcpy(frame + 2, payload, len);
        return queue_tx(c, frame, 2 + len);
    }

    void accept_new(std::uint64_t tnow) {
        if (listen_fd < 0 || !tls || !tls->cert_ready) return;
        sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        int fd = accept(listen_fd, reinterpret_cast<sockaddr *>(&peer), &plen);
        if (fd < 0) return;

        int slot = -1;
        for (int i = 0; i < YTM_WEB_MAX_CLIENTS; ++i) {
            if (conns[i].fd < 0) { slot = i; break; }
        }
        if (slot < 0) {
            close(fd);
            return;
        }
        int one = 1;
#ifdef SO_NOSIGPIPE
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        else (void)setsockopt(fd, SOL_SOCKET, 0x1200, &one, sizeof(one));

        YtmWebConn &c = conns[slot];
        c.reset_conn(slot);
        c.fd = fd;
        c.last_ms = tnow;
        inet_ntop(AF_INET, &peer.sin_addr, c.peer_ip, sizeof(c.peer_ip));

        mbedtls_ssl_init(&c.ssl);
        if (mbedtls_ssl_setup(&c.ssl, &tls->conf) != 0) {
            close_slot(slot);
            return;
        }
        c.ssl_init = true;
        mbedtls_ssl_set_bio(&c.ssl, &c.fd, ytm_tls::bio_send, ytm_tls::bio_recv, nullptr);
    }

    bool need_auth() const {
        return !cb.auth_required || cb.auth_required(cb.ctx);
    }

    bool handle_ws_upgrade(YtmWebConn &c, const char *path_q, const char *hdrs) {
        if (!origin_ok(hdrs)) {
            return send_json(c, 403, "Forbidden", "{\"error\":\"origin mismatch\"}");
        }
        if (need_auth() && !is_authed(hdrs)) {
            return send_json(c, 401, "Unauthorized", "{\"error\":\"login required\"}");
        }
        char key[128]{};
        if (!get_header(hdrs, "Sec-WebSocket-Key", key, sizeof(key))) {
            return send_json(c, 400, "Bad Request", "{\"error\":\"missing ws key\"}");
        }
        const bool takeover = (std::strstr(path_q, "takeover=1") != nullptr);
        const char *kind = (std::strstr(path_q, "kind=file") != nullptr) ? "Browser File" : "Browser Live";
        if (cb.ws_claim && !cb.ws_claim(cb.ctx, c.slot_idx, c.peer_ip, kind, takeover)) {
            return send_json(c, 409, "Conflict", "{\"error\":\"another sender active\"}");
        }

        const char *guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        char combined[192];
        int cn = std::snprintf(combined, sizeof(combined), "%s%s", key, guid);
        unsigned char sha[20];
        mbedtls_sha1(reinterpret_cast<const unsigned char *>(combined), static_cast<std::size_t>(cn), sha);
        unsigned char accept_b64[64]{};
        std::size_t olen = 0;
        mbedtls_base64_encode(accept_b64, sizeof(accept_b64), &olen, sha, sizeof(sha));

        char resp[256];
        int rn = std::snprintf(
            resp, sizeof(resp),
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n\r\n",
            reinterpret_cast<const char *>(accept_b64));
        c.is_ws = true;
        c.close_after_tx = false;
        return queue_tx(c, resp, static_cast<std::size_t>(rn));
    }

    bool handle_http_request(YtmWebConn &c, std::uint64_t tnow) {
        char *hdr_end = std::strstr(reinterpret_cast<char *>(c.rx), "\r\n\r\n");
        if (!hdr_end) {
            if (c.rx_len >= 8192u) return send_json(c, 431, "Header Too Large", "{\"error\":\"too large\"}");
            return true; /* wait for more bytes */
        }
        std::size_t hdr_bytes = static_cast<std::size_t>(hdr_end - reinterpret_cast<char *>(c.rx)) + 4u;
        char hdr_copy[8192];
        if (hdr_bytes >= sizeof(hdr_copy)) return send_json(c, 431, "Header Too Large", "{\"error\":\"too large\"}");
        std::memcpy(hdr_copy, c.rx, hdr_bytes);
        hdr_copy[hdr_bytes] = '\0';

        char cl_str[32]{};
        std::size_t content_len = 0;
        if (get_header(hdr_copy, "Content-Length", cl_str, sizeof(cl_str))) {
            long cl = std::strtol(cl_str, nullptr, 10);
            if (cl < 0 || cl > 4096) return send_json(c, 413, "Payload Too Large", "{\"error\":\"body too large\"}");
            content_len = static_cast<std::size_t>(cl);
        }
        if (c.rx_len < hdr_bytes + content_len) {
            return true; /* wait for full body */
        }

        char body[4097]{};
        if (content_len > 0) std::memcpy(body, c.rx + hdr_bytes, content_len);
        body[content_len] = '\0';

        /* Consume HTTP request bytes from rx (important before WS upgrade!). */
        std::size_t total = hdr_bytes + content_len;
        if (c.rx_len > total) std::memmove(c.rx, c.rx + total, c.rx_len - total);
        c.rx_len -= total;

        char method[16]{}, target[256]{};
        if (std::sscanf(hdr_copy, "%15s %255s", method, target) != 2) {
            return send_json(c, 400, "Bad Request", "{\"error\":\"bad request line\"}");
        }
        char path_only[256]{};
        const char *q = std::strchr(target, '?');
        std::size_t plen = q ? static_cast<std::size_t>(q - target) : std::strlen(target);
        if (plen >= sizeof(path_only)) plen = sizeof(path_only) - 1;
        std::memcpy(path_only, target, plen);
        path_only[plen] = '\0';

        const char *hdrs = std::strstr(hdr_copy, "\r\n");
        hdrs = hdrs ? (hdrs + 2) : "";

        /* WebSocket upgrade route */
        if (std::strcmp(method, "GET") == 0 && std::strcmp(path_only, "/ws/audio") == 0) {
            return handle_ws_upgrade(c, target, hdrs);
        }

        /* Embedded SPA UI */
        if (std::strcmp(method, "GET") == 0 &&
            (std::strcmp(path_only, "/") == 0 || std::strcmp(path_only, "/index.html") == 0)) {
            return send_http(c, 200, "OK", "text/html; charset=utf-8",
                             reinterpret_cast<const char *>(yt2k_index_html), yt2k_index_html_size);
        }

        /* Public login route (rate-limited, Origin checked) */
        if (std::strcmp(method, "POST") == 0 && std::strcmp(path_only, "/api/login") == 0) {
            if (!origin_ok(hdrs)) return send_json(c, 403, "Forbidden", "{\"error\":\"origin mismatch\"}");
            if (tnow < login_lock_until) {
                return send_json(c, 429, "Too Many Requests", "{\"error\":\"too many attempts, wait 30s\"}");
            }
            char pin[64]{};
            if (!ytm_cfg::json_get_str(body, "pin", pin, sizeof(pin)) || !cb.verify_pin(cb.ctx, pin)) {
                ++login_fails;
                if (login_fails >= 5u) {
                    login_lock_until = tnow + 30000ULL;
                    login_fails = 0u;
                }
                return send_json(c, 401, "Unauthorized", "{\"error\":\"invalid pin\"}");
            }
            login_fails = 0u;
            login_lock_until = 0ULL;
            if (cb.on_pin_login_success) cb.on_pin_login_success(cb.ctx);
            char sid[65];
            create_session(tnow, sid);
            char cookie[192];
            std::snprintf(cookie, sizeof(cookie),
                          "Set-Cookie: yt2k_sid=%s; HttpOnly; Secure; SameSite=Strict; Path=/\r\n", sid);
            return send_json(c, 200, "OK", "{\"ok\":true}", cookie);
        }

        char cur_sid[65]{};
        const bool authed = !need_auth() || is_authed(hdrs, cur_sid);

        if (std::strcmp(method, "GET") == 0 && std::strcmp(path_only, "/api/status") == 0) {
            char jbuf[2048];
            cb.fill_status_json(cb.ctx, jbuf, sizeof(jbuf), authed);
            return send_json(c, 200, "OK", jbuf);
        }

        if (std::strcmp(method, "GET") == 0 && std::strcmp(path_only, "/api/eq-profiles") == 0) {
            if (!authed) return send_json(c, 401, "Unauthorized", "{\"error\":\"login required\"}");
            char pbuf[4096]{"{\"profiles\":[]}"};
            if (cb.fill_profiles_json) cb.fill_profiles_json(cb.ctx, pbuf, sizeof(pbuf));
            return send_json(c, 200, "OK", pbuf);
        }

        if (std::strcmp(method, "POST") == 0) {
            if (!origin_ok(hdrs)) return send_json(c, 403, "Forbidden", "{\"error\":\"origin mismatch\"}");
            if (!authed) return send_json(c, 401, "Unauthorized", "{\"error\":\"login required\"}");

            if (std::strcmp(path_only, "/api/logout") == 0) {
                for (auto &s : sessions) {
                    if (s.active && cur_sid[0] && std::strcmp(s.sid, cur_sid) == 0) {
                        s.active = false;
                        s.sid[0] = '\0';
                    }
                }
                return send_json(c, 200, "OK", "{\"ok\":true}",
                                 "Set-Cookie: yt2k_sid=; HttpOnly; Secure; SameSite=Strict; Path=/; Max-Age=0\r\n");
            }
            if (std::strcmp(path_only, "/api/audio") == 0) {
                long lv = 0; int bv = 0;
                int has_vol = ytm_cfg::json_get_long(body, "volume_pct", lv);
                int has_mute = ytm_cfg::json_get_bool(body, "muted", bv);
                float eq[YTM_EQ_BANDS]{};
                int has_eq = ytm_cfg::json_get_float_array(body, "eq", eq, YTM_EQ_BANDS) ? 1 : 0;
                if (!has_eq) {
                    float bass = 0, mid = 0, treb = 0;
                    int hb = ytm_cfg::json_get_float(body, "bass_db", bass) ? 1 : 0;
                    int hm = ytm_cfg::json_get_float(body, "mid_db", mid) ? 1 : 0;
                    int ht = ytm_cfg::json_get_float(body, "treble_db", treb) ? 1 : 0;
                    if (hb || hm || ht) {
                        has_eq = 2; /* legacy 3-band partial hint */
                        eq[1] = bass; eq[5] = mid; eq[8] = treb;
                        eq[0] = float(hb); eq[2] = float(hm); eq[3] = float(ht);
                    }
                }
                bool ok = cb.set_audio(cb.ctx, has_vol, int(lv), has_mute, bv, has_eq, eq);
                return send_json(c, ok ? 200 : 400, ok ? "OK" : "Bad Request",
                                 ok ? "{\"ok\":true}" : "{\"error\":\"invalid audio params\"}");
            }
            if (std::strcmp(path_only, "/api/eq-profiles") == 0) {
                char act[16]{}, name[40]{};
                float eq[YTM_EQ_BANDS]{};
                if (!ytm_cfg::json_get_str(body, "action", act, sizeof(act)) ||
                    !ytm_cfg::json_get_str(body, "name", name, sizeof(name))) {
                    return send_json(c, 400, "Bad Request", "{\"error\":\"missing action/name\"}");
                }
                if (std::strcmp(act, "save") == 0 && !ytm_cfg::json_get_float_array(body, "eq", eq, YTM_EQ_BANDS)) {
                    return send_json(c, 400, "Bad Request", "{\"error\":\"invalid eq array\"}");
                }
                char resp[4096]{"{\"error\":\"unavailable\"}"};
                bool ok = cb.update_eq_profile && cb.update_eq_profile(cb.ctx, act, name, eq, resp, sizeof(resp));
                return send_json(c, ok ? 200 : 400, ok ? "OK" : "Bad Request", resp);
            }
            if (std::strcmp(path_only, "/api/latency") == 0) {
                char preset[32]{};
                long tms = 0, pms = 0;
                bool has_p = ytm_cfg::json_get_str(body, "preset", preset, sizeof(preset));
                (void)ytm_cfg::json_get_long(body, "target_ms", tms);
                (void)ytm_cfg::json_get_long(body, "prime_ms", pms);
                bool ok = cb.set_latency(cb.ctx, has_p ? preset : nullptr, tms, pms);
                return send_json(c, ok ? 200 : 400, ok ? "OK" : "Bad Request",
                                 ok ? "{\"ok\":true}" : "{\"error\":\"invalid latency\"}");
            }
            if (std::strcmp(path_only, "/api/control") == 0) {
                char act[32]{};
                if (!ytm_cfg::json_get_str(body, "action", act, sizeof(act))) {
                    return send_json(c, 400, "Bad Request", "{\"error\":\"missing action\"}");
                }
                bool ok = cb.control(cb.ctx, act);
                return send_json(c, ok ? 200 : 400, ok ? "OK" : "Bad Request",
                                 ok ? "{\"ok\":true}" : "{\"error\":\"unknown action\"}");
            }
            if (std::strcmp(path_only, "/api/settings") == 0) {
                char new_pin[32]{}, ip[64]{};
                int rt = 0, rc = 0, da = 0, ta = 1;
                bool has_pin = ytm_cfg::json_get_str(body, "new_pin", new_pin, sizeof(new_pin));
                int has_ip = ytm_cfg::json_get_str(body, "allowed_sender_ip", ip, sizeof(ip)) ? 1 : 0;
                (void)ytm_cfg::json_get_bool(body, "regen_token", rt);
                (void)ytm_cfg::json_get_bool(body, "regen_cert", rc);
                (void)ytm_cfg::json_get_bool(body, "disable_auth", da);
                int has_ta = ytm_cfg::json_get_bool(body, "tcp_auth", ta) ? 1 : 0;
                char resp[512]{"{\"ok\":true}"};
                bool ok = cb.update_settings(cb.ctx, has_pin ? new_pin : nullptr, has_ip, ip, rt != 0, rc != 0, da, has_ta, ta, resp, sizeof(resp));
                if (ok && has_pin && new_pin[0]) drop_other_sessions(cur_sid[0] ? cur_sid : nullptr);
                return send_json(c, ok ? 200 : 400, ok ? "OK" : "Bad Request", resp);
            }
        }
        return send_json(c, 404, "Not Found", "{\"error\":\"not found\"}");
    }

    bool parse_ws_frames(YtmWebConn &c) {
        while (c.rx_len >= 2u) {
            std::uint8_t b0 = c.rx[0];
            std::uint8_t b1 = c.rx[1];
            std::uint8_t opcode = b0 & 0x0fu;
            bool masked = (b1 & 0x80u) != 0u;
            std::uint64_t plen = b1 & 0x7fu;
            std::size_t off = 2u;

            if (!masked) return false; /* RFC 6455: client frames MUST be masked */
            if (plen == 126u) {
                if (c.rx_len < 4u) return true;
                plen = (static_cast<std::uint64_t>(c.rx[2]) << 8) | c.rx[3];
                off = 4u;
            } else if (plen == 127u) {
                if (c.rx_len < 10u) return true;
                plen = 0;
                for (int i = 0; i < 8; ++i) plen = (plen << 8) | c.rx[2 + i];
                off = 10u;
            }
            if (plen > YTM_MAX_PAYLOAD) return false;
            std::size_t need = off + 4u + static_cast<std::size_t>(plen);
            if (c.rx_len < need) return true;

            const std::uint8_t *mask = c.rx + off;
            std::uint8_t *data = c.rx + off + 4u;
            for (std::size_t i = 0; i < static_cast<std::size_t>(plen); ++i) {
                data[i] ^= mask[i & 3u];
            }

            if (opcode == 0x2u) { /* binary PCM */
                if ((plen & 3u) != 0u) return false;
                if (cb.ws_pcm && plen > 0u) cb.ws_pcm(cb.ctx, c.slot_idx, data, static_cast<std::uint32_t>(plen));
            } else if (opcode == 0x1u) { /* text control */
                char txt[128];
                std::size_t tn = plen < 127u ? static_cast<std::size_t>(plen) : 127u;
                std::memcpy(txt, data, tn);
                txt[tn] = '\0';
                char cmd[32]{};
                if (ytm_cfg::json_get_str(txt, "type", cmd, sizeof(cmd)) && cb.ws_control) {
                    cb.ws_control(cb.ctx, c.slot_idx, cmd);
                }
            } else if (opcode == 0x9u) { /* ping -> pong */
                if (plen <= 125u) (void)send_ws_frame(c, 0xAu, data, static_cast<std::size_t>(plen));
            } else if (opcode == 0x8u) { /* close */
                (void)send_ws_frame(c, 0x8u, nullptr, 0u);
                c.close_after_tx = true;
                return true;
            }
            if (c.rx_len > need) std::memmove(c.rx, c.rx + need, c.rx_len - need);
            c.rx_len -= need;
        }
        return true;
    }

    static bool sanitize_host(const char *raw, char *out, std::size_t cap) {
        if (!raw || !raw[0] || cap < 2) return false;
        std::size_t n = std::strlen(raw);
        if (n >= cap) return false;
        for (std::size_t i = 0; i < n; ++i) {
            unsigned char ch = static_cast<unsigned char>(raw[i]);
            bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                      (ch >= '0' && ch <= '9') || ch == '.' || ch == ':' || ch == '-';
            if (!ok) return false;
        }
        std::memcpy(out, raw, n + 1);
        return true;
    }

    void drive_plain_http(int i, std::uint64_t tnow) {
        YtmWebConn &c = conns[i];
        if (c.rx_len >= 2048u) { close_slot(i); return; }
        ssize_t n = recv(c.fd, c.rx + c.rx_len, 2048u - c.rx_len, MSG_DONTWAIT);
        if (n > 0) {
            c.rx_len += static_cast<std::size_t>(n);
            c.rx[c.rx_len] = '\0';
            c.last_ms = tnow;
        } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            close_slot(i);
            return;
        }
        const char *hdr_end = std::strstr(reinterpret_cast<char *>(c.rx), "\r\n\r\n");
        if (!hdr_end) {
            if (tnow > c.last_ms && tnow - c.last_ms > 3000ULL) close_slot(i);
            return;
        }
        char raw_host[128]{}, safe_host[128]{};
        char resp[384];
        int rn = 0;
        if (get_header(reinterpret_cast<char *>(c.rx), "Host", raw_host, sizeof(raw_host)) &&
            sanitize_host(raw_host, safe_host, sizeof(safe_host))) {
            rn = std::snprintf(
                resp, sizeof(resp),
                "HTTP/1.1 301 Moved Permanently\r\n"
                "Location: https://%s/\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n\r\n",
                safe_host);
        } else {
            static const char msg[] = "Use https:// to open yt2k.\n";
            rn = std::snprintf(
                resp, sizeof(resp),
                "HTTP/1.1 400 Bad Request\r\n"
                "Content-Type: text/plain; charset=utf-8\r\n"
                "Content-Length: %zu\r\n"
                "Connection: close\r\n\r\n%s",
                sizeof(msg) - 1, msg);
        }
        if (rn > 0 && static_cast<std::size_t>(rn) < sizeof(resp)) {
            (void)send(c.fd, resp, static_cast<std::size_t>(rn), MSG_DONTWAIT);
        }
        close_slot(i);
    }

    void drive_slot(int i, std::uint64_t tnow) {
        YtmWebConn &c = conns[i];
        if (c.fd < 0) return;

        if (!c.sniffed) {
            std::uint8_t first = 0;
            ssize_t pn = recv(c.fd, &first, 1, MSG_PEEK | MSG_DONTWAIT);
            if (pn < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    if (tnow > c.last_ms && tnow - c.last_ms > 5000ULL) close_slot(i);
                    return;
                }
                close_slot(i);
                return;
            }
            if (pn == 0) { close_slot(i); return; }
            c.sniffed = true;
            c.last_ms = tnow;
            if (first != 0x16u) {
                c.is_plain_http = true;
            }
        }
        if (c.is_plain_http) {
            drive_plain_http(i, tnow);
            return;
        }

        if (!c.handshake_done) {
            int rc = mbedtls_ssl_handshake(&c.ssl);
            if (rc == 0) {
                c.handshake_done = true;
                c.last_ms = tnow;
            } else if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (tnow > c.last_ms && tnow - c.last_ms > 5000ULL) close_slot(i);
                return;
            } else {
                close_slot(i);
                return;
            }
        }

        if (!flush_tx(c)) {
            close_slot(i);
            return;
        }
        if (c.close_after_tx && c.tx_off >= c.tx_len) {
            close_slot(i);
            return;
        }

        for (unsigned b = 0; b < 8u && c.fd >= 0 && !c.close_after_tx; ++b) {
            if (c.rx_len >= YTM_WEB_RX_CAP) { close_slot(i); return; }
            int n = mbedtls_ssl_read(&c.ssl, c.rx + c.rx_len, YTM_WEB_RX_CAP - c.rx_len);
            if (n > 0) {
                c.rx_len += static_cast<std::size_t>(n);
                c.rx[c.rx_len] = '\0';
                c.last_ms = tnow;
                bool ok = c.is_ws ? parse_ws_frames(c) : handle_http_request(c, tnow);
                if (!ok) { close_slot(i); return; }
                continue;
            }
            if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) break;
            close_slot(i);
            return;
        }

        if (c.fd >= 0 && !c.is_ws && tnow > c.last_ms && tnow - c.last_ms > 15000ULL) {
            close_slot(i);
        }
    }
};
