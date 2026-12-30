// The https client of nax against servers with good and bad certificates. The certificates are made here, so
// none is in the repository and none expires.
#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#define CHECK(call)                                                                                                    \
    do {                                                                                                               \
        int check_ret = (call);                                                                                        \
        if (check_ret < 0) {                                                                                           \
            fprintf(stderr, "%s:%d: %s: -0x%x\n", __FILE__, __LINE__, #call, -check_ret);                              \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

typedef struct {
    mbedtls_pk_context key;
    mbedtls_x509_crt crt;
    char pem[4096];
} identity_t;

typedef struct {
    identity_t identity;
    mbedtls_ssl_config conf;
    int listen_fd;
    int port;
} server_t;

typedef struct {
    server_t *server;
    mbedtls_net_context net;
    char name[64]; // the name the client asked for
} client_t;

static mbedtls_entropy_context entropy;
static mbedtls_ctr_drbg_context rng;

// signed by issuer, or by itself without one
static void make_identity(identity_t *id, char *subject, char *dns_name, char *not_after, identity_t *issuer) {
    mbedtls_pk_init(&id->key);
    CHECK(mbedtls_pk_setup(&id->key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)));
    CHECK(mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(id->key), mbedtls_ctr_drbg_random, &rng));

    static unsigned char serial = 1;
    mbedtls_x509write_cert crt;
    mbedtls_x509write_crt_init(&crt);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_subject_key(&crt, &id->key);
    mbedtls_x509write_crt_set_issuer_key(&crt, issuer ? &issuer->key : &id->key);
    CHECK(mbedtls_x509write_crt_set_serial_raw(&crt, &serial, 1));
    serial += 1;
    CHECK(mbedtls_x509write_crt_set_subject_name(&crt, subject));
    char issuer_name[128];
    if (issuer) {
        CHECK(mbedtls_x509_dn_gets(issuer_name, sizeof(issuer_name), &issuer->crt.subject));
    }
    CHECK(mbedtls_x509write_crt_set_issuer_name(&crt, issuer ? issuer_name : subject));
    CHECK(mbedtls_x509write_crt_set_validity(&crt, "20200101000000", not_after));
    CHECK(mbedtls_x509write_crt_set_basic_constraints(&crt, issuer == NULL, -1));
    if (dns_name) {
        mbedtls_x509_san_list san = {.node = {.type = MBEDTLS_X509_SAN_DNS_NAME}};
        san.node.san.unstructured_name.p = (unsigned char *) dns_name;
        san.node.san.unstructured_name.len = strlen(dns_name);
        CHECK(mbedtls_x509write_crt_set_subject_alternative_name(&crt, &san));
    }
    CHECK(mbedtls_x509write_crt_pem(&crt, (unsigned char *) id->pem, sizeof(id->pem), mbedtls_ctr_drbg_random, &rng));
    mbedtls_x509write_crt_free(&crt);

    mbedtls_x509_crt_init(&id->crt);
    CHECK(mbedtls_x509_crt_parse(&id->crt, (unsigned char *) id->pem, strlen(id->pem) + 1));
}

static int on_server_name(void *arg, mbedtls_ssl_context *ssl, const unsigned char *name, size_t len) {
    client_t *client = mbedtls_ssl_get_user_data_p(ssl);
    snprintf(client->name, sizeof(client->name), "%.*s", (int) len, name);
    return 0;
}

static void *serve_client(void *arg) {
    client_t *client = arg;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_init(&ssl);
    CHECK(mbedtls_ssl_setup(&ssl, &client->server->conf));
    mbedtls_ssl_set_user_data_p(&ssl, client);
    mbedtls_ssl_set_bio(&ssl, &client->net, mbedtls_net_send, mbedtls_net_recv, NULL);

    // a client that refuses the certificate ends the handshake
    unsigned char request[2048];
    if (mbedtls_ssl_handshake(&ssl) == 0 && mbedtls_ssl_read(&ssl, request, sizeof(request)) > 0) {
        char response[256];
        int len = snprintf(response, sizeof(response), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n%s",
                           strlen(client->name), client->name);
        mbedtls_ssl_write(&ssl, (unsigned char *) response, len);
        mbedtls_ssl_read(&ssl, request, sizeof(request)); // until the client closes
    }

    mbedtls_ssl_free(&ssl);
    mbedtls_net_free(&client->net);
    free(client);
    return NULL;
}

static void *serve(void *arg) {
    server_t *server = arg;
    while (true) {
        int fd = accept(server->listen_fd, NULL, NULL);
        if (fd < 0) {
            continue;
        }
        client_t *client = calloc(1, sizeof(client_t));
        client->server = server;
        client->net.fd = fd;
        pthread_t thread;
        CHECK(-pthread_create(&thread, NULL, serve_client, client));
        pthread_detach(thread);
    }
}

static void start_server(server_t *server) {
    mbedtls_ssl_config_init(&server->conf);
    CHECK(mbedtls_ssl_config_defaults(&server->conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT));
    mbedtls_ssl_conf_rng(&server->conf, mbedtls_ctr_drbg_random, &rng);
    mbedtls_ssl_conf_sni(&server->conf, on_server_name, NULL);
    CHECK(mbedtls_ssl_conf_own_cert(&server->conf, &server->identity.crt, &server->identity.key));

    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(server->listen_fd, (struct sockaddr *) &addr, sizeof(addr)));
    CHECK(listen(server->listen_fd, 128));
    CHECK(fcntl(server->listen_fd, F_SETFD, FD_CLOEXEC)); // not for the client
    CHECK(getsockname(server->listen_fd, (struct sockaddr *) &addr, &len));
    server->port = ntohs(addr.sin_port);

    pthread_t thread;
    CHECK(-pthread_create(&thread, NULL, serve, server));
}

// test_tls_certificates <nax> <source of the client>
int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN); // a client that refuses the certificate is gone
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&rng);
    CHECK(mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &entropy, NULL, 0));

    identity_t root, unknown_root;
    make_identity(&root, "CN=nax test root", NULL, "20991231235959", NULL);
    make_identity(&unknown_root, "CN=nobody trusts me", NULL, "20991231235959", NULL);

    server_t good, untrusted, expired, other_name;
    make_identity(&good.identity, "CN=localhost", "localhost", "20991231235959", &root);
    make_identity(&untrusted.identity, "CN=localhost", "localhost", "20991231235959", &unknown_root);
    make_identity(&expired.identity, "CN=localhost", "localhost", "20200201000000", &root);
    make_identity(&other_name.identity, "CN=other.test", "other.test", "20991231235959", &root);
    start_server(&good);
    start_server(&untrusted);
    start_server(&expired);
    start_server(&other_name);

    char dir[] = "/tmp/nax_tls_XXXXXX";
    CHECK(mkdtemp(dir) ? 0 : -1);
    char roots_file[64], command[1024], ports[64];
    snprintf(roots_file, sizeof(roots_file), "%s/roots.pem", dir);
    FILE *file = fopen(roots_file, "w");
    CHECK(file ? 0 : -1);
    CHECK(fputs(root.pem, file));
    CHECK(fclose(file));
    setenv("SSL_CERT_FILE", roots_file, true);
    snprintf(ports, sizeof(ports), "%d %d %d %d", good.port, untrusted.port, expired.port, other_name.port);
    setenv("PORTS", ports, true);

    snprintf(command, sizeof(command), "%s build -o %s/client %s && %s/client", argv[1], dir, argv[2], dir);
    int status = system(command);
    snprintf(command, sizeof(command), "rm -rf %s", dir);
    CHECK(system(command));
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
