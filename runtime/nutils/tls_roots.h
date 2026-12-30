#ifndef NAX_RUNTIME_NUTILS_TLS_ROOTS_H_
#define NAX_RUNTIME_NUTILS_TLS_ROOTS_H_

#include "mbedtls/x509_crt.h"

// The root certificates that the system trusts, or those in the file SSL_CERT_FILE names. They are read at the
// first call and shared by all connections.
mbedtls_x509_crt *tls_system_roots();

#endif // NAX_RUNTIME_NUTILS_TLS_ROOTS_H_
