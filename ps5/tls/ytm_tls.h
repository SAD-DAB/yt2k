/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * mbedTLS 3.6.8 TLS 1.2 server context + on-PS5 ECDSA P-256 self-signed cert
 * generation (persisted at /data/ytm-stream/tls-{cert,key}.pem with mode 0600).
 *
 * Uses FreeBSD arc4random_buf() as entropy source and non-blocking custom BIO
 * callbacks integrated into ytm_daemon's single-threaded poll() loop.
 */
#pragma once

#include "../protocol/ytm_proto.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/oid.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/asn1write.h>
void arc4random_buf(void *buf, std::size_t nbytes);
}

namespace ytm_tls {

inline int ps5_entropy_poll(void *, unsigned char *output, std::size_t len, std::size_t *olen) {
    arc4random_buf(output, len);
    *olen = len;
    return 0;
}

inline int bio_send(void *ctx, const unsigned char *buf, std::size_t len) {
    int fd = *static_cast<int *>(ctx);
    if (fd < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    ssize_t n = send(fd, buf, len, MSG_DONTWAIT);
    if (n >= 0) return static_cast<int>(n);
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return MBEDTLS_ERR_SSL_CONN_EOF;
}

inline int bio_recv(void *ctx, unsigned char *buf, std::size_t len) {
    int fd = *static_cast<int *>(ctx);
    if (fd < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    ssize_t n = recv(fd, buf, len, MSG_DONTWAIT);
    if (n > 0) return static_cast<int>(n);
    if (n == 0) return MBEDTLS_ERR_SSL_CONN_EOF;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    return MBEDTLS_ERR_SSL_CONN_EOF;
}

inline bool write_pem_0600(const char *path, const unsigned char *pem, std::size_t len) {
    char tmp[256];
    std::snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    ssize_t w = write(fd, pem, len);
    int crc = close(fd);
    if (w != static_cast<ssize_t>(len) || crc != 0) {
        (void)unlink(tmp);
        return false;
    }
    (void)chmod(tmp, 0600);
    if (rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return false;
    }
    (void)chmod(path, 0600);
    return true;
}

struct ServerContext {
    mbedtls_entropy_context  entropy{};
    mbedtls_ctr_drbg_context drbg{};
    mbedtls_ssl_config       conf{};
    mbedtls_x509_crt         srvcert{};
    mbedtls_pk_context       pkey{};
    bool initialized = false;
    bool cert_ready = false;

    void init_base() {
        if (initialized) return;
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        mbedtls_ssl_config_init(&conf);
        mbedtls_x509_crt_init(&srvcert);
        mbedtls_pk_init(&pkey);

        (void)mbedtls_entropy_add_source(
            &entropy, ps5_entropy_poll, nullptr, 32, MBEDTLS_ENTROPY_SOURCE_STRONG);
        const char *pers = "yt2k-tls-srv";
        (void)mbedtls_ctr_drbg_seed(
            &drbg, mbedtls_entropy_func, &entropy,
            reinterpret_cast<const unsigned char *>(pers), std::strlen(pers));
        initialized = true;
    }

    void free_all() {
        if (!initialized) return;
        mbedtls_x509_crt_free(&srvcert);
        mbedtls_pk_free(&pkey);
        mbedtls_ssl_config_free(&conf);
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
        initialized = false;
        cert_ready = false;
    }

    bool configure_ssl_config() {
        mbedtls_ssl_config_free(&conf);
        mbedtls_ssl_config_init(&conf);
        int rc = mbedtls_ssl_config_defaults(
            &conf,
            MBEDTLS_SSL_IS_SERVER,
            MBEDTLS_SSL_TRANSPORT_STREAM,
            MBEDTLS_SSL_PRESET_DEFAULT);
        if (rc != 0) return false;
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
        rc = mbedtls_ssl_conf_own_cert(&conf, &srvcert, &pkey);
        if (rc != 0) return false;
        cert_ready = true;
        return true;
    }

    static bool read_file_pem(const char *path, unsigned char *buf, std::size_t cap, std::size_t *out_len) {
        std::FILE *f = std::fopen(path, "rb");
        if (!f) return false;
        std::size_t n = std::fread(buf, 1, cap - 1, f);
        std::fclose(f);
        if (n == 0) return false;
        buf[n] = '\0';
        *out_len = n + 1; /* include NUL terminator required by mbedTLS PEM parser */
        return true;
    }

    bool load_from_disk(const char *cert_path, const char *key_path) {
        init_base();
        mbedtls_x509_crt_free(&srvcert);
        mbedtls_pk_free(&pkey);
        mbedtls_x509_crt_init(&srvcert);
        mbedtls_pk_init(&pkey);
        unsigned char cert_pem[4096]{}, key_pem[2048]{};
        std::size_t cert_len = 0, key_len = 0;
        if (!read_file_pem(cert_path, cert_pem, sizeof(cert_pem), &cert_len)) return false;
        if (!read_file_pem(key_path, key_pem, sizeof(key_pem), &key_len)) return false;
        if (mbedtls_x509_crt_parse(&srvcert, cert_pem, cert_len) != 0) return false;
        if (mbedtls_pk_parse_key(&pkey, key_pem, key_len, nullptr, 0, mbedtls_ctr_drbg_random, &drbg) != 0) return false;
        return configure_ssl_config();
    }

    bool generate_and_save(const char *cert_path, const char *key_path, int *err_out = nullptr) {
        init_base();
        mbedtls_x509_crt_free(&srvcert);
        mbedtls_pk_free(&pkey);
        mbedtls_x509_crt_init(&srvcert);
        mbedtls_pk_init(&pkey);

        mbedtls_x509write_cert crt;
        mbedtls_x509write_crt_init(&crt);
        mbedtls_mpi serial;
        mbedtls_mpi_init(&serial);

        int rc = mbedtls_pk_setup(&pkey, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
        if (rc == 0) {
            rc = mbedtls_ecp_gen_key(
                MBEDTLS_ECP_DP_SECP256R1,
                mbedtls_pk_ec(pkey),
                mbedtls_ctr_drbg_random, &drbg);
        }

        unsigned char serial_bytes[16];
        arc4random_buf(serial_bytes, sizeof(serial_bytes));
        serial_bytes[0] &= 0x7fu; /* positive X.509 serial */
        if (rc == 0) rc = mbedtls_mpi_read_binary(&serial, serial_bytes, sizeof(serial_bytes));

        if (rc == 0) {
            mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
            mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
            mbedtls_x509write_crt_set_subject_key(&crt, &pkey);
            mbedtls_x509write_crt_set_issuer_key(&crt, &pkey);
            rc = mbedtls_x509write_crt_set_subject_name(&crt, "CN=yt2k,O=yt2k");
        }
        if (rc == 0) rc = mbedtls_x509write_crt_set_issuer_name(&crt, "CN=yt2k,O=yt2k");
        if (rc == 0) rc = mbedtls_x509write_crt_set_serial(&crt, &serial);
        if (rc == 0) rc = mbedtls_x509write_crt_set_validity(&crt, "20240101000000", "20361231235959");
        if (rc == 0) rc = mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1);
        if (rc == 0) {
            rc = mbedtls_x509write_crt_set_key_usage(
                &crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE | MBEDTLS_X509_KU_KEY_ENCIPHERMENT);
        }

        unsigned char cert_pem[4096]{};
        unsigned char key_pem[2048]{};
        if (rc == 0) {
            rc = mbedtls_x509write_crt_pem(&crt, cert_pem, sizeof(cert_pem),
                                          mbedtls_ctr_drbg_random, &drbg);
        }
        if (rc == 0) {
            rc = mbedtls_pk_write_key_pem(&pkey, key_pem, sizeof(key_pem));
        }

        mbedtls_mpi_free(&serial);
        mbedtls_x509write_crt_free(&crt);

        if (rc != 0) {
            if (err_out) *err_out = rc;
            return false;
        }

        std::size_t cert_len = std::strlen(reinterpret_cast<char *>(cert_pem));
        std::size_t key_len = std::strlen(reinterpret_cast<char *>(key_pem));
        if (!write_pem_0600(cert_path, cert_pem, cert_len) ||
            !write_pem_0600(key_path, key_pem, key_len)) {
            if (err_out) *err_out = -1;
            return false;
        }
        if (mbedtls_x509_crt_parse(&srvcert, cert_pem, cert_len + 1) != 0) {
            if (err_out) *err_out = -2;
            return false;
        }
        bool ok = configure_ssl_config();
        if (!ok && err_out) *err_out = -3;
        return ok;
    }

    bool load_or_generate(const char *cert_path, const char *key_path, bool *generated, int *err_out = nullptr) {
        if (generated) *generated = false;
        if (load_from_disk(cert_path, key_path)) return true;
        if (generated) *generated = true;
        return generate_and_save(cert_path, key_path, err_out);
    }
};

} // namespace ytm_tls
