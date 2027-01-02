#ifndef NAX_RUNTIME_NUTILS_TLS_ROOTS_H_
#define NAX_RUNTIME_NUTILS_TLS_ROOTS_H_

#include "mbedtls/ssl.h"

// The connections of conf trust the root certificates of the system, or those in the file SSL_CERT_FILE names. ssl has
// the name that the certificate of the server has to be for.
void tls_conf_roots(mbedtls_ssl_config *conf, mbedtls_ssl_context *ssl);

#endif // NAX_RUNTIME_NUTILS_TLS_ROOTS_H_
