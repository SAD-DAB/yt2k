/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Standalone /data/ytm-stream/config.json & eq-profiles.json persistence
 * plus salted SHA-256 PIN auth. Zero libc++ / zero third-party JSON library.
 */
#pragma once

#include "../protocol/ytm_proto.h"
#include "../dsp/ytm_dsp.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include <mbedtls/sha256.h>
void arc4random_buf(void *buf, std::size_t nbytes);
}

#define YTM_MAX_EQ_PROFILES 12

struct YtmEqProfile {
    char name[25]{}; /* max 24 sanitized chars + NUL */
    float eq_db[YTM_EQ_BANDS]{};
};

struct YtmEqProfileStore {
    int count = 0;
    YtmEqProfile items[YTM_MAX_EQ_PROFILES]{};
};

struct YtmPersistentConfig {
    std::uint16_t stream_port = YTM_DEFAULT_PORT;
    std::uint16_t web_port = YTM_DEFAULT_WEB_PORT;
    std::uint32_t target_buffer_ms = YTM_DEFAULT_TARGET_MS;
    std::uint32_t prime_buffer_ms = YTM_DEFAULT_PRIME_MS;
    std::uint8_t  auth_token[YTM_TOKEN_SIZE]{};
    std::uint8_t  pin_salt[16]{};
    std::uint8_t  pin_hash[32]{};
    char          allowed_sender_ip[64]{};

    int   volume_pct = 100;
    int   muted = 0;
    float eq_db[YTM_EQ_BANDS]{};
    int   web_auth = 1; /* Default ON in public repo; opt-in false disables Web UI login */
    int   tcp_auth = 1; /* Default ON in public repo; opt-in false disables TCP :9246 token check */
};

namespace ytm_cfg {

inline void bytes_to_hex(const std::uint8_t *in, std::size_t n, char *out) {
    static const char hex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < n; ++i) {
        out[i * 2u] = hex[(in[i] >> 4) & 0xfu];
        out[i * 2u + 1u] = hex[in[i] & 0xfu];
    }
    out[n * 2u] = '\0';
}

inline int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline bool hex_to_bytes(const char *hex, std::uint8_t *out, std::size_t n) {
    if (!hex || std::strlen(hex) != n * 2u) return false;
    for (std::size_t i = 0; i < n; ++i) {
        int hi = hex_val(hex[i * 2u]);
        int lo = hex_val(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

inline bool all_zero(const std::uint8_t *b, std::size_t n) {
    std::uint8_t acc = 0;
    for (std::size_t i = 0; i < n; ++i) acc |= b[i];
    return acc == 0;
}

inline void hash_pin(const char *pin, const std::uint8_t salt[16], std::uint8_t out[32]) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, salt, 16);
    if (pin && *pin) {
        mbedtls_sha256_update(&ctx, reinterpret_cast<const unsigned char *>(pin), std::strlen(pin));
    }
    mbedtls_sha256_finish(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

inline void set_pin(YtmPersistentConfig &cfg, const char *pin) {
    arc4random_buf(cfg.pin_salt, sizeof(cfg.pin_salt));
    hash_pin(pin, cfg.pin_salt, cfg.pin_hash);
}

inline bool verify_pin(const YtmPersistentConfig &cfg, const char *pin) {
    if (!pin || !*pin || all_zero(cfg.pin_hash, sizeof(cfg.pin_hash))) return false;
    std::uint8_t candidate[32];
    hash_pin(pin, cfg.pin_salt, candidate);
    return ytm_const_eq(candidate, cfg.pin_hash, sizeof(candidate)) != 0;
}

inline void generate_setup_pin(char out[9]) {
    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"; /* unambiguous */
    std::uint8_t rnd[8];
    arc4random_buf(rnd, sizeof(rnd));
    for (int i = 0; i < 8; ++i) {
        out[i] = alphabet[rnd[i] & 31u];
    }
    out[8] = '\0';
}

/* Simple flat-JSON key extractors (bounded, safe against malformed input). */
inline const char *find_json_value(const char *json, const char *key) {
    char pat[80];
    int pn = std::snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (pn <= 0) return nullptr;
    const char *p = json;
    while ((p = std::strstr(p, pat)) != nullptr) {
        p += pn;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == ':') {
            ++p;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
            return p;
        }
    }
    return nullptr;
}

inline bool json_get_str(const char *json, const char *key, char *out, std::size_t out_sz) {
    const char *v = find_json_value(json, key);
    if (!v || *v != '"') return false;
    ++v;
    std::size_t n = 0;
    while (*v && *v != '"' && n + 1 < out_sz) {
        if (*v == '\\' && v[1]) ++v;
        out[n++] = *v++;
    }
    out[n] = '\0';
    return *v == '"';
}

inline bool json_get_long(const char *json, const char *key, long &out) {
    const char *v = find_json_value(json, key);
    if (!v) return false;
    char *end = nullptr;
    long val = std::strtol(v, &end, 10);
    if (end == v) return false;
    out = val;
    return true;
}

inline bool json_get_float(const char *json, const char *key, float &out) {
    const char *v = find_json_value(json, key);
    if (!v) return false;
    char *end = nullptr;
    float val = std::strtof(v, &end);
    if (end == v) return false;
    out = val;
    return true;
}

inline bool json_get_float_array(const char *json, const char *key, float *out, int count) {
    const char *v = find_json_value(json, key);
    if (!v || *v != '[') return false;
    ++v;
    for (int i = 0; i < count; ++i) {
        while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n' || *v == ',') ++v;
        char *end = nullptr;
        float val = std::strtof(v, &end);
        if (end == v) return false;
        out[i] = ytm_dsp_clampf(val, -12.0f, 12.0f);
        v = end;
    }
    return true;
}

inline bool json_get_bool(const char *json, const char *key, int &out) {
    const char *v = find_json_value(json, key);
    if (!v) return false;
    if (std::strncmp(v, "true", 4) == 0) { out = 1; return true; }
    if (std::strncmp(v, "false", 5) == 0) { out = 0; return true; }
    if (*v == '1') { out = 1; return true; }
    if (*v == '0') { out = 0; return true; }
    return false;
}

inline bool sanitize_profile_name(const char *raw, char out[25]) {
    if (!raw) return false;
    while (*raw == ' ' || *raw == '\t') ++raw;
    std::size_t n = std::strlen(raw);
    while (n > 0 && (raw[n - 1] == ' ' || raw[n - 1] == '\t' || raw[n - 1] == '\r' || raw[n - 1] == '\n')) --n;
    if (n == 0 || n > 24) return false;
    for (std::size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == ' ' || c == '_' || c == '-' || c == '+' || c == '.' || c == '(' || c == ')';
        if (!ok) return false;
        out[i] = static_cast<char>(c);
    }
    out[n] = '\0';
    return true;
}

inline void format_eq_json(const float eq[YTM_EQ_BANDS], char *out, std::size_t cap) {
    std::size_t off = 0;
    off += static_cast<std::size_t>(std::snprintf(out + off, cap - off, "["));
    for (int i = 0; i < YTM_EQ_BANDS && off + 16 < cap; ++i) {
        off += static_cast<std::size_t>(std::snprintf(
            out + off, cap - off, "%s%.1f", i ? "," : "", double(eq[i])));
    }
    if (off + 2 < cap) std::snprintf(out + off, cap - off, "]");
}

inline bool write_atomic_0600(const char *path, const char *buf, std::size_t len) {
    char tmp_path[256];
    std::snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    ssize_t w = write(fd, buf, len);
    int crc = close(fd);
    if (w != static_cast<ssize_t>(len) || crc != 0) {
        (void)unlink(tmp_path);
        return false;
    }
    (void)chmod(tmp_path, 0600);
    if (rename(tmp_path, path) != 0) {
        (void)unlink(tmp_path);
        return false;
    }
    (void)chmod(path, 0600);
    return true;
}

inline bool load_file(const char *path, YtmPersistentConfig &cfg) {
    std::FILE *f = std::fopen(path, "r");
    if (!f) return false;
    char buf[2048]{};
    std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    if (n == 0) return false;

    long lv = 0;
    float fv = 0.0f;
    char tmp[128];

    if (json_get_long(buf, "stream_port", lv) && lv > 0 && lv <= 65535)
        cfg.stream_port = static_cast<std::uint16_t>(lv);
    if (json_get_long(buf, "web_port", lv) && lv > 0 && lv <= 65535)
        cfg.web_port = static_cast<std::uint16_t>(lv);
    if (json_get_long(buf, "target_buffer_ms", lv) && lv >= 400 && lv <= 3000)
        cfg.target_buffer_ms = static_cast<std::uint32_t>(lv);
    if (json_get_long(buf, "prime_buffer_ms", lv) && lv >= 200 && lv <= 3000)
        cfg.prime_buffer_ms = static_cast<std::uint32_t>(lv);
    if (cfg.prime_buffer_ms > cfg.target_buffer_ms)
        cfg.prime_buffer_ms = cfg.target_buffer_ms;

    if (json_get_str(buf, "auth_token", tmp, sizeof(tmp)))
        (void)hex_to_bytes(tmp, cfg.auth_token, sizeof(cfg.auth_token));
    if (json_get_str(buf, "pin_salt", tmp, sizeof(tmp)))
        (void)hex_to_bytes(tmp, cfg.pin_salt, sizeof(cfg.pin_salt));
    if (json_get_str(buf, "pin_hash", tmp, sizeof(tmp)))
        (void)hex_to_bytes(tmp, cfg.pin_hash, sizeof(cfg.pin_hash));
    if (json_get_str(buf, "allowed_sender_ip", tmp, sizeof(tmp)))
        std::snprintf(cfg.allowed_sender_ip, sizeof(cfg.allowed_sender_ip), "%s", tmp);

    if (json_get_long(buf, "volume_pct", lv) && lv >= 0 && lv <= 150)
        cfg.volume_pct = static_cast<int>(lv);
    (void)json_get_bool(buf, "muted", cfg.muted);
    if (!json_get_float_array(buf, "eq_db", cfg.eq_db, YTM_EQ_BANDS)) {
        /* Migrate legacy 3-band config (62.5 Hz / 1 kHz / 8 kHz) */
        if (json_get_float(buf, "bass_db", fv)) cfg.eq_db[1] = ytm_dsp_clampf(fv, -12.0f, 12.0f);
        if (json_get_float(buf, "mid_db", fv)) cfg.eq_db[5] = ytm_dsp_clampf(fv, -12.0f, 12.0f);
        if (json_get_float(buf, "treble_db", fv)) cfg.eq_db[8] = ytm_dsp_clampf(fv, -12.0f, 12.0f);
    }
    (void)json_get_bool(buf, "web_auth", cfg.web_auth);
    (void)json_get_bool(buf, "tcp_auth", cfg.tcp_auth);
    return true;
}

inline bool save_file(const char *path, const YtmPersistentConfig &cfg) {
    char tok_hex[65], salt_hex[33], hash_hex[65], eq_json[128];
    bytes_to_hex(cfg.auth_token, sizeof(cfg.auth_token), tok_hex);
    bytes_to_hex(cfg.pin_salt, sizeof(cfg.pin_salt), salt_hex);
    bytes_to_hex(cfg.pin_hash, sizeof(cfg.pin_hash), hash_hex);
    format_eq_json(cfg.eq_db, eq_json, sizeof(eq_json));

    char buf[1280];
    int n = std::snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"stream_port\": %u,\n"
        "  \"web_port\": %u,\n"
        "  \"target_buffer_ms\": %u,\n"
        "  \"prime_buffer_ms\": %u,\n"
        "  \"auth_token\": \"%s\",\n"
        "  \"pin_salt\": \"%s\",\n"
        "  \"pin_hash\": \"%s\",\n"
        "  \"allowed_sender_ip\": \"%s\",\n"
        "  \"volume_pct\": %d,\n"
        "  \"muted\": %s,\n"
        "  \"eq_db\": %s,\n"
        "  \"web_auth\": %s,\n"
        "  \"tcp_auth\": %s\n"
        "}\n",
        unsigned(cfg.stream_port),
        unsigned(cfg.web_port),
        unsigned(cfg.target_buffer_ms),
        unsigned(cfg.prime_buffer_ms),
        tok_hex,
        salt_hex,
        hash_hex,
        cfg.allowed_sender_ip,
        cfg.volume_pct,
        cfg.muted ? "true" : "false",
        eq_json,
        cfg.web_auth ? "true" : "false",
        cfg.tcp_auth ? "true" : "false");
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(buf)) return false;
    return write_atomic_0600(path, buf, static_cast<std::size_t>(n));
}

inline void load_eq_profiles(const char *path, YtmEqProfileStore &store) {
    store = {};
    std::FILE *f = std::fopen(path, "r");
    if (!f) return;
    char buf[4096]{};
    std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    if (n == 0) return;

    const char *p = buf;
    while (store.count < YTM_MAX_EQ_PROFILES && (p = std::strchr(p, '{')) != nullptr) {
        const char *end = std::strchr(p, '}');
        if (!end) break;
        std::size_t obj_len = static_cast<std::size_t>(end - p + 1);
        if (obj_len >= 256) { p = end + 1; continue; }
        char obj[256];
        std::memcpy(obj, p, obj_len);
        obj[obj_len] = '\0';
        char raw_name[40]{}, clean_name[25]{};
        float eq[YTM_EQ_BANDS]{};
        if (json_get_str(obj, "name", raw_name, sizeof(raw_name)) &&
            sanitize_profile_name(raw_name, clean_name) &&
            json_get_float_array(obj, "eq", eq, YTM_EQ_BANDS)) {
            std::memcpy(store.items[store.count].name, clean_name, sizeof(clean_name));
            std::memcpy(store.items[store.count].eq_db, eq, sizeof(eq));
            ++store.count;
        }
        p = end + 1;
    }
}

inline void serialize_eq_profiles(const YtmEqProfileStore &store, char *out, std::size_t cap) {
    std::size_t off = 0;
    off += static_cast<std::size_t>(std::snprintf(out + off, cap - off, "{\"profiles\":["));
    for (int i = 0; i < store.count && off + 180 < cap; ++i) {
        char eq_json[128];
        format_eq_json(store.items[i].eq_db, eq_json, sizeof(eq_json));
        off += static_cast<std::size_t>(std::snprintf(
            out + off, cap - off, "%s{\"name\":\"%s\",\"eq\":%s}",
            i ? "," : "", store.items[i].name, eq_json));
    }
    if (off + 4 < cap) std::snprintf(out + off, cap - off, "]}");
}

inline bool save_eq_profiles(const char *path, const YtmEqProfileStore &store) {
    char buf[4096];
    serialize_eq_profiles(store, buf, sizeof(buf));
    return write_atomic_0600(path, buf, std::strlen(buf));
}

} // namespace ytm_cfg
