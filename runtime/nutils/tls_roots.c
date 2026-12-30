#include "tls_roots.h"

#include <pthread.h>
#include <stdlib.h>

#ifdef __WINDOWS
#include <windows.h>
#include <wincrypt.h>
#endif

static mbedtls_x509_crt roots;
static pthread_once_t roots_once = PTHREAD_ONCE_INIT;

#ifdef __WINDOWS
static void read_system_roots() {
    HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
    if (!store) {
        return;
    }
    PCCERT_CONTEXT cert = NULL;
    while ((cert = CertEnumCertificatesInStore(store, cert))) {
        mbedtls_x509_crt_parse_der(&roots, cert->pbCertEncoded, cert->cbCertEncoded);
    }
    CertCloseStore(store, 0);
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
    } else {
        read_system_roots();
    }
}

mbedtls_x509_crt *tls_system_roots() {
    pthread_once(&roots_once, read_roots);
    return &roots;
}
