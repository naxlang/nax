#include "tls_roots.h"

#include <pthread.h>
#include <stdlib.h>

#include "mbedtls/x509_crt.h"

#ifdef __WINDOWS
#include "runtime/uv_compat.h"
#include <wincrypt.h> // before the WORD and VOID of nax, which are in processor.h

#include "runtime/processor.h"
#endif

static mbedtls_x509_crt roots;
static pthread_once_t roots_once = PTHREAD_ONCE_INIT;

#ifdef __WINDOWS
static bool verified_by_system; // and roots is empty

typedef struct {
    uv_work_t work;
    coroutine_t *co;
    const mbedtls_x509_crt *cert; // the one of the server, after it the others that the server sent
    const char *server_name;
    bool trusted;
} verify_t;

static bool verify_chain(PCCERT_CHAIN_CONTEXT chain, const char *server_name) {
    if (chain->TrustStatus.dwErrorStatus != CERT_TRUST_NO_ERROR) {
        return false;
    }

    int length = MultiByteToWideChar(CP_UTF8, 0, server_name, -1, NULL, 0);
    wchar_t *name = malloc(length * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, server_name, -1, name, length);
    SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl = {
            .cbSize = sizeof(ssl),
            .dwAuthType = AUTHTYPE_SERVER,
            .pwszServerName = name,
    };
    CERT_CHAIN_POLICY_PARA policy = {.cbSize = sizeof(policy), .pvExtraPolicyPara = &ssl};
    CERT_CHAIN_POLICY_STATUS status = {.cbSize = sizeof(status)};
    bool checked = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &policy, &status);
    free(name);
    return checked && status.dwError == 0;
}

static void verify_work(uv_work_t *work) {
    verify_t *verify = CONTAINER_OF(work, verify_t, work);
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
    PCCERT_CONTEXT server = NULL;
    for (const mbedtls_x509_crt *cert = verify->cert; cert; cert = cert->next) {
        CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, cert->raw.p, cert->raw.len, CERT_STORE_ADD_ALWAYS,
                                         cert == verify->cert ? &server : NULL);
    }

    char *usage = szOID_PKIX_KP_SERVER_AUTH;
    CERT_CHAIN_PARA para = {
            .cbSize = sizeof(para),
            .RequestedUsage = {.dwType = USAGE_MATCH_TYPE_OR, .Usage = {.cUsageIdentifier = 1, &usage}},
    };
    PCCERT_CHAIN_CONTEXT chain;
    if (server && CertGetCertificateChain(NULL, server, NULL, store, &para, 0, NULL, &chain)) {
        verify->trusted = verify_chain(chain, verify->server_name);
        CertFreeCertificateChain(chain);
    }
    CertFreeCertificateContext(server);
    CertCloseStore(store, 0);
}

static void verify_done_cb(uv_work_t *work, int status) {
    co_ready(CONTAINER_OF(work, verify_t, work)->co);
}

static void uv_async_verify(verify_t *verify) {
    uv_queue_work(&global_loop, &verify->work, verify_work, verify_done_cb);
}

// The store of Windows has only some of the roots that it trusts, the others are downloaded when Windows checks a
// certificate that needs them. So Windows makes the whole check, like in Go, crypto/x509/root_windows.go. mbedtls calls
// this for each certificate of the chain it found, for the one of the server at depth 0.
static int verify_by_system(void *ssl, mbedtls_x509_crt *cert, int depth, uint32_t *flags) {
    *flags = 0;
    if (depth > 0) {
        return 0;
    }

    verify_t *verify = mallocz(sizeof(verify_t));
    verify->co = coroutine_get();
    verify->cert = cert;
    verify->server_name = ((mbedtls_ssl_context *) ssl)->MBEDTLS_PRIVATE(hostname);
    global_waiting_send(uv_async_verify, verify, 0, 0);
    if (!verify->trusted) {
        *flags = MBEDTLS_X509_BADCERT_NOT_TRUSTED;
    }
    free(verify);
    return 0;
}
#else
// the files Go looks at, crypto/x509/root_linux.go. macOS has the last one
static const char *root_files[] = {
        "/etc/ssl/certs/ca-certificates.crt", // Debian, Ubuntu, Gentoo, Arch
        "/etc/pki/tls/certs/ca-bundle.crt", // Fedora, RHEL 6
        "/etc/ssl/ca-bundle.pem", // OpenSUSE
        "/etc/pki/tls/cacert.pem", // OpenELEC
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", // CentOS, RHEL 7
        "/etc/ssl/cert.pem", // Alpine, macOS
};

static void read_system_roots() {
    for (int i = 0; i < sizeof(root_files) / sizeof(root_files[0]); ++i) {
        // negative if there is no such file, otherwise the number of certificates that mbedtls does not know
        if (mbedtls_x509_crt_parse_file(&roots, root_files[i]) >= 0) {
            return;
        }
    }
}
#endif

static void read_roots() {
    mbedtls_x509_crt_init(&roots);
    char *file = getenv("SSL_CERT_FILE");
    if (file) {
        mbedtls_x509_crt_parse_file(&roots, file);
        return;
    }
#ifdef __WINDOWS
    verified_by_system = true;
#else
    read_system_roots();
#endif
}

void tls_conf_roots(mbedtls_ssl_config *conf, mbedtls_ssl_context *ssl) {
    pthread_once(&roots_once, read_roots);
    mbedtls_ssl_conf_ca_chain(conf, &roots, NULL);
#ifdef __WINDOWS
    if (verified_by_system) {
        mbedtls_ssl_conf_verify(conf, verify_by_system, ssl);
    }
#endif
}
